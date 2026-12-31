// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// Metal CLAHE Renderer：内置 builtin: "clahe" 局部对比度增强 / 去雾 GPU 渲染器。
// 零 GPU->CPU 回读，单条 MTLCommandBuffer 内顺序编排：
//   Compute 1 (mf_clahe_hist)        -> 分块 128-bin ACEScct Log 亮度直方图
//   Compute 2 (mf_clahe_cdf)         -> 全局直方图混合 + clip_limit 截断重分配 + 128xN R32F CDF 纹理
//   Fragment  (mf_clahe_apply_fragment) -> 四邻块中心双线性 CDF 查表 + 保色相亮度增益混合

#include "yacut/platform/apple/metal_renderer_internal.hpp"

#include <algorithm>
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
    const hal::ClaheRequest& request, const core::VideoToken& token) {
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
    id<MTLRenderPipelineState> pso = impl_->pso_clahe_apply[fmt_idx];
    if (pso == nil || impl_->cps_clahe_hist == nil || impl_->cps_clahe_cdf == nil) {
      co_return core::ErrorCode::render_failed;
    }

    const std::uint32_t tiles_x = std::clamp(request.tiles_x, 2U, 16U);
    const std::uint32_t tiles_y = std::clamp(request.tiles_y, 2U, 16U);
    const std::uint32_t num_tiles = tiles_x * tiles_y;

    const std::size_t hist_bytes =
        static_cast<std::size_t>(num_tiles) * 128U * sizeof(std::uint32_t);
    id<MTLBuffer> hist_buf = [impl_->device newBufferWithLength:hist_bytes
                                                        options:MTLResourceStorageModePrivate];
    MTLTextureDescriptor* cdf_desc = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float
                                     width:128
                                    height:num_tiles
                                 mipmapped:NO];
    cdf_desc.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
    cdf_desc.storageMode = MTLStorageModePrivate;
    id<MTLTexture> cdf_tex = [impl_->device newTextureWithDescriptor:cdf_desc];
    if (hist_buf == nil || cdf_tex == nil) {
      co_return core::ErrorCode::render_failed;
    }

    ClaheUniformsCpu uniforms{};
    uniforms.width = in_tex->width;
    uniforms.height = in_tex->height;
    uniforms.tiles_x = tiles_x;
    uniforms.tiles_y = tiles_y;
    uniforms.clip_limit = std::clamp(request.clip_limit, 1.0F, 10.0F);
    uniforms.strength = std::clamp(request.strength, 0.0F, 1.0F);
    uniforms.global_blend = std::clamp(request.global_blend, 0.0F, 1.0F);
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

    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    if (cmd == nil) {
      co_return core::ErrorCode::render_failed;
    }

    // Pass 1 + Pass 2: Compute histogram & CDF in one compute encoder (Metal tracks hazards).
    id<MTLComputeCommandEncoder> cenc = [cmd computeCommandEncoder];
    if (cenc == nil) {
      co_return core::ErrorCode::render_failed;
    }
    [cenc setComputePipelineState:impl_->cps_clahe_hist];
    [cenc setTexture:src_tex atIndex:0];
    [cenc setBuffer:hist_buf offset:0 atIndex:0];
    [cenc setBytes:&uniforms length:sizeof(uniforms) atIndex:1];
    [cenc dispatchThreadgroups:MTLSizeMake(tiles_x, tiles_y, 1)
         threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];

    [cenc setComputePipelineState:impl_->cps_clahe_cdf];
    [cenc setBuffer:hist_buf offset:0 atIndex:0];
    [cenc setTexture:cdf_tex atIndex:0];
    [cenc setBytes:&uniforms length:sizeof(uniforms) atIndex:1];
    [cenc dispatchThreadgroups:MTLSizeMake(num_tiles, 1, 1)
         threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
    [cenc endEncoding];

    // Pass 3: Fragment bilinear CDF apply.
    MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = dst_tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTLRenderCommandEncoder> renc = [cmd renderCommandEncoderWithDescriptor:rpd];
    if (renc == nil) {
      co_return core::ErrorCode::render_failed;
    }
    [renc setRenderPipelineState:pso];
    [renc setFragmentSamplerState:impl_->linear_sampler atIndex:0];
    [renc setFragmentTexture:src_tex atIndex:0];
    [renc setFragmentTexture:cdf_tex atIndex:1];
    [renc setFragmentBytes:&uniforms length:sizeof(uniforms) atIndex:0];
    [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [renc endEncoding];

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
