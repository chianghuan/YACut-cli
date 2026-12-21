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
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "yacut/core/coroutine/callback_awaiter.hpp"
#include "yacut/core/executor/executor.hpp"
#include "yacut/platform/common/compositor_blend.hpp"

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
  core::FrameRef result_frame = out_frame;
  hal::GpuTexture* result_gpu = out_gpu;
  // 回读输出（导出 / 抓帧）必须在返回前拿到主机可见像素，其余路径异步返回。
  const bool async =
      context_.timeline_available() && out_desc.kind != hal::TextureKind::cpu_buffer;
  std::uint64_t seq = 0;
  auto done = std::make_shared<core::CallbackAwaiter>(&context_.executor());
  bool committed = false;

  const bool is_linear_working =
      common::is_linear_working_color(out_desc, request.output_color);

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

    const std::size_t fmt_idx = format_index(out_desc.format);
    const MTLClearColor clear_color =
        request.clear_transparent ? MTLClearColorMake(0.0, 0.0, 0.0, 0.0)
                                  : MTLClearColorMake(0.0, 0.0, 0.0, 1.0);

    core::FrameRef cur_frame = out_frame;
    core::FrameRef other_frame;
    id<MTLTexture> cur_tex = dst_tex;
    id<MTLTexture> other_tex = nil;

    auto begin_fixed_pass = [&](bool clear) -> id<MTLRenderCommandEncoder> {
      MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
      rpd.colorAttachments[0].texture = cur_tex;
      rpd.colorAttachments[0].loadAction = clear ? MTLLoadActionClear : MTLLoadActionLoad;
      rpd.colorAttachments[0].clearColor = clear_color;
      rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
      id<MTLRenderCommandEncoder> encoder = [cmd renderCommandEncoderWithDescriptor:rpd];
      if (encoder != nil) {
        [encoder setFragmentSamplerState:impl_->linear_sampler atIndex:0];
      }
      return encoder;
    };

    id<MTLRenderCommandEncoder> enc = begin_fixed_pass(true);
    if (enc == nil) {
      co_return core::ErrorCode::render_failed;
    }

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
        if (enc != nil) {
          [enc endEncoding];
        }
        co_return core::ErrorCode::unsupported_format;
      }

      std::array<float, 4> crop{};
      if (!common::try_clamp_crop_rect(layer.crop_rect, crop)) {
        continue;
      }

      if (!common::is_programmable_blend(layer.blend)) {
        if (enc == nil) {
          enc = begin_fixed_pass(false);
          if (enc == nil) {
            co_return core::ErrorCode::render_failed;
          }
        }

        const std::size_t blend_idx = common::fixed_blend_index(layer.blend);
        [enc setRenderPipelineState:impl_->pso_compose[fmt_idx][blend_idx]];

        ComposeUniformsCpu u{};
        common::fill_compose_uniforms(u, layer, src_meta->width, src_meta->height,
                                      src_meta->color.alpha, out_desc.width, out_desc.height, crop);

        [enc setVertexBytes:&u length:sizeof(u) atIndex:0];
        [enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [enc setFragmentTexture:src_tex atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        continue;
      }

      // 可编程 ping-pong 混合路径（overlay / soft_light）：仅在遇到该类图层时按需懒分配第二 RT。
      ComposeBlendUniformsCpu bu{};
      if (!common::try_fill_compose_blend_uniforms(
              bu, layer, src_meta->width, src_meta->height, src_meta->color.alpha, out_desc.width,
              out_desc.height, is_linear_working, crop)) {
        continue;
      }

      if (enc != nil) {
        [enc endEncoding];
        enc = nil;
      }

      if (!other_frame.valid()) {
        hal::TextureDescriptor ping_desc = out_desc;
        ping_desc.kind = hal::TextureKind::native_texture;
        core::BufferHandle ping_handle = context_.texture_pool(ping_desc).acquire();
        if (!ping_handle.valid()) {
          co_return core::ErrorCode::render_failed;
        }
        other_frame = core::FrameRef(std::move(ping_handle));
        other_tex = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(other_frame, 0);
        if (other_tex == nil) {
          co_return core::ErrorCode::render_failed;
        }
      }

      MTLRenderPassDescriptor* blend_rpd = [MTLRenderPassDescriptor renderPassDescriptor];
      blend_rpd.colorAttachments[0].texture = other_tex;
      blend_rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
      blend_rpd.colorAttachments[0].storeAction = MTLStoreActionStore;

      id<MTLRenderCommandEncoder> blend_enc = [cmd renderCommandEncoderWithDescriptor:blend_rpd];
      if (blend_enc == nil) {
        co_return core::ErrorCode::render_failed;
      }

      [blend_enc setRenderPipelineState:impl_->pso_compose_blend[fmt_idx]];
      [blend_enc setFragmentSamplerState:impl_->linear_sampler atIndex:0];
      [blend_enc setFragmentBytes:&bu length:sizeof(bu) atIndex:0];
      [blend_enc setFragmentTexture:src_tex atIndex:0];
      [blend_enc setFragmentTexture:cur_tex atIndex:1];
      [blend_enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
      [blend_enc endEncoding];

      std::swap(cur_tex, other_tex);
      std::swap(cur_frame, other_frame);
    }

    if (enc != nil) {
      [enc endEncoding];
      enc = nil;
    }

    if (cur_tex != dst_tex) {
      if (out_desc.kind == hal::TextureKind::cpu_buffer) {
        id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
        if (blit == nil) {
          co_return core::ErrorCode::render_failed;
        }
        [blit copyFromTexture:cur_tex
                  sourceSlice:0
                  sourceLevel:0
                 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(out_desc.width, out_desc.height, 1)
                    toTexture:dst_tex
             destinationSlice:0
             destinationLevel:0
            destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
      } else {
        if (auto* cur_gpu = static_cast<hal::GpuTexture*>(cur_frame.mutable_payload());
            cur_gpu != nullptr) {
          cur_gpu->color = out_gpu->color;
          cur_gpu->completion_fence = 0;
          result_gpu = cur_gpu;
        }
        result_frame = cur_frame;
      }
    }

    // 图层与输出各多持一份引用直到命令缓冲完成，避免池在 GPU 读写期间复用纹理。
    auto held = std::make_shared<std::vector<core::FrameRef>>();
    for (const hal::RenderLayer& layer : request.layers) {
      held->push_back(layer.texture);
    }
    held->push_back(cur_frame);
    if (other_frame.valid()) {
      held->push_back(other_frame);
    }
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
    result_gpu->completion_fence = seq;
    result_frame.set_sync(core::FrameSync{seq});
  } else {
    co_await *done;
  }

  if (token.cancelled()) {
    co_return core::ErrorCode::cancelled;
  }

  if (out_desc.kind == hal::TextureKind::cpu_buffer) {
    if (!MetalGpuContext::readback_to_cpu(result_frame)) {
      co_return core::ErrorCode::render_failed;
    }
  }

  const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - started);
  impl_->latency_ns.store(elapsed.count(), std::memory_order_relaxed);
  co_return hal::RenderResult{std::move(result_frame), seq, elapsed};
}

}  // namespace yacut::platform::apple
