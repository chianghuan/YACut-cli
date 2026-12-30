// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// Apple Metal 双图层画布空间遮罩合成渲染器（hal::IMaskRenderer）：
// - 严格亲和于 MetalGpuContext::executor() 单线程串行执行器；
// - 将主图层 content 与蒙版图层 matte 经各自 4×4 画布逆矩阵映射回源纹理 UV，
//   越界与 crop_rect 之外严格采样为 (0, 0, 0, 0)；
// - 支持 Alpha / InvAlpha / Luma / InvLuma 四种遮罩模式，并在 RGBA16F 线性工作空间下
//   无损保留 > 1.0 的 HDR 高光值（严禁对 content.rgb 施加 [0, 1] 截断）。

#include "yacut/platform/apple/metal_renderer_internal.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "yacut/core/coroutine/callback_awaiter.hpp"
#include "yacut/core/executor/executor.hpp"
#include "yacut/platform/common/compositor_blend.hpp"

namespace yacut::platform::apple {
namespace {

inline constexpr const char* kMetalMaskApplyShaderSource = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct MaskVertexOut {
  float4 position [[position]];
  float2 v_uv [[user(locn0)]];
};

vertex MaskVertexOut mf_mask_apply_vertex(uint vid [[vertex_id]]) {
  const float2 pos[3] = {
      float2(-1.0,  1.0),
      float2( 3.0,  1.0),
      float2(-1.0, -3.0),
  };
  const float2 uv[3] = {
      float2(0.0, 0.0),
      float2(2.0, 0.0),
      float2(0.0, 2.0),
  };
  MaskVertexOut out;
  out.position = float4(pos[vid], 0.0, 1.0);
  out.v_uv = uv[vid];
  return out;
}

struct MaskApplyUniforms {
  float4 content_inv_mat;
  float4 content_crop;
  float2 content_translate;
  float2 content_size;
  float4 matte_inv_mat;
  float4 matte_crop;
  float2 matte_translate;
  float2 matte_size;
  float2 dst_size;
  float content_opacity;
  float matte_opacity;
  uint mode;
  uint flags;
  uint2 pad;
};

static inline float4 sample_mask_layer(texture2d<float> tex, sampler samp, float2 dst_px,
                                       float4 inv_mat, float2 translate, float2 src_size,
                                       float4 crop_rect, float opacity, bool valid,
                                       bool is_straight) {
  if (!valid || opacity <= 0.0f) {
    return float4(0.0f);
  }
  float2 d = dst_px - translate;
  float2 src_px = float2(inv_mat.x * d.x + inv_mat.y * d.y,
                         inv_mat.z * d.x + inv_mat.w * d.y);
  float2 uv = src_px / src_size;
  if (uv.x < crop_rect.x || uv.x >= crop_rect.z ||
      uv.y < crop_rect.y || uv.y >= crop_rect.w) {
    return float4(0.0f);
  }
  float4 c = tex.sample(samp, uv);
  if (is_straight) {
    c.rgb *= clamp(c.a, 0.0f, 1.0f);
  }
  return c * clamp(opacity, 0.0f, 1.0f);
}

fragment float4 mf_mask_apply_fragment(MaskVertexOut in [[stage_in]],
                                       texture2d<float> content_tex [[texture(0)]],
                                       texture2d<float> matte_tex [[texture(1)]],
                                       sampler samp [[sampler(0)]],
                                       constant MaskApplyUniforms& u [[buffer(0)]]) {
  float2 dst_px = in.v_uv * u.dst_size;
  bool content_valid = (u.flags & 1u) != 0u;
  bool content_straight = (u.flags & 2u) != 0u;
  bool matte_valid = (u.flags & 4u) != 0u;
  bool matte_straight = (u.flags & 8u) != 0u;

  float4 c = sample_mask_layer(content_tex, samp, dst_px, u.content_inv_mat, u.content_translate,
                               u.content_size, u.content_crop, u.content_opacity, content_valid,
                               content_straight);
  float4 m = sample_mask_layer(matte_tex, samp, dst_px, u.matte_inv_mat, u.matte_translate,
                               u.matte_size, u.matte_crop, u.matte_opacity, matte_valid,
                               matte_straight);

  float w = 0.0f;
  if (u.mode == 0u) {
    w = clamp(m.a, 0.0f, 1.0f);
  } else if (u.mode == 1u) {
    w = 1.0f - clamp(m.a, 0.0f, 1.0f);
  } else if (u.mode == 2u) {
    w = clamp(dot(m.rgb, float3(0.2126f, 0.7152f, 0.0722f)), 0.0f, 1.0f);
  } else {
    w = 1.0f - clamp(dot(m.rgb, float3(0.2126f, 0.7152f, 0.0722f)), 0.0f, 1.0f);
  }
  return c * w;
}
)MSL";

struct MaskApplyUniformsCpu {
  float content_inv_mat[4] = {1.0F, 0.0F, 0.0F, 1.0F};
  float content_crop[4] = {0.0F, 0.0F, 1.0F, 1.0F};
  float content_translate[2] = {0.0F, 0.0F};
  float content_size[2] = {1.0F, 1.0F};
  float matte_inv_mat[4] = {1.0F, 0.0F, 0.0F, 1.0F};
  float matte_crop[4] = {0.0F, 0.0F, 1.0F, 1.0F};
  float matte_translate[2] = {0.0F, 0.0F};
  float matte_size[2] = {1.0F, 1.0F};
  float dst_size[2] = {1.0F, 1.0F};
  float content_opacity = 0.0F;
  float matte_opacity = 0.0F;
  std::uint32_t mode = 0U;
  std::uint32_t flags = 0U;
  std::uint32_t pad[2] = {0U, 0U};
};
static_assert(sizeof(MaskApplyUniformsCpu) == 128);

bool resolve_metal_mask_layer(const hal::RenderLayer& layer, __strong id<MTLTexture>& out_tex,
                              float out_inv_mat[4], float out_crop[4], float out_translate[2],
                              float out_size[2], float& out_opacity, bool& out_active,
                              bool& out_is_straight, core::ErrorCode& out_err) noexcept {
  out_tex = nil;
  out_opacity = 0.0F;
  out_active = false;
  out_is_straight = false;
  out_err = core::ErrorCode::none;

  if (!layer.texture.valid()) {
    return true;
  }
  const auto* meta = layer.texture.as<hal::GpuTexture>();
  if (meta == nullptr || meta->width == 0 || meta->height == 0) {
    out_err = core::ErrorCode::invalid_argument;
    return false;
  }
  id<MTLTexture> tex = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(layer.texture, 0);
  if (tex == nil) {
    out_err = core::ErrorCode::unsupported_format;
    return false;
  }
  out_tex = tex;

  std::array<float, 4> crop{};
  const float opacity = std::clamp(layer.opacity, 0.0F, 1.0F);
  const float m00 = layer.transform[0];
  const float m10 = layer.transform[1];
  const float m01 = layer.transform[4];
  const float m11 = layer.transform[5];
  const float det = m00 * m11 - m01 * m10;
  if (opacity <= 0.0F || !common::try_clamp_crop_rect(layer.crop_rect, crop) ||
      std::abs(det) < 1e-8F) {
    return true;
  }

  const float inv_det = 1.0F / det;
  out_inv_mat[0] = m11 * inv_det;
  out_inv_mat[1] = -m01 * inv_det;
  out_inv_mat[2] = -m10 * inv_det;
  out_inv_mat[3] = m00 * inv_det;
  out_crop[0] = crop[0];
  out_crop[1] = crop[1];
  out_crop[2] = crop[2];
  out_crop[3] = crop[3];
  out_translate[0] = layer.transform[12];
  out_translate[1] = layer.transform[13];
  out_size[0] = static_cast<float>(meta->width);
  out_size[1] = static_cast<float>(meta->height);
  out_opacity = opacity;
  out_is_straight = (meta->color.alpha == hal::AlphaMode::straight);
  out_active = true;
  return true;
}

class MetalMaskRenderer final : public hal::IMaskRenderer {
 public:
  MetalMaskRenderer(MetalGpuContext& context, id<MTLDevice> device,
                    id<MTLSamplerState> linear_sampler, std::atomic<std::int64_t>& latency_ns)
      : context_(context),
        device_(device),
        linear_sampler_(linear_sampler),
        latency_ns_(latency_ns) {
    @autoreleasepool {
      if (device_ == nil || linear_sampler_ == nil) {
        return;
      }
      NSError* err = nil;
      MTLCompileOptions* opts = [[MTLCompileOptions alloc] init];
      NSString* src = [NSString stringWithUTF8String:kMetalMaskApplyShaderSource];
      library_ = [device_ newLibraryWithSource:src options:opts error:&err];
      if (library_ == nil) {
        return;
      }
      id<MTLFunction> vs = [library_ newFunctionWithName:@"mf_mask_apply_vertex"];
      id<MTLFunction> fs = [library_ newFunctionWithName:@"mf_mask_apply_fragment"];
      if (vs == nil || fs == nil) {
        return;
      }

      const std::array<MTLPixelFormat, kFormatCount> fmts{
          MTLPixelFormatBGRA8Unorm, MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA16Float};
      bool ok = true;
      for (std::size_t f = 0; f < kFormatCount; ++f) {
        MTLRenderPipelineDescriptor* desc = [[MTLRenderPipelineDescriptor alloc] init];
        desc.vertexFunction = vs;
        desc.fragmentFunction = fs;
        desc.colorAttachments[0].pixelFormat = fmts[f];
        desc.colorAttachments[0].blendingEnabled = NO;
        NSError* pso_err = nil;
        pso_[f] = [device_ newRenderPipelineStateWithDescriptor:desc error:&pso_err];
        if (pso_[f] == nil) {
          ok = false;
          break;
        }
      }
      ready_ = ok;
    }
  }

  ~MetalMaskRenderer() override {
    @autoreleasepool {
      for (std::size_t f = 0; f < kFormatCount; ++f) {
        pso_[f] = nil;
      }
      library_ = nil;
      linear_sampler_ = nil;
      device_ = nil;
      ready_ = false;
    }
  }

  bool valid() const noexcept { return ready_ && context_.valid(); }

  core::Task<core::Expected<hal::RenderResult>> render(const hal::MaskApplyRequest& request,
                                                       const core::VideoToken& token) override {
    co_await core::schedule_on(context_.executor());

    if (!valid()) {
      co_return core::ErrorCode::not_ready;
    }
    if (token.cancelled()) {
      co_return core::ErrorCode::cancelled;
    }

    const hal::TextureDescriptor out_desc = request.output;
    if (out_desc.width == 0 || out_desc.height == 0 || out_desc.width > kMaxTextureSize ||
        out_desc.height > kMaxTextureSize) {
      co_return core::ErrorCode::invalid_argument;
    }
    if (out_desc.format != hal::PixelFormat::bgra8 && out_desc.format != hal::PixelFormat::rgba8 &&
        out_desc.format != hal::PixelFormat::rgba16f) {
      co_return core::ErrorCode::unsupported_format;
    }
    if (out_desc.kind != hal::TextureKind::native_texture &&
        out_desc.kind != hal::TextureKind::cpu_buffer) {
      co_return core::ErrorCode::unsupported_format;
    }
    if (request.output_color.hdr()) {
      co_return core::ErrorCode::unsupported_format;
    }

    const auto started = std::chrono::steady_clock::now();
    MaskApplyUniformsCpu u{};
    u.dst_size[0] = static_cast<float>(out_desc.width);
    u.dst_size[1] = static_cast<float>(out_desc.height);
    u.mode = static_cast<std::uint32_t>(request.mode);

    id<MTLTexture> content_tex = nil;
    id<MTLTexture> matte_tex = nil;
    bool content_active = false;
    bool content_straight = false;
    bool matte_active = false;
    bool matte_straight = false;
    core::ErrorCode layer_err = core::ErrorCode::none;

    @autoreleasepool {
      if (!resolve_metal_mask_layer(request.content, content_tex, u.content_inv_mat,
                                    u.content_crop, u.content_translate, u.content_size,
                                    u.content_opacity, content_active, content_straight,
                                    layer_err)) {
        co_return layer_err;
      }
      if (!resolve_metal_mask_layer(request.matte, matte_tex, u.matte_inv_mat, u.matte_crop,
                                    u.matte_translate, u.matte_size, u.matte_opacity,
                                    matte_active, matte_straight, layer_err)) {
        co_return layer_err;
      }
    }

    if (content_active) u.flags |= 1U;
    if (content_straight) u.flags |= 2U;
    if (matte_active) u.flags |= 4U;
    if (matte_straight) u.flags |= 8U;

    core::BufferHandle out_handle = context_.texture_pool(out_desc).acquire();
    if (!out_handle.valid()) {
      co_return core::ErrorCode::render_failed;
    }
    auto* out_gpu = out_handle.as<hal::GpuTexture>();
    out_gpu->color = request.output_color;
    out_gpu->color.alpha = hal::AlphaMode::premultiplied;
    if (out_desc.format == hal::PixelFormat::rgba16f) {
      out_gpu->color.bit_depth = hal::BitDepth::float16;
    }
    out_gpu->completion_fence = 0;

    core::FrameRef out_frame(std::move(out_handle));
    const bool async =
        context_.timeline_available() && out_desc.kind != hal::TextureKind::cpu_buffer;
    std::uint64_t seq = 0;
    auto done = std::make_shared<core::CallbackAwaiter>(&context_.executor());
    bool committed = false;

    @autoreleasepool {
      id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)context_.native_command_queue();
      id<MTLTexture> dst_tex =
          (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(out_frame, 0);
      if (queue == nil || dst_tex == nil) {
        co_return core::ErrorCode::render_failed;
      }

      id<MTLCommandBuffer> cmd = [queue commandBuffer];
      if (cmd == nil) {
        co_return core::ErrorCode::render_failed;
      }

      const bool should_draw =
          content_active && (matte_active || request.mode == hal::MaskMode::inv_alpha ||
                             request.mode == hal::MaskMode::inv_luma);

      MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
      rpd.colorAttachments[0].texture = dst_tex;
      rpd.colorAttachments[0].loadAction =
          should_draw ? MTLLoadActionDontCare : MTLLoadActionClear;
      rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 0.0);
      rpd.colorAttachments[0].storeAction = MTLStoreActionStore;

      id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rpd];
      if (enc == nil) {
        co_return core::ErrorCode::render_failed;
      }

      if (should_draw) {
        // 若单路纹理未提供（如 inv_alpha 下空蒙版），将其绑定到另一有效纹理槽位，由 flags 屏蔽采样。
        id<MTLTexture> bound_content = content_tex != nil ? content_tex : matte_tex;
        id<MTLTexture> bound_matte = matte_tex != nil ? matte_tex : content_tex;
        const std::size_t fmt_idx = format_index(out_desc.format);
        [enc setRenderPipelineState:pso_[fmt_idx]];
        [enc setFragmentSamplerState:linear_sampler_ atIndex:0];
        [enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [enc setFragmentTexture:bound_content atIndex:0];
        [enc setFragmentTexture:bound_matte atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
      }
      [enc endEncoding];

      auto held = std::make_shared<std::vector<core::FrameRef>>();
      held->reserve(3U);
      if (request.content.texture.valid()) {
        held->push_back(request.content.texture);
      }
      if (request.matte.texture.valid()) {
        held->push_back(request.matte.texture);
      }
      held->push_back(out_frame);
      auto completion_guard =
          std::make_shared<std::shared_ptr<void>>(context_.track_command_completion());
      [cmd addCompletedHandler:^(id<MTLCommandBuffer>) {
        held->clear();
        completion_guard->reset();
      }];

      if (async) {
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

    if (out_desc.kind == hal::TextureKind::cpu_buffer) {
      if (!MetalGpuContext::readback_to_cpu(out_frame)) {
        co_return core::ErrorCode::render_failed;
      }
    }

    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - started);
    latency_ns_.store(elapsed.count(), std::memory_order_relaxed);
    co_return hal::RenderResult{std::move(out_frame), seq, elapsed};
  }

 private:
  MetalGpuContext& context_;
  id<MTLDevice> device_ = nil;
  id<MTLLibrary> library_ = nil;
  id<MTLSamplerState> linear_sampler_ = nil;
  std::array<id<MTLRenderPipelineState>, kFormatCount> pso_{nil, nil, nil};
  std::atomic<std::int64_t>& latency_ns_;
  bool ready_ = false;
};

}  // namespace

std::unique_ptr<hal::IMaskRenderer> MetalRenderer::create_mask_renderer() {
  if (!valid() || impl_ == nullptr) {
    return nullptr;
  }
  auto renderer = std::make_unique<MetalMaskRenderer>(context_, impl_->device,
                                                      impl_->linear_sampler, impl_->latency_ns);
  if (!renderer->valid()) {
    return nullptr;
  }
  return renderer;
}

}  // namespace yacut::platform::apple
