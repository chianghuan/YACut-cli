// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// Metal Color Convert Renderer：单轨色彩归一化 Pass。
//
// 输入 NV12 / YUV420P / BGRA8 / RGBA8，在片元着色器内一次性完成
//   Range(limited/full) + YUV→RGB Matrix + 线性光 Primaries 3×3 + 朝向/SAR 归一化，
// 输出 BGRA8 / RGBA8 native_texture。
// 这里的 MSL 库、采样器、PSO 与命令队列都来自 metal_renderer.mm 建立的同一份 Impl。

#include "yacut/platform/apple/metal_renderer_internal.hpp"

#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "yacut/core/color_math.hpp"
#include "yacut/core/coroutine/callback_awaiter.hpp"
#include "yacut/core/executor/executor.hpp"

namespace yacut::platform::apple {
namespace {

bool is_10bit_input(hal::PixelFormat fmt) noexcept {
  return fmt == hal::PixelFormat::p010 || fmt == hal::PixelFormat::yuv420p10le ||
         fmt == hal::PixelFormat::yuv422p10le || fmt == hal::PixelFormat::yuv444p10le ||
         fmt == hal::PixelFormat::yuva420p10le || fmt == hal::PixelFormat::yuva422p10le ||
         fmt == hal::PixelFormat::yuva444p10le;
}

ColorConvertUniformsCpu make_color_uniforms(
    const hal::ColorInfo& src, const hal::ColorInfo& dst, hal::PixelFormat input_format,
    const std::optional<hal::HdrStaticMetadata>& hdr_metadata, int rotation_cw,
    bool flip_horizontal, bool dst_is_linear, bool preserve_hdr_linear,
    const core::BakedColorLut3D* color_lut) noexcept {
  ColorConvertUniformsCpu u;
  const bool is_10bit = is_10bit_input(input_format);
  const bool is_msb = (input_format == hal::PixelFormat::p010);
  const core::color_math::YuvToRgbCoeffs yuv =
      core::color_math::yuv_to_rgb_coeffs(src.matrix, src.range, is_10bit, is_msb);
  u.y_offset = yuv.y_offset;
  u.y_scale = yuv.y_scale;
  u.r_v = yuv.r_v;
  u.g_u = yuv.g_u;
  u.g_v = yuv.g_v;
  u.b_u = yuv.b_u;
  u.chroma_scale = yuv.chroma_scale;
  u.sample_scale = yuv.sample_scale;
  u.chroma_zero = yuv.chroma_zero;
  u.hdr_peak_nits = core::color_math::effective_hdr_peak_nits(src.transfer, hdr_metadata);
  u.preserve_hdr_linear = (dst_is_linear && preserve_hdr_linear) ? 1U : 0U;

  const int norm_rot = ((rotation_cw % 360) + 360) % 360;
  u.rotation_cw = static_cast<std::uint32_t>(norm_rot);
  u.flip_horizontal = flip_horizontal ? 1U : 0U;

  u.src_transfer = core::color_math::transfer_code(src.transfer);
  u.dst_transfer = dst_is_linear ? core::color_math::kTransferLinear
                                 : core::color_math::transfer_code(dst.transfer);
  u.src_premultiplied = (src.alpha == hal::AlphaMode::premultiplied) ? 1U : 0U;
  u.dst_premultiplied = (dst.alpha == hal::AlphaMode::premultiplied) ? 1U : 0U;

  const hal::ColorPrimaries sp = core::color_math::effective_primaries(src.primaries);
  const hal::ColorPrimaries dp = core::color_math::effective_primaries(dst.primaries);
  if (sp != dp) {
    const core::color_math::Mat3 m = core::color_math::gamut_matrix(sp, dp);
    u.apply_gamut = 1U;
    for (int j = 0; j < 3; ++j) {
      u.gamut_row0[j] = m.m[0][j];
      u.gamut_row1[j] = m.m[1][j];
      u.gamut_row2[j] = m.m[2][j];
    }
  }
  if (color_lut != nullptr && color_lut->valid()) {
    u.lut_size = static_cast<float>(color_lut->edge_size);
    u.lut_shaper = (color_lut->shaper == core::ColorShaperMode::acescct) ? 1U : 0U;
  }
  return u;
}

}  // namespace

bool MetalRenderer::supports_input(hal::PixelFormat format) const noexcept {
  if (!valid()) {
    return false;
  }
  return format == hal::PixelFormat::nv12 || format == hal::PixelFormat::yuv420p ||
         format == hal::PixelFormat::yuv422p || format == hal::PixelFormat::yuv444p ||
         format == hal::PixelFormat::yuva420p || format == hal::PixelFormat::yuva422p ||
         format == hal::PixelFormat::yuva444p || format == hal::PixelFormat::p010 ||
         format == hal::PixelFormat::yuv420p10le || format == hal::PixelFormat::yuv422p10le ||
         format == hal::PixelFormat::yuv444p10le || format == hal::PixelFormat::yuva420p10le ||
         format == hal::PixelFormat::yuva422p10le || format == hal::PixelFormat::yuva444p10le ||
         format == hal::PixelFormat::bgra8 || format == hal::PixelFormat::rgba8;
}

core::Task<core::Expected<hal::RenderResult>> MetalRenderer::render(
    const hal::ColorConvertRequest& request, const core::VideoToken& token) {
  co_await core::schedule_on(context_.executor());

  if (!valid()) {
    co_return core::ErrorCode::not_ready;
  }
  if (token.cancelled()) {
    co_return core::ErrorCode::cancelled;
  }
  if (!request.input.valid() || request.output_width == 0 || request.output_height == 0 ||
      request.output_width > kMaxTextureSize || request.output_height > kMaxTextureSize) {
    co_return core::ErrorCode::invalid_argument;
  }
  if (request.output_format != hal::PixelFormat::bgra8 &&
      request.output_format != hal::PixelFormat::rgba8 &&
      request.output_format != hal::PixelFormat::rgba16f) {
    co_return core::ErrorCode::unsupported_format;
  }

  const auto* in_tex = request.input.as<hal::GpuTexture>();
  if (in_tex == nullptr || !supports_input(in_tex->format)) {
    co_return core::ErrorCode::unsupported_format;
  }
  // 允许 HDR（PQ / HLG）输入经 BT.2390 色调映射至 SDR / 线性 BT.709 工作空间；
  // HDR 直通输出当前阶段仍显式拒绝。
  if (request.output_color.hdr()) {
    co_return core::ErrorCode::unsupported_format;
  }

  const auto started = std::chrono::steady_clock::now();
  const hal::TextureDescriptor out_desc{hal::TextureKind::native_texture, request.output_format,
                                        request.output_width, request.output_height};
  core::BufferHandle out_handle = context_.texture_pool(out_desc).acquire();
  if (!out_handle.valid()) {
    co_return core::ErrorCode::render_failed;
  }
  auto* out_gpu = out_handle.as<hal::GpuTexture>();
  out_gpu->color = request.output_color;
  if (request.output_format == hal::PixelFormat::rgba16f) {
    out_gpu->color.bit_depth = hal::BitDepth::float16;
    if (out_gpu->color.transfer == hal::TransferFunction::unspecified) {
      out_gpu->color.transfer = hal::TransferFunction::linear;
    }
  }
  out_gpu->completion_fence = 0;

  core::FrameRef out_frame(std::move(out_handle));
  // convert 的输出恒为 native 纹理：有共享事件时提交即返回，就绪序号随帧传播。
  const bool async = context_.timeline_available();
  std::uint64_t seq = 0;
  auto done = std::make_shared<core::CallbackAwaiter>(&context_.executor());
  bool committed = false;

  @autoreleasepool {
    id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)context_.native_command_queue();
    id<MTLTexture> dst_tex = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(out_frame, 0);
    if (queue == nil || dst_tex == nil) {
      co_return core::ErrorCode::render_failed;
    }

    const std::size_t fmt_idx = format_index(request.output_format);
    id<MTLRenderPipelineState> pso = nil;
    if (in_tex->format == hal::PixelFormat::nv12 || in_tex->format == hal::PixelFormat::p010) {
      pso = impl_->pso_nv12[fmt_idx];
    } else if (in_tex->format == hal::PixelFormat::yuv420p ||
               in_tex->format == hal::PixelFormat::yuv422p ||
               in_tex->format == hal::PixelFormat::yuv444p ||
               in_tex->format == hal::PixelFormat::yuv420p10le ||
               in_tex->format == hal::PixelFormat::yuv422p10le ||
               in_tex->format == hal::PixelFormat::yuv444p10le) {
      pso = impl_->pso_yuv420p[fmt_idx];
    } else if (in_tex->format == hal::PixelFormat::yuva420p ||
               in_tex->format == hal::PixelFormat::yuva422p ||
               in_tex->format == hal::PixelFormat::yuva444p ||
               in_tex->format == hal::PixelFormat::yuva420p10le ||
               in_tex->format == hal::PixelFormat::yuva422p10le ||
               in_tex->format == hal::PixelFormat::yuva444p10le) {
      pso = impl_->pso_yuva[fmt_idx];
    } else {
      pso = impl_->pso_rgb[fmt_idx];
    }
    if (pso == nil) {
      co_return core::ErrorCode::render_failed;
    }

    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    if (cmd == nil) {
      co_return core::ErrorCode::render_failed;
    }

    MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = dst_tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rpd];
    if (enc == nil) {
      co_return core::ErrorCode::render_failed;
    }

    [enc setRenderPipelineState:pso];
    [enc setFragmentSamplerState:impl_->linear_sampler atIndex:0];

    const core::BakedColorLut3D* active_lut =
        (request.color_lut != nullptr && request.color_lut->valid()) ? request.color_lut.get()
                                                                     : nullptr;
    id<MTLTexture> lut_tex = impl_->ensure_color_lut_texture(active_lut);
    const bool lut_bound = (active_lut != nullptr && lut_tex != nil && lut_tex != impl_->dummy_lut_3d);
    if (lut_tex != nil) {
      [enc setFragmentTexture:lut_tex atIndex:4];
    }

    const bool dst_is_linear = (request.output_format == hal::PixelFormat::rgba16f &&
                                out_gpu->color.transfer == hal::TransferFunction::linear);
    const ColorConvertUniformsCpu uniforms = make_color_uniforms(
        in_tex->color, out_gpu->color, in_tex->format, request.hdr_metadata, request.rotation_cw,
        request.flip_horizontal, dst_is_linear, request.preserve_hdr_linear,
        lut_bound ? active_lut : nullptr);
    [enc setFragmentBytes:&uniforms length:sizeof(uniforms) atIndex:0];

    if (in_tex->format == hal::PixelFormat::nv12 || in_tex->format == hal::PixelFormat::p010) {
      id<MTLTexture> ty = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(request.input, 0);
      id<MTLTexture> tuv =
          (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(request.input, 1);
      if (ty == nil || tuv == nil) {
        [enc endEncoding];
        co_return core::ErrorCode::render_failed;
      }
      [enc setFragmentTexture:ty atIndex:0];
      [enc setFragmentTexture:tuv atIndex:1];
    } else if (in_tex->format == hal::PixelFormat::yuv420p ||
               in_tex->format == hal::PixelFormat::yuv422p ||
               in_tex->format == hal::PixelFormat::yuv444p ||
               in_tex->format == hal::PixelFormat::yuv420p10le ||
               in_tex->format == hal::PixelFormat::yuv422p10le ||
               in_tex->format == hal::PixelFormat::yuv444p10le) {
      id<MTLTexture> ty = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(request.input, 0);
      id<MTLTexture> tu = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(request.input, 1);
      id<MTLTexture> tv = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(request.input, 2);
      if (ty == nil || tu == nil || tv == nil) {
        [enc endEncoding];
        co_return core::ErrorCode::render_failed;
      }
      [enc setFragmentTexture:ty atIndex:0];
      [enc setFragmentTexture:tu atIndex:1];
      [enc setFragmentTexture:tv atIndex:2];
    } else if (in_tex->format == hal::PixelFormat::yuva420p ||
               in_tex->format == hal::PixelFormat::yuva422p ||
               in_tex->format == hal::PixelFormat::yuva444p ||
               in_tex->format == hal::PixelFormat::yuva420p10le ||
               in_tex->format == hal::PixelFormat::yuva422p10le ||
               in_tex->format == hal::PixelFormat::yuva444p10le) {
      id<MTLTexture> ty = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(request.input, 0);
      id<MTLTexture> tu = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(request.input, 1);
      id<MTLTexture> tv = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(request.input, 2);
      id<MTLTexture> ta = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(request.input, 3);
      if (ty == nil || tu == nil || tv == nil || ta == nil) {
        [enc endEncoding];
        co_return core::ErrorCode::render_failed;
      }
      [enc setFragmentTexture:ty atIndex:0];
      [enc setFragmentTexture:tu atIndex:1];
      [enc setFragmentTexture:tv atIndex:2];
      [enc setFragmentTexture:ta atIndex:3];
    } else {
      id<MTLTexture> trgb =
          (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(request.input, 0);
      if (trgb == nil) {
        [enc endEncoding];
        co_return core::ErrorCode::render_failed;
      }
      [enc setFragmentTexture:trgb atIndex:0];
    }

    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];

    // 输入与输出各多持一份引用直到命令缓冲完成：缓冲引用计数归零会立即归还池，
    // 若此时 GPU 仍在读写，池就会把同一纹理发给下一个使用者。
    auto held = std::make_shared<std::vector<core::FrameRef>>();
    held->push_back(request.input);
    held->push_back(out_frame);
    auto completion_guard =
        std::make_shared<std::shared_ptr<void>>(context_.track_command_completion());
    [cmd addCompletedHandler:^(id<MTLCommandBuffer>) {
      held->clear();
      completion_guard->reset();
    }];

    if (async) {
      // 同一命令队列按 commit 顺序执行且自动跟踪资源依赖，因此只需推进时间线，
      // 不需要显式编码对上游序号的等待。
      seq = context_.next_timeline_value();
      [cmd encodeSignalEvent:(__bridge id<MTLSharedEvent>)context_.native_shared_event()
                       value:seq];
    } else {
      [cmd addCompletedHandler:^(id<MTLCommandBuffer>) {
        done->complete();
      }];
    }
    [cmd commit];
    committed = true;
  }

  if (!committed) {
    co_return core::ErrorCode::render_failed;
  }
  if (async) {
    out_gpu->completion_fence = seq;
    out_frame.set_sync(core::FrameSync{seq});
  } else {
    co_await *done;
  }

  if (token.cancelled()) {
    co_return core::ErrorCode::cancelled;
  }
  const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - started);
  co_return hal::RenderResult{std::move(out_frame), seq, elapsed};
}

}  // namespace yacut::platform::apple
