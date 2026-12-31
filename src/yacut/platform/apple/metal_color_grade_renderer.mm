// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// Metal Color Grade Renderer：内置 builtin: "color_grade" 单 Pass 调色渲染器。
// 在单个片元着色器中融合：线性 WB Gain + ACEScct Log Levels + 预烘焙 3D Look LUT。

#include "yacut/platform/apple/metal_renderer_internal.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "yacut/core/color_math.hpp"
#include "yacut/core/coroutine/callback_awaiter.hpp"
#include "yacut/core/executor/executor.hpp"

namespace yacut::platform::apple {

core::Task<core::Expected<hal::RenderResult>> MetalRenderer::render(
    const hal::ColorGradeRequest& request, const core::VideoToken& token) {
  co_await core::schedule_on(context_.executor());

  if (!valid()) {
    co_return core::ErrorCode::not_ready;
  }
  if (token.cancelled()) {
    co_return core::ErrorCode::cancelled;
  }
  if (!request.input.valid() || request.output.width == 0 || request.output.height == 0 ||
      request.output.width > kMaxTextureSize || request.output.height > kMaxTextureSize) {
    co_return core::ErrorCode::invalid_argument;
  }
  if (request.output.format != hal::PixelFormat::bgra8 &&
      request.output.format != hal::PixelFormat::rgba8 &&
      request.output.format != hal::PixelFormat::rgba16f) {
    co_return core::ErrorCode::unsupported_format;
  }

  const auto* in_tex = request.input.as<hal::GpuTexture>();
  if (in_tex == nullptr || in_tex->width == 0 || in_tex->height == 0) {
    co_return core::ErrorCode::invalid_argument;
  }

  const auto started = std::chrono::steady_clock::now();
  const hal::TextureDescriptor out_desc = request.output;
  core::BufferHandle out_handle = context_.texture_pool(out_desc).acquire();
  if (!out_handle.valid()) {
    co_return core::ErrorCode::render_failed;
  }
  auto* out_gpu = out_handle.as<hal::GpuTexture>();
  out_gpu->color = request.output_color;
  if (out_desc.format == hal::PixelFormat::rgba16f) {
    out_gpu->color.bit_depth = hal::BitDepth::float16;
    if (out_gpu->color.transfer == hal::TransferFunction::unspecified) {
      out_gpu->color.transfer = hal::TransferFunction::linear;
    }
  }
  out_gpu->completion_fence = 0;

  core::FrameRef out_frame(std::move(out_handle));
  const bool async =
      (out_desc.kind == hal::TextureKind::native_texture) && context_.timeline_available();
  std::uint64_t seq = 0;
  auto done = std::make_shared<core::CallbackAwaiter>(&context_.executor());

  @autoreleasepool {
    id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)context_.native_command_queue();
    id<MTLTexture> dst_tex = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(out_frame, 0);
    id<MTLTexture> src_tex =
        (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(request.input, 0);
    if (queue == nil || dst_tex == nil || src_tex == nil) {
      co_return core::ErrorCode::render_failed;
    }

    const std::size_t fmt_idx = format_index(out_desc.format);
    id<MTLRenderPipelineState> pso = impl_->pso_color_grade[fmt_idx];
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
    [enc setFragmentTexture:src_tex atIndex:0];

    const core::BakedColorLut3D* active_lut =
        (request.apply_lut && request.color_lut != nullptr && request.color_lut->valid())
            ? request.color_lut.get()
            : nullptr;
    id<MTLTexture> lut_tex = impl_->ensure_color_lut_texture(active_lut);
    const bool lut_bound =
        (active_lut != nullptr && lut_tex != nil && lut_tex != impl_->dummy_lut_3d);
    if (lut_tex != nil) {
      [enc setFragmentTexture:lut_tex atIndex:1];
    }

    ColorGradeUniformsCpu uniforms{};
    uniforms.wb_gain[0] = request.wb_gain[0];
    uniforms.wb_gain[1] = request.wb_gain[1];
    uniforms.wb_gain[2] = request.wb_gain[2];
    uniforms.in_black = request.in_black;
    uniforms.in_white = request.in_white;
    uniforms.gamma = request.gamma;
    uniforms.out_black = request.out_black;
    uniforms.out_white = request.out_white;
    uniforms.lut_intensity = request.lut_intensity;
    uniforms.intensity = request.intensity;
    uniforms.lut_space = static_cast<std::uint32_t>(request.lut_space);
    uniforms.src_transfer =
        (in_tex->format == hal::PixelFormat::rgba16f &&
         in_tex->color.transfer == hal::TransferFunction::linear)
            ? core::color_math::kTransferLinear
            : core::color_math::transfer_code(in_tex->color.transfer);
    uniforms.dst_transfer =
        (out_desc.format == hal::PixelFormat::rgba16f &&
         out_gpu->color.transfer == hal::TransferFunction::linear)
            ? core::color_math::kTransferLinear
            : core::color_math::transfer_code(out_gpu->color.transfer);

    std::uint32_t flags = 0U;
    if (request.apply_wb) flags |= 1U;
    if (request.apply_levels) flags |= 2U;
    if (lut_bound) {
      flags |= 4U;
      uniforms.lut_size = static_cast<float>(active_lut->edge_size);
      uniforms.domain_min[0] = active_lut->domain_min[0];
      uniforms.domain_min[1] = active_lut->domain_min[1];
      uniforms.domain_min[2] = active_lut->domain_min[2];
      uniforms.domain_max[0] = active_lut->domain_max[0];
      uniforms.domain_max[1] = active_lut->domain_max[1];
      uniforms.domain_max[2] = active_lut->domain_max[2];
    }
    uniforms.flags = flags;

    [enc setFragmentBytes:&uniforms length:sizeof(uniforms) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];

    std::vector<core::FrameRef> held;
    held.reserve(2);
    held.push_back(request.input);
    held.push_back(out_frame);
    seq = commit_offscreen_command_buffer(context_, cmd, std::move(held), async, done);
  }

  if (async) {
    out_gpu->completion_fence = seq;
    out_frame.set_sync(core::FrameSync{seq});
  } else {
    co_await *done;
    if (const core::ErrorCode err = finalize_offscreen_render_frame(out_desc, token, out_frame);
        err != core::ErrorCode::none) {
      co_return err;
    }
  }

  const auto elapsed = std::chrono::steady_clock::now() - started;
  impl_->latency_ns.store(elapsed.count(), std::memory_order_relaxed);
  co_return hal::RenderResult{std::move(out_frame), seq, elapsed};
}

}  // namespace yacut::platform::apple
