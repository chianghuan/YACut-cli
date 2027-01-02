// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// 跨平台 Vulkan 2D 矢量零拷贝 GPU 渲染器（hal::IVectorRenderer）：
// - 严格运行在 VulkanGpuContext::executor() 单线程 SerialExecutor 上；
// - 复用 VulkanGpuContext 内部 VkInstance / VkPhysicalDevice / VkDevice / VkQueue 及动态函数加载器
//   构造 skgpu::VulkanBackendContext + GrDirectContexts::MakeVulkan（保持 VK_NO_PROTOTYPES 零静态 libvulkan）；
// - 在 SkSurfaces::WrapBackendTexture 前后通过 skgpu::MutableTextureStates::MakeVulkan 显式同步
//   VkImageLayout，确保出站纹理严格处于下游 CompositorOp / EffectOp 预期的 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL；
// - 提交轻量命令缓冲推进 VulkanGpuContext timeline semaphore（或回读 cpu_buffer），并在
//   trim_caches() / reset_pools() 严格同线程清理 Skia GPU 资源。

#include "yacut/platform/vulkan/vulkan_internal.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>

#include "yacut/core/coroutine/callback_awaiter.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/executor/executor.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/vector/skia_interop_internal.hpp"

#if defined(SK_VULKAN)
#include "include/core/SkCanvas.h"
#include "include/core/SkColor.h"
#include "include/core/SkColorSpace.h"
#include "include/core/SkImageInfo.h"
#include "include/core/SkSurface.h"
#include "include/gpu/MutableTextureState.h"
#include "include/gpu/ganesh/GrBackendSurface.h"
#include "include/gpu/ganesh/GrDirectContext.h"
#include "include/gpu/ganesh/GrTypes.h"
#include "include/gpu/ganesh/SkSurfaceGanesh.h"
#include "include/gpu/ganesh/vk/GrVkBackendSurface.h"
#include "include/gpu/ganesh/vk/GrVkDirectContext.h"
#include "include/gpu/ganesh/vk/GrVkTypes.h"
#include "include/gpu/vk/VulkanBackendContext.h"
#include "include/gpu/vk/VulkanExtensions.h"
#include "include/gpu/vk/VulkanMutableTextureState.h"
#endif

namespace yacut::platform::vulkan {

#if defined(SK_VULKAN)
namespace {

constexpr std::uint32_t kMaxVulkanVectorTextureSize = 8192U;

bool resolve_vk_skia_format(hal::PixelFormat fmt, const hal::ColorInfo& out_color,
                            SkColorType& out_ct, sk_sp<SkColorSpace>& out_cs) {
  if (fmt == hal::PixelFormat::rgba16f) {
    out_ct = kRGBA_F16_SkColorType;
    out_cs = SkColorSpace::MakeSRGBLinear();
    return true;
  }
  if (fmt == hal::PixelFormat::bgra8) {
    out_ct = kBGRA_8888_SkColorType;
    out_cs = (out_color.transfer == hal::TransferFunction::linear)
                 ? SkColorSpace::MakeSRGBLinear()
                 : SkColorSpace::MakeSRGB();
    return true;
  }
  if (fmt == hal::PixelFormat::rgba8) {
    out_ct = kRGBA_8888_SkColorType;
    out_cs = (out_color.transfer == hal::TransferFunction::linear)
                 ? SkColorSpace::MakeSRGBLinear()
                 : SkColorSpace::MakeSRGB();
    return true;
  }
  return false;
}

struct VectorSyncSlot {
  VkDevice device = VK_NULL_HANDLE;
  VkCommandPool cmd_pool = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;

  ~VectorSyncSlot() {
    if (device != VK_NULL_HANDLE) {
      if (fence != VK_NULL_HANDLE) vkDestroyFence(device, fence, nullptr);
      if (cmd_pool != VK_NULL_HANDLE) vkDestroyCommandPool(device, cmd_pool, nullptr);
    }
  }
};

class VulkanVectorRenderer final : public hal::IVectorRenderer {
 public:
  explicit VulkanVectorRenderer(VulkanGpuContext& context) : context_(context) {}

  ~VulkanVectorRenderer() override {
    destroy_on_executor();
  }

  core::Task<core::Expected<hal::RenderResult>> render(const hal::VectorRenderRequest& request,
                                                       const core::VideoToken& token) override {
    co_await core::schedule_on(context_.executor());

    VulkanGpuContext::Impl* ctx_impl = context_.impl();
    if (!context_.valid() || ctx_impl == nullptr || ctx_impl->device == VK_NULL_HANDLE) {
      co_return core::ErrorCode::not_ready;
    }
    if (token.cancelled()) {
      co_return core::ErrorCode::cancelled;
    }
    if (!request.scene) {
      co_return core::ErrorCode::invalid_argument;
    }

    const hal::TextureDescriptor out_desc = request.output;
    if (out_desc.width == 0 || out_desc.height == 0 ||
        out_desc.width > kMaxVulkanVectorTextureSize ||
        out_desc.height > kMaxVulkanVectorTextureSize) {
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
    if (!resolve_vk_skia_format(out_desc.format, request.output_color, sk_ct, sk_cs)) {
      co_return core::ErrorCode::unsupported_format;
    }

    const auto started = std::chrono::steady_clock::now();
    if (!ensure_gr_context_on_executor(*ctx_impl)) {
      co_return core::ErrorCode::render_failed;
    }

    core::BufferHandle out_handle = context_.texture_pool(out_desc).acquire();
    if (!out_handle.valid()) {
      co_return core::ErrorCode::render_failed;
    }
    auto* out_storage = hal::texture_storage_cast<VulkanTextureStorage>(out_handle.data());
    if (out_storage == nullptr || out_storage->plane_count == 0 ||
        out_storage->planes[0].image == VK_NULL_HANDLE) {
      co_return core::ErrorCode::render_failed;
    }

    out_storage->color = request.output_color;
    out_storage->color.alpha = hal::AlphaMode::premultiplied;
    if (out_desc.format == hal::PixelFormat::rgba16f) {
      out_storage->color.bit_depth = hal::BitDepth::float16;
      if (out_storage->color.transfer == hal::TransferFunction::unspecified) {
        out_storage->color.transfer = hal::TransferFunction::linear;
      }
    }
    out_storage->completion_fence = 0;

    VulkanPlane& plane = out_storage->planes[0];
    GrVkImageInfo vk_img_info{};
    vk_img_info.fImage = plane.image;
    vk_img_info.fImageTiling = VK_IMAGE_TILING_OPTIMAL;
    vk_img_info.fImageLayout = plane.layout;
    vk_img_info.fFormat = plane.format;
    vk_img_info.fImageUsageFlags =
        static_cast<VkImageUsageFlags>(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) |
        static_cast<VkImageUsageFlags>(VK_IMAGE_USAGE_SAMPLED_BIT) |
        static_cast<VkImageUsageFlags>(VK_IMAGE_USAGE_TRANSFER_SRC_BIT) |
        static_cast<VkImageUsageFlags>(VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    vk_img_info.fSampleCount = 1;
    vk_img_info.fLevelCount = 1;
    vk_img_info.fCurrentQueueFamily = ctx_impl->graphics_queue_family;
    vk_img_info.fSharingMode = VK_SHARING_MODE_EXCLUSIVE;

    GrBackendTexture backend_tex = GrBackendTextures::MakeVk(
        static_cast<int>(out_desc.width), static_cast<int>(out_desc.height), vk_img_info);
    if (!backend_tex.isValid()) {
      co_return core::ErrorCode::render_failed;
    }

    // 显式告知 Skia 入站纹理状态并迁移至 COLOR_ATTACHMENT_OPTIMAL 准备绘制。
    const skgpu::MutableTextureState color_att_state = skgpu::MutableTextureStates::MakeVulkan(
        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, ctx_impl->graphics_queue_family);
    gr_context_->setBackendTextureState(backend_tex, color_att_state);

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

    // 在 flush 末尾通过 MutableTextureState 强制将出站纹理切换为下游采样所需的 SHADER_READ_ONLY_OPTIMAL。
    const skgpu::MutableTextureState shader_read_state = skgpu::MutableTextureStates::MakeVulkan(
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, ctx_impl->graphics_queue_family);
    gr_context_->flush(surface.get(), GrFlushInfo{}, &shader_read_state);
    surface.reset();
    plane.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VectorSyncSlot* slot = acquire_sync_slot(ctx_impl->device, ctx_impl->graphics_queue_family);
    if (slot == nullptr) {
      co_return core::ErrorCode::render_failed;
    }

    vkResetCommandBuffer(slot->cmd, 0);
    VkCommandBufferBeginInfo begin_info{};
    begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(slot->cmd, &begin_info) != VK_SUCCESS) {
      release_sync_slot(slot);
      co_return core::ErrorCode::render_failed;
    }

    if (out_desc.kind == hal::TextureKind::cpu_buffer) {
      if (out_storage->readback_buffer == VK_NULL_HANDLE) {
        vkEndCommandBuffer(slot->cmd);
        release_sync_slot(slot);
        co_return core::ErrorCode::render_failed;
      }
      vk_cmd_transition_image(
          slot->cmd, plane.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
          static_cast<VkPipelineStageFlags>(VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT) |
              static_cast<VkPipelineStageFlags>(VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT),
          VK_PIPELINE_STAGE_TRANSFER_BIT,
          static_cast<VkAccessFlags>(VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT) |
              static_cast<VkAccessFlags>(VK_ACCESS_SHADER_READ_BIT),
          VK_ACCESS_TRANSFER_READ_BIT);
      VkBufferImageCopy region{};
      region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      region.imageSubresource.layerCount = 1;
      region.imageExtent = {out_desc.width, out_desc.height, 1};
      vkCmdCopyImageToBuffer(slot->cmd, plane.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             out_storage->readback_buffer, 1, &region);

      VkMemoryBarrier mem_barrier{};
      mem_barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
      mem_barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      mem_barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
      vkCmdPipelineBarrier(slot->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                           0, 1, &mem_barrier, 0, nullptr, 0, nullptr);
      plane.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    }

    if (vkEndCommandBuffer(slot->cmd) != VK_SUCCESS) {
      release_sync_slot(slot);
      co_return core::ErrorCode::render_failed;
    }

    core::FrameRef out_frame(std::move(out_handle));
    const bool async =
        ctx_impl->timeline_available() && out_desc.kind != hal::TextureKind::cpu_buffer;
    std::shared_ptr<core::CallbackAwaiter> done;
    if (!async) {
      done = std::make_shared<core::CallbackAwaiter>(&context_.executor());
    }

    ctx_impl->flush_active_batch();
    std::uint64_t seq = 0;
    {
      std::lock_guard<std::mutex> qlock(ctx_impl->queue_mutex);
      const std::uint64_t prev_seq = ctx_impl->last_timeline_seq_locked();
      if (prev_seq > 0) {
        ctx_impl->wait_timeline(prev_seq);
      }
      if (!gr_context_->submit(GrSyncCpu::kNo)) {
        release_sync_slot(slot);
        co_return core::ErrorCode::render_failed;
      }
      seq = ctx_impl->next_timeline_seq_locked();
      vkResetFences(ctx_impl->device, 1, &slot->fence);
      if (!ctx_impl->submit_locked(slot->cmd, slot->fence, /*wait_seq=*/0, seq)) {
        release_sync_slot(slot);
        co_return core::ErrorCode::render_failed;
      }
    }

    auto held_frame = std::make_shared<core::FrameRef>(out_frame);
    ctx_impl->enqueue_fence(slot->fence, done, [this, slot, held_frame]() mutable {
      held_frame.reset();
      this->release_sync_slot(slot);
    });

    if (async) {
      out_frame.set_sync(core::FrameSync{seq});
      out_storage->completion_fence = seq;
    } else {
      co_await *done;
    }

    if (token.cancelled()) {
      co_return core::ErrorCode::cancelled;
    }

    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - started);
    co_return hal::RenderResult{std::move(out_frame), async ? seq : 0, elapsed};
  }

  void trim_caches() noexcept {
    run_on_executor_sync([this]() noexcept {
      if (gr_context_ != nullptr) {
        gr_context_->purgeUnlockedResources(GrPurgeResourceOptions::kAllResources);
      }
    });
  }

  void reset_pools() noexcept {
    run_on_executor_sync([this]() noexcept {
      VulkanGpuContext::Impl* ctx_impl = context_.impl();
      if (gr_context_ != nullptr && ctx_impl != nullptr) {
        ctx_impl->flush_active_batch();
        {
          std::lock_guard<std::mutex> qlock(ctx_impl->queue_mutex);
          gr_context_->flushAndSubmit(GrSyncCpu::kYes);
        }
        gr_context_->freeGpuResources();
      }
    });
  }

 private:
  template <class Fn>
  void run_on_executor_sync(Fn&& fn) noexcept {
    try {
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
    } catch (...) {
      return;
    }
  }

  bool ensure_gr_context_on_executor(VulkanGpuContext::Impl& ctx_impl) noexcept {
    try {
      if (gr_context_ != nullptr) {
        return true;
      }
      skgpu::VulkanGetProc get_proc = [](const char* name, VkInstance inst,
                                         VkDevice dev) -> PFN_vkVoidFunction {
        if (dev != VK_NULL_HANDLE && vkGetDeviceProcAddr != nullptr) {
          if (PFN_vkVoidFunction fn = vkGetDeviceProcAddr(dev, name); fn != nullptr) {
            return fn;
          }
        }
        if (vkGetInstanceProcAddr != nullptr) {
          return vkGetInstanceProcAddr(inst, name);
        }
        return reinterpret_cast<PFN_vkVoidFunction>(get_instance_proc_addr(inst, name));
      };

      vk_extensions_.init(get_proc, ctx_impl.instance, ctx_impl.physical_device, 0, nullptr, 0,
                          nullptr);

      skgpu::VulkanBackendContext backend_ctx{};
      backend_ctx.fInstance = ctx_impl.instance;
      backend_ctx.fPhysicalDevice = ctx_impl.physical_device;
      backend_ctx.fDevice = ctx_impl.device;
      backend_ctx.fQueue = ctx_impl.graphics_queue;
      backend_ctx.fGraphicsQueueIndex = ctx_impl.graphics_queue_family;
      backend_ctx.fMaxAPIVersion = ctx_impl.instance_api_version;
      backend_ctx.fVkExtensions = &vk_extensions_;
      backend_ctx.fGetProc = std::move(get_proc);

      GrContextOptions opts{};
      std::lock_guard<std::mutex> qlock(ctx_impl.queue_mutex);
      gr_context_ = GrDirectContexts::MakeVulkan(backend_ctx, opts);
      return gr_context_ != nullptr;
    } catch (...) {
      return false;
    }
  }

  VectorSyncSlot* acquire_sync_slot(VkDevice dev, std::uint32_t queue_family) {
    {
      std::lock_guard<std::mutex> lock(slot_mutex_);
      if (!free_slots_.empty()) {
        VectorSyncSlot* s = free_slots_.back();
        free_slots_.pop_back();
        return s;
      }
    }
    auto slot = std::make_unique<VectorSyncSlot>();
    slot->device = dev;
    if (!vk_ensure_cmd_slot(dev, queue_family, slot->cmd_pool, slot->cmd, slot->fence)) {
      return nullptr;
    }
    VectorSyncSlot* raw = slot.get();
    std::lock_guard<std::mutex> lock(slot_mutex_);
    all_slots_.push_back(std::move(slot));
    return raw;
  }

  void release_sync_slot(VectorSyncSlot* slot) noexcept {
    try {
      if (slot == nullptr) {
        return;
      }
      std::lock_guard<std::mutex> lock(slot_mutex_);
      free_slots_.push_back(slot);
    } catch (...) {
      return;
    }
  }

  void destroy_on_executor() noexcept {
    run_on_executor_sync([this]() noexcept {
      try {
        VulkanGpuContext::Impl* ctx_impl = context_.impl();
        if (ctx_impl != nullptr && ctx_impl->device != VK_NULL_HANDLE) {
          ctx_impl->flush_active_batch();
          ctx_impl->drain_fences();
          if (gr_context_ != nullptr) {
            std::lock_guard<std::mutex> qlock(ctx_impl->queue_mutex);
            gr_context_->flushAndSubmit(GrSyncCpu::kYes);
            vkDeviceWaitIdle(ctx_impl->device);
          }
        }
        if (gr_context_ != nullptr) {
          gr_context_->freeGpuResources();
          gr_context_.reset();
        }
        std::lock_guard<std::mutex> lock(slot_mutex_);
        free_slots_.clear();
        all_slots_.clear();
      } catch (...) {
        return;
      }
    });
  }

  VulkanGpuContext& context_;
  skgpu::VulkanExtensions vk_extensions_;
  sk_sp<GrDirectContext> gr_context_;
  std::mutex slot_mutex_;
  std::vector<std::unique_ptr<VectorSyncSlot>> all_slots_;
  std::vector<VectorSyncSlot*> free_slots_;
};

}  // namespace

std::unique_ptr<hal::IVectorRenderer> create_vulkan_vector_renderer(VulkanGpuContext& context) {
  if (!context.valid()) {
    return nullptr;
  }
  return std::make_unique<VulkanVectorRenderer>(context);
}

void trim_vulkan_vector_renderer(hal::IVectorRenderer* renderer) noexcept {
  if (auto* vk_vec = static_cast<VulkanVectorRenderer*>(renderer); vk_vec != nullptr) {
    vk_vec->trim_caches();
  }
}

void reset_vulkan_vector_renderer(hal::IVectorRenderer* renderer) noexcept {
  if (auto* vk_vec = static_cast<VulkanVectorRenderer*>(renderer); vk_vec != nullptr) {
    vk_vec->reset_pools();
  }
}

#else  // !defined(SK_VULKAN)

std::unique_ptr<hal::IVectorRenderer> create_vulkan_vector_renderer(VulkanGpuContext&) {
  return nullptr;
}

void trim_vulkan_vector_renderer(hal::IVectorRenderer*) noexcept {}

void reset_vulkan_vector_renderer(hal::IVectorRenderer*) noexcept {}

#endif  // defined(SK_VULKAN)

}  // namespace yacut::platform::vulkan
