// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// MetalRenderer 内部拆分头，不属于公开 API，仅供本目录 *.mm 编译单元包含
// （含 Objective-C / Metal 类型，纯 C++ 编译单元不可包含）。
//
// 同一个渲染器实现按职责拆成三个翻译单元：
//   metal_renderer.mm               —— 公共入口 / 采样器与 PSO 工厂
//   metal_color_convert_renderer.mm —— 单轨色彩归一化（supports_input + convert）
//   metal_compositor_renderer.mm    —— 多轨图层合成（render）
//
// 三者必须共享同一份 Impl：MTLDevice / 命令队列 / 共享事件时间线 / 纹理池都只有一份，
// 因此对外仍然是单个 MetalRenderer 实例（同时实现 hal::IRenderer 与
// hal::IColorConvertRenderer），不存在两个可独立构造的 renderer。
//
// 未来加入 Effect 等跨节点融合时，命令缓冲的归属需要上移到节点，届时再把
// 提交/持有帧的逻辑从各实现单元上提，而不是各自持有一条命令队列。

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "yacut/core/coroutine/callback_awaiter.hpp"
#include "yacut/core/cube_lut.hpp"
#include "yacut/core/platform_profile.hpp"
#include "yacut/platform/apple/metal_renderer.hpp"
#include "yacut/platform/apple/metal_texture_storage.hpp"

namespace yacut::platform::apple {

// 由 metal_custom_shader_renderer.mm 实现，随 MetalRenderer::Impl 持有并在设备销毁前释放。
std::unique_ptr<hal::ICustomShaderRenderer> create_metal_custom_shader_renderer(
    MetalGpuContext& context, id<MTLDevice> device);

inline constexpr std::array<hal::PixelFormat, 3> kOutputFormats{
    hal::PixelFormat::bgra8, hal::PixelFormat::rgba8, hal::PixelFormat::rgba16f};
inline constexpr std::array<hal::TransferFunction, 3> kTransferFunctions{
    hal::TransferFunction::sdr, hal::TransferFunction::srgb, hal::TransferFunction::linear};
inline constexpr std::uint32_t kMaxTextureSize = 8192;
inline constexpr std::uint32_t kMaxLayerCount =
    core::memory_profile() == core::MemoryProfile::desktop ? 1024U : 64U;

inline constexpr std::size_t kFormatCount = 3;

inline constexpr std::size_t format_index(hal::PixelFormat fmt) noexcept {
  if (fmt == hal::PixelFormat::rgba8) return 1U;
  if (fmt == hal::PixelFormat::rgba16f) return 2U;
  return 0U;
}

// convert 片元的 uniform，须与 metal_color_convert_shaders.hpp 中的 MSL 布局一致。
struct ColorConvertUniformsCpu {
  float y_offset = 16.0F / 255.0F;
  float y_scale = 255.0F / 219.0F;
  float r_v = 1.5748F;
  float g_u = -0.187324F;
  float g_v = -0.468124F;
  float b_u = 1.8556F;
  float chroma_scale = 255.0F / 224.0F;
  std::uint32_t rotation_cw = 0;
  std::uint32_t flip_horizontal = 0;
  std::uint32_t apply_gamut = 0;
  std::uint32_t src_transfer = 1;
  std::uint32_t dst_transfer = 1;
  std::uint32_t src_premultiplied = 0;
  std::uint32_t dst_premultiplied = 1;
  float sample_scale = 1.0F;
  float chroma_zero = 128.0F / 255.0F;
  float gamut_row0[4] = {1.0F, 0.0F, 0.0F, 0.0F};
  float gamut_row1[4] = {0.0F, 1.0F, 0.0F, 0.0F};
  float gamut_row2[4] = {0.0F, 0.0F, 1.0F, 0.0F};
  float hdr_peak_nits = 1000.0F;
  std::uint32_t preserve_hdr_linear = 0;
  float lut_size = 0.0F;
  std::uint32_t lut_shaper = 0;  // 0=none, 1=acescct
};
static_assert(sizeof(ColorConvertUniformsCpu) == 128);

// compose 片元的 uniform，须与 metal_color_convert_shaders.hpp 中的 MSL 布局一致。
struct ComposeUniformsCpu {
  float col0[4];
  float col1[4];
  float col2[4];
  float col3[4];
  float src_size[2];
  float dst_size[2];
  float opacity;
  std::uint32_t multiply_mode;
  std::uint32_t src_is_straight;
  std::uint32_t pad1;
  float crop_rect[4];  // [u0, v0, u1, v1]
};

// 可编程 ping-pong 混合片元（overlay / soft_light）的 uniform，须与 MSL ComposeBlendUniforms 一致。
struct ComposeBlendUniformsCpu {
  float inv_mat[4];
  float translate[2];
  float src_size[2];
  float dst_size[2];
  float opacity;
  std::uint32_t blend_mode;
  std::uint32_t src_is_straight;
  std::uint32_t is_linear;
  float pad0[2];
  float crop_rect[4];
};
static_assert(sizeof(ComposeBlendUniformsCpu) == 80);

// color_grade 片元的 uniform，须与 MSL ColorGradeUniforms 逐字节一致。
struct ColorGradeUniformsCpu {
  float wb_gain[4] = {1.0F, 1.0F, 1.0F, 0.0F};
  float domain_min[4] = {0.0F, 0.0F, 0.0F, 0.0F};
  float domain_max[4] = {1.0F, 1.0F, 1.0F, 0.0F};
  float in_black = 0.0F;
  float in_white = 1.0F;
  float gamma = 1.0F;
  float out_black = 0.0F;
  float out_white = 1.0F;
  float lut_intensity = 1.0F;
  float intensity = 1.0F;
  float lut_size = 0.0F;
  std::uint32_t flags = 0;
  std::uint32_t lut_space = 0;
  std::uint32_t src_transfer = 0;
  std::uint32_t dst_transfer = 0;
};
static_assert(sizeof(ColorGradeUniformsCpu) == 96);

// clahe 计算与片元的 uniform，须与 MSL ClaheUniforms 逐字节一致。
struct ClaheUniformsCpu {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint32_t tiles_x = 8;
  std::uint32_t tiles_y = 8;
  float clip_limit = 2.0F;
  float strength = 0.5F;
  float global_blend = 0.25F;
  std::uint32_t src_transfer = 0;
  std::uint32_t dst_transfer = 0;
  std::uint32_t pad0 = 0;
  std::uint32_t pad1 = 0;
  std::uint32_t pad2 = 0;
};
static_assert(sizeof(ClaheUniformsCpu) == 48);

struct MetalLut3DEntry {
  std::uint64_t hash = 0;
  std::uint32_t edge_size = 0;
  id<MTLTexture> texture = nil;
};

struct MetalRenderer::Impl {
  explicit Impl(MetalGpuContext& ctx);
  ~Impl();

  id<MTLTexture> ensure_color_lut_texture(const core::BakedColorLut3D* lut) noexcept;

  id<MTLDevice> device = nil;
  bool ready = false;
  std::atomic<std::int64_t> latency_ns{0};

  id<MTLLibrary> library = nil;
  id<MTLSamplerState> linear_sampler = nil;
  id<MTLTexture> dummy_lut_3d = nil;
  std::mutex lut_mutex;
  std::vector<MetalLut3DEntry> lut3d_cache;
  std::array<id<MTLRenderPipelineState>, kFormatCount> pso_nv12{nil, nil, nil};
  std::array<id<MTLRenderPipelineState>, kFormatCount> pso_yuv420p{nil, nil, nil};
  std::array<id<MTLRenderPipelineState>, kFormatCount> pso_yuva{nil, nil, nil};
  std::array<id<MTLRenderPipelineState>, kFormatCount> pso_rgb{nil, nil, nil};
  std::array<std::array<id<MTLRenderPipelineState>, 4>, kFormatCount> pso_compose{};
  std::array<id<MTLRenderPipelineState>, kFormatCount> pso_compose_blend{nil, nil, nil};
  std::array<id<MTLRenderPipelineState>, kFormatCount> pso_color_grade{nil, nil, nil};
  id<MTLComputePipelineState> cps_clahe_hist = nil;
  id<MTLComputePipelineState> cps_clahe_cdf = nil;
  std::array<id<MTLRenderPipelineState>, kFormatCount> pso_clahe_apply{nil, nil, nil};
  std::unique_ptr<hal::ICustomShaderRenderer> custom_shader;
};

// 离屏单输入 Pass 公共校验与输出纹理申请（color_grade / clahe 共用）。
struct PreparedMetalOffscreen {
  const hal::GpuTexture* in_tex = nullptr;
  hal::GpuTexture* out_gpu = nullptr;
  core::FrameRef out_frame;
  std::size_t fmt_idx = 0;
  bool async = false;
  std::shared_ptr<core::CallbackAwaiter> done;
  id<MTLCommandQueue> queue = nil;
  id<MTLTexture> src_tex = nil;
  id<MTLTexture> dst_tex = nil;
};

inline core::ErrorCode prepare_metal_offscreen(
    MetalGpuContext& context, const core::FrameRef& input,
    const hal::TextureDescriptor& out_desc, const hal::ColorInfo& output_color,
    const core::VideoToken& token, PreparedMetalOffscreen& out) {
  if (token.cancelled()) {
    return core::ErrorCode::cancelled;
  }
  if (!input.valid() || out_desc.width == 0 || out_desc.height == 0 ||
      out_desc.width > kMaxTextureSize || out_desc.height > kMaxTextureSize) {
    return core::ErrorCode::invalid_argument;
  }
  if (out_desc.format != hal::PixelFormat::bgra8 &&
      out_desc.format != hal::PixelFormat::rgba8 &&
      out_desc.format != hal::PixelFormat::rgba16f) {
    return core::ErrorCode::unsupported_format;
  }
  out.in_tex = input.as<hal::GpuTexture>();
  if (out.in_tex == nullptr || out.in_tex->width == 0 || out.in_tex->height == 0) {
    return core::ErrorCode::invalid_argument;
  }
  core::BufferHandle out_handle = context.texture_pool(out_desc).acquire();
  if (!out_handle.valid()) {
    return core::ErrorCode::render_failed;
  }
  out.out_gpu = out_handle.as<hal::GpuTexture>();
  out.out_gpu->color = output_color;
  if (out_desc.format == hal::PixelFormat::rgba16f) {
    out.out_gpu->color.bit_depth = hal::BitDepth::float16;
    if (out.out_gpu->color.transfer == hal::TransferFunction::unspecified) {
      out.out_gpu->color.transfer = hal::TransferFunction::linear;
    }
  }
  out.out_gpu->completion_fence = 0;
  out.out_frame = core::FrameRef(std::move(out_handle));
  out.fmt_idx = format_index(out_desc.format);
  out.async = (out_desc.kind == hal::TextureKind::native_texture) && context.timeline_available();
  out.done = std::make_shared<core::CallbackAwaiter>(&context.executor());
  out.queue = (__bridge id<MTLCommandQueue>)context.native_command_queue();
  out.dst_tex = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(out.out_frame, 0);
  out.src_tex = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(input, 0);
  if (out.queue == nil || out.dst_tex == nil || out.src_tex == nil) {
    return core::ErrorCode::render_failed;
  }
  return core::ErrorCode::none;
}

// 提交离屏渲染命令缓冲并挂接纹理生命周期保活 + MTLSharedEvent 时间线或同步完成回调。
inline std::uint64_t commit_offscreen_command_buffer(
    MetalGpuContext& context, id<MTLCommandBuffer> cmd,
    std::vector<core::FrameRef> held_frames, bool async,
    const std::shared_ptr<core::CallbackAwaiter>& done) {
  struct CompletionState {
    std::vector<core::FrameRef> frames;
    std::shared_ptr<void> guard;
    std::shared_ptr<core::CallbackAwaiter> awaiter;
  };
  auto state = std::make_shared<CompletionState>(CompletionState{
      std::move(held_frames),
      context.track_command_completion(),
      async ? nullptr : done,
  });
  std::uint64_t seq = 0;
  if (async) {
    seq = context.next_timeline_value();
    [cmd encodeSignalEvent:(__bridge id<MTLSharedEvent>)context.native_shared_event() value:seq];
  }
  [cmd addCompletedHandler:^(id<MTLCommandBuffer>) {
    state->frames.clear();
    state->guard.reset();
    if (state->awaiter != nullptr) {
      auto aw = std::move(state->awaiter);
      aw->complete();
    }
  }];
  [cmd commit];
  return seq;
}

// 离屏渲染完成后统一检查取消令牌并按需将纹理回读到 CPU 缓冲。
inline core::ErrorCode finalize_offscreen_render_frame(
    const hal::TextureDescriptor& out_desc, const core::VideoToken& token,
    core::FrameRef& out_frame) {
  if (token.cancelled()) {
    return core::ErrorCode::cancelled;
  }
  if (out_desc.kind == hal::TextureKind::cpu_buffer &&
      !MetalGpuContext::readback_to_cpu(out_frame)) {
    return core::ErrorCode::render_failed;
  }
  return core::ErrorCode::none;
}

}  // namespace yacut::platform::apple
