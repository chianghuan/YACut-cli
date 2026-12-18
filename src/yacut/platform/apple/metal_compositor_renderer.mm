// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// Metal Compositor Renderer：多轨图层合成 Pass。
//
// 按 request.layers 的顺序在同一个 RenderCommandEncoder 内逐层绘制
// （4×4 transform / opacity / source_over·add·multiply），一次提交完成整帧合成；
// native_texture 输出异步返回，cpu_buffer 输出（导出 / 抓帧 / 单测）在返回前
// 强制回读到主机可见像素。MSL 库、采样器、PSO 与命令队列都来自
// metal_renderer.mm 建立的同一份 Impl。

#include "yacut/platform/apple/metal_renderer_internal.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "yacut/core/coroutine/callback_awaiter.hpp"
#include "yacut/core/executor/executor.hpp"

namespace yacut::platform::apple {

core::Task<core::Expected<hal::RenderResult>> MetalRenderer::render(
    const hal::RenderRequest& request, const core::VideoToken& token) {
  co_await core::schedule_on(context_.executor());

  if (!valid()) {
    co_return core::ErrorCode::not_ready;
  }
  if (token.cancelled()) {
    co_return core::ErrorCode::cancelled;
  }
  if (request.layers.size() > kMaxLayerCount) {
    co_return core::ErrorCode::invalid_argument;
  }
  // 输出形态完全由请求决定，本次校验取代此前的会话级 configure。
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
  // 回读输出（导出 / 抓帧）必须在返回前拿到主机可见像素，其余路径异步返回。
  const bool async =
      context_.timeline_available() && out_desc.kind != hal::TextureKind::cpu_buffer;
  std::uint64_t seq = 0;
  auto done = std::make_shared<core::CallbackAwaiter>(&context_.executor());
  bool committed = false;

  @autoreleasepool {
    id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)context_.native_command_queue();
    id<MTLTexture> dst_tex = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(out_frame, 0);
    if (queue == nil || dst_tex == nil) {
      co_return core::ErrorCode::render_failed;
    }

    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    if (cmd == nil) {
      co_return core::ErrorCode::render_failed;
    }

    MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = dst_tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].clearColor =
        request.clear_transparent ? MTLClearColorMake(0.0, 0.0, 0.0, 0.0)
                                  : MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rpd];
    if (enc == nil) {
      co_return core::ErrorCode::render_failed;
    }

    const std::size_t fmt_idx = format_index(out_desc.format);
    [enc setFragmentSamplerState:impl_->linear_sampler atIndex:0];

    for (const hal::RenderLayer& layer : request.layers) {
      if (!layer.texture.valid() || layer.opacity <= 0.0F) {
        continue;
      }
      const auto* src_meta = layer.texture.as<hal::GpuTexture>();
      if (src_meta == nullptr || src_meta->width == 0 || src_meta->height == 0) {
        continue;
      }
      id<MTLTexture> src_tex =
          (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(layer.texture, 0);
      if (src_tex == nil) {
        [enc endEncoding];
        co_return core::ErrorCode::unsupported_format;
      }

      const std::size_t blend_idx =
          layer.blend == hal::BlendMode::add
              ? 1U
              : (layer.blend == hal::BlendMode::multiply ? 2U : 0U);
      [enc setRenderPipelineState:impl_->pso_compose[fmt_idx][blend_idx]];

      ComposeUniformsCpu u{};
      for (int i = 0; i < 4; ++i) {
        u.col0[i] = layer.transform[static_cast<std::size_t>(0 + i)];
        u.col1[i] = layer.transform[static_cast<std::size_t>(4 + i)];
        u.col2[i] = layer.transform[static_cast<std::size_t>(8 + i)];
        u.col3[i] = layer.transform[static_cast<std::size_t>(12 + i)];
      }
      u.src_size[0] = static_cast<float>(src_meta->width);
      u.src_size[1] = static_cast<float>(src_meta->height);
      u.dst_size[0] = static_cast<float>(out_desc.width);
      u.dst_size[1] = static_cast<float>(out_desc.height);
      u.opacity = std::clamp(layer.opacity, 0.0F, 1.0F);
      u.multiply_mode = layer.blend == hal::BlendMode::multiply ? 1U : 0U;
      u.src_is_straight = (src_meta->color.alpha == hal::AlphaMode::straight) ? 1U : 0U;
      u.pad1 = 0U;
      u.crop_rect[0] = std::clamp(layer.crop_rect[0], 0.0F, 1.0F);
      u.crop_rect[1] = std::clamp(layer.crop_rect[1], 0.0F, 1.0F);
      u.crop_rect[2] = std::clamp(layer.crop_rect[2], 0.0F, 1.0F);
      u.crop_rect[3] = std::clamp(layer.crop_rect[3], 0.0F, 1.0F);
      if (u.crop_rect[2] <= u.crop_rect[0] || u.crop_rect[3] <= u.crop_rect[1]) {
        continue;
      }

      [enc setVertexBytes:&u length:sizeof(u) atIndex:0];
      [enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
      [enc setFragmentTexture:src_tex atIndex:0];
      [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    }

    [enc endEncoding];

    // 图层与输出各多持一份引用直到命令缓冲完成，避免池在 GPU 读写期间复用纹理。
    auto held = std::make_shared<std::vector<core::FrameRef>>();
    for (const hal::RenderLayer& layer : request.layers) {
      held->push_back(layer.texture);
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
  impl_->latency_ns.store(elapsed.count(), std::memory_order_relaxed);
  co_return hal::RenderResult{std::move(out_frame), seq, elapsed};
}

}  // namespace yacut::platform::apple
