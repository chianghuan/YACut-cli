// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// Apple Metal 2D 矢量零拷贝 GPU 渲染器（hal::IVectorRenderer）：
// - 严格运行在 MetalGpuContext::executor() 单线程 SerialExecutor 上；
// - 复用 MetalGpuContext 的 MTLDevice 与 MTLCommandQueue 懒创建 GrDirectContexts::MakeMetal；
// - 通过 GrBackendTextures::MakeMtl + SkSurfaces::WrapBackendTexture 零拷贝直画池化的
//   RGBA16F（kRGBA_F16_SkColorType + SkColorSpace::MakeSRGBLinear()）及 BGRA8 / RGBA8 纹理；
// - flushAndSubmit(GrSyncCpu::kNo) 后在同一 FIFO 命令队列推进 MTLSharedEvent timeline fence（对齐 D14）；
// - trim_caches() / reset_pools() 严格切换到同一执行器执行 purgeUnlockedResources / freeGpuResources。

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "include/core/SkCanvas.h"
#include "include/core/SkColor.h"
#include "include/core/SkColorSpace.h"
#include "include/core/SkImageInfo.h"
#include "include/core/SkSurface.h"
#include "include/gpu/ganesh/GrBackendSurface.h"
#include "include/gpu/ganesh/GrDirectContext.h"
#include "include/gpu/ganesh/GrTypes.h"
#include "include/gpu/ganesh/SkSurfaceGanesh.h"
#include "include/gpu/ganesh/mtl/GrMtlBackendContext.h"
#include "include/gpu/ganesh/mtl/GrMtlBackendSurface.h"
#include "include/gpu/ganesh/mtl/GrMtlDirectContext.h"
#include "include/gpu/ganesh/mtl/GrMtlTypes.h"

#include "yacut/core/coroutine/callback_awaiter.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/executor/executor.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/platform/apple/metal_gpu_context.hpp"
#include "yacut/platform/apple/metal_texture_storage.hpp"
#include "yacut/vector/skia_interop_internal.hpp"

namespace yacut::platform::apple {
namespace {

constexpr std::uint32_t kMaxVectorTextureSize = 8192U;

bool resolve_skia_target_format(hal::PixelFormat fmt, const hal::ColorInfo& out_color,
                                SkColorType& out_ct, sk_sp<SkColorSpace>& out_cs,
                                std::size_t& out_bpp) {
  if (fmt == hal::PixelFormat::rgba16f) {
    out_ct = kRGBA_F16_SkColorType;
    out_cs = SkColorSpace::MakeSRGBLinear();
    out_bpp = 8U;
    return true;
  }
  if (fmt == hal::PixelFormat::bgra8) {
    out_ct = kBGRA_8888_SkColorType;
    out_cs = (out_color.transfer == hal::TransferFunction::linear)
                 ? SkColorSpace::MakeSRGBLinear()
                 : SkColorSpace::MakeSRGB();
    out_bpp = 4U;
    return true;
  }
  if (fmt == hal::PixelFormat::rgba8) {
    out_ct = kRGBA_8888_SkColorType;
    out_cs = (out_color.transfer == hal::TransferFunction::linear)
                 ? SkColorSpace::MakeSRGBLinear()
                 : SkColorSpace::MakeSRGB();
    out_bpp = 4U;
    return true;
  }
  return false;
}

class MetalVectorRenderer final : public hal::IVectorRenderer {
 public:
  explicit MetalVectorRenderer(MetalGpuContext& context) : context_(context) {}

  ~MetalVectorRenderer() override {
    destroy_context_on_executor();
  }

  core::Task<core::Expected<hal::RenderResult>> render(const hal::VectorRenderRequest& request,
                                                       const core::VideoToken& token) override {
    co_await core::schedule_on(context_.executor());

    if (!context_.valid()) {
      co_return core::ErrorCode::not_ready;
    }
    if (token.cancelled()) {
      co_return core::ErrorCode::cancelled;
    }
    if (!request.scene) {
      co_return core::ErrorCode::invalid_argument;
    }

    const hal::TextureDescriptor out_desc = request.output;
    if (out_desc.width == 0 || out_desc.height == 0 || out_desc.width > kMaxVectorTextureSize ||
        out_desc.height > kMaxVectorTextureSize) {
      co_return core::ErrorCode::invalid_argument;
    }
    if (out_desc.kind != hal::TextureKind::native_texture &&
        out_desc.kind != hal::TextureKind::cpu_buffer) {
      co_return core::ErrorCode::unsupported_format;
    }
    if (request.output_color.hdr()) {
      co_return core::ErrorCode::unsupported_format;
    }

    SkColorType sk_ct = kUnknown_SkColorType;
    sk_sp<SkColorSpace> sk_cs;
    std::size_t bpp = 4U;
    if (!resolve_skia_target_format(out_desc.format, request.output_color, sk_ct, sk_cs, bpp)) {
      co_return core::ErrorCode::unsupported_format;
    }

    const auto started = std::chrono::steady_clock::now();
    if (!ensure_gr_context_on_executor()) {
      co_return core::ErrorCode::render_failed;
    }

    core::BufferHandle out_handle = context_.texture_pool(out_desc).acquire();
    if (!out_handle.valid()) {
      co_return core::ErrorCode::render_failed;
    }
    auto* out_gpu = out_handle.as<hal::GpuTexture>();
    out_gpu->color = request.output_color;
    out_gpu->color.alpha = hal::AlphaMode::premultiplied;
    if (out_desc.format == hal::PixelFormat::rgba16f) {
      out_gpu->color.bit_depth = hal::BitDepth::float16;
      if (out_gpu->color.transfer == hal::TransferFunction::unspecified) {
        out_gpu->color.transfer = hal::TransferFunction::linear;
      }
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

      GrMtlTextureInfo mtl_info{};
      mtl_info.fTexture.retain((__bridge GrMTLHandle)dst_tex);
      GrBackendTexture backend_tex = GrBackendTextures::MakeMtl(
          static_cast<int>(out_desc.width), static_cast<int>(out_desc.height),
          skgpu::Mipmapped::kNo, mtl_info);

      sk_sp<SkSurface> surface = SkSurfaces::WrapBackendTexture(
          gr_context_.get(), backend_tex, kTopLeft_GrSurfaceOrigin,
          /*sampleCnt=*/1, sk_ct, std::move(sk_cs), nullptr);
      if (!surface) {
        co_return core::ErrorCode::render_failed;
      }

      SkCanvas* canvas = surface->getCanvas();
      if (request.clear_transparent) {
        canvas->clear(SkColors::kTransparent);
      } else {
        canvas->clear(SkColors::kBlack);
      }

      if (!vector::internal::replay_opaque_vector_scene(
              request.scene, canvas, request.source_width, request.source_height,
              out_desc.width, out_desc.height)) {
        surface.reset();
        co_return core::ErrorCode::render_failed;
      }

      // 在 Skia 提交独立命令缓冲与推进 MTLSharedEvent 前刷新活跃批处理，保证 FIFO 顺序与时间线严格单调。
      context_.flush_active_batch();
      gr_context_->flushAndSubmit(surface.get(), GrSyncCpu::kNo);
      surface.reset();

      // 在同一 FIFO MTLCommandQueue 提交轻量同步命令缓冲，推进 MTLSharedEvent timeline fence
      // 并保活目标纹理直至 GPU 完成绘制（严格对齐 D14 异步完成信号契约）。
      id<MTLCommandBuffer> fence_cmd = [queue commandBuffer];
      if (fence_cmd == nil) {
        co_return core::ErrorCode::render_failed;
      }

      auto held = std::make_shared<core::FrameRef>(out_frame);
      auto completion_guard =
          std::make_shared<std::shared_ptr<void>>(context_.track_command_completion());
      [fence_cmd addCompletedHandler:^(id<MTLCommandBuffer>) {
        held->reset();
        completion_guard->reset();
      }];

      if (async) {
        seq = context_.next_timeline_value();
        [fence_cmd encodeSignalEvent:(__bridge id<MTLSharedEvent>)context_.native_shared_event()
                               value:seq];
      } else {
        [fence_cmd addCompletedHandler:^(id<MTLCommandBuffer>) {
          done->complete();
        }];
      }
      [fence_cmd commit];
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
      if (out_desc.format == hal::PixelFormat::rgba16f) {
        auto* storage =
            hal::texture_storage_cast<MetalTextureStorage>(out_frame.mutable_payload());
        if (storage == nullptr || storage->planes[0] == nil) {
          co_return core::ErrorCode::render_failed;
        }
        const std::size_t row_bytes = static_cast<std::size_t>(out_desc.width) * bpp;
        storage->cpu_pixels.resize(row_bytes * out_desc.height);
        storage->native_texture = storage->cpu_pixels.data();
        @autoreleasepool {
          [storage->planes[0] getBytes:storage->cpu_pixels.data()
                           bytesPerRow:row_bytes
                            fromRegion:MTLRegionMake2D(0, 0, out_desc.width, out_desc.height)
                           mipmapLevel:0];
        }
      } else if (!MetalGpuContext::readback_to_cpu(out_frame)) {
        co_return core::ErrorCode::render_failed;
      }
    }

    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - started);
    co_return hal::RenderResult{std::move(out_frame), seq, elapsed};
  }

  void trim_caches() noexcept {
    run_on_executor_sync([this]() noexcept {
      @autoreleasepool {
        if (gr_context_ != nullptr) {
          gr_context_->purgeUnlockedResources(GrPurgeResourceOptions::kAllResources);
        }
      }
    });
  }

  void reset_pools() noexcept {
    run_on_executor_sync([this]() noexcept {
      @autoreleasepool {
        if (gr_context_ != nullptr) {
          gr_context_->flushAndSubmit(GrSyncCpu::kYes);
          gr_context_->freeGpuResources();
        }
      }
    });
  }

 private:
  template <class Fn>
  void run_on_executor_sync(Fn&& fn) noexcept {
    if (!context_.valid()) {
      return;
    }
    if (context_.executor().is_current()) {
      fn();
      return;
    }
    auto task = [](core::SerialExecutor& ex, Fn f) -> core::Task<void> {
      co_await core::schedule_on(ex);
      f();
    }(context_.executor(), std::forward<Fn>(fn));
    core::sync_wait(std::move(task));
  }

  bool ensure_gr_context_on_executor() noexcept {
    if (gr_context_ != nullptr) {
      return true;
    }
    @autoreleasepool {
      id<MTLDevice> dev = (__bridge id<MTLDevice>)context_.native_device();
      id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)context_.native_command_queue();
      if (dev == nil || queue == nil) {
        return false;
      }
      GrMtlBackendContext backend_ctx{};
      backend_ctx.fDevice.retain((__bridge GrMTLHandle)dev);
      backend_ctx.fQueue.retain((__bridge GrMTLHandle)queue);
      GrContextOptions opts{};
      gr_context_ = GrDirectContexts::MakeMetal(backend_ctx, opts);
      return gr_context_ != nullptr;
    }
  }

  void destroy_context_on_executor() noexcept {
    run_on_executor_sync([this]() noexcept {
      @autoreleasepool {
        if (gr_context_ != nullptr) {
          gr_context_->flushAndSubmit(GrSyncCpu::kYes);
          gr_context_->freeGpuResources();
          gr_context_.reset();
        }
      }
    });
  }

  MetalGpuContext& context_;
  sk_sp<GrDirectContext> gr_context_;
};

}  // namespace

std::unique_ptr<hal::IVectorRenderer> create_metal_vector_renderer(MetalGpuContext& context) {
  if (!context.valid()) {
    return nullptr;
  }
  return std::make_unique<MetalVectorRenderer>(context);
}

void trim_metal_vector_renderer(hal::IVectorRenderer* renderer) noexcept {
  if (auto* mtl_vec = static_cast<MetalVectorRenderer*>(renderer); mtl_vec != nullptr) {
    mtl_vec->trim_caches();
  }
}

void reset_metal_vector_renderer(hal::IVectorRenderer* renderer) noexcept {
  if (auto* mtl_vec = static_cast<MetalVectorRenderer*>(renderer); mtl_vec != nullptr) {
    mtl_vec->reset_pools();
  }
}

}  // namespace yacut::platform::apple
