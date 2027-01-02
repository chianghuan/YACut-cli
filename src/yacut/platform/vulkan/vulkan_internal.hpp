// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Vulkan 平台层内部共享头：仅供 src/yacut/platform/vulkan/*.cpp 使用。

#include "yacut/platform/vulkan/vulkan_loader.hpp"

#include <array>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "yacut/core/coroutine/callback_awaiter.hpp"
#include "yacut/core/executor/serial_executor.hpp"
#include "yacut/core/executor/thread_pool_executor.hpp"
#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/core/runtime/frame_ref.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/platform/vulkan/vulkan_gpu_context.hpp"

namespace yacut::platform::vulkan {

struct VulkanPlane {
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VkFormat format = VK_FORMAT_UNDEFINED;
  VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
};

// 纯 Vulkan 句柄壳：仅管理 VkDevice 与 VkInstance 析构顺序（严禁包含线程池/监控线程），
// 由 VulkanGpuContext::Impl 与 VulkanTextureStorage 共享持有，确保池外残留 FrameRef
// 晚于上下文析构时仍可安全调用 vkDestroyImage/vkFreeMemory。
struct VkDeviceHolder {
  VkInstance instance = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;

  ~VkDeviceHolder() {
    if (device != VK_NULL_HANDLE) {
      if (vkDeviceWaitIdle != nullptr) {
        vkDeviceWaitIdle(device);
      }
      if (vkDestroyDevice != nullptr) {
        vkDestroyDevice(device, nullptr);
      }
      device = VK_NULL_HANDLE;
    }
    if (instance != VK_NULL_HANDLE) {
      if (vkDestroyInstance != nullptr) {
        vkDestroyInstance(instance, nullptr);
      }
      instance = VK_NULL_HANDLE;
    }
  }
};

// 公有继承 hal::GpuTexture，池中存 hal::to_texture_payload(storage)，确保 FrameRef::as<hal::GpuTexture>() 无 UB（D17）。
struct VulkanTextureStorage : hal::GpuTexture {
  std::shared_ptr<VkDeviceHolder> device_holder;
  VkDevice device = VK_NULL_HANDLE;
  std::size_t plane_count = 0;
  std::array<VulkanPlane, 4> planes{};

  // 仅作为单平面渲染目标时按需缓存（BGRA8 / RGBA8 各自对应兼容 RenderPass）。
  VkFramebuffer cached_framebuffer = VK_NULL_HANDLE;
  VkRenderPass cached_render_pass = VK_NULL_HANDLE;

  // 仅 cpu_buffer 输出形态使用：HOST_VISIBLE | HOST_COHERENT 持久映射回读缓冲，
  // texture.native_texture 直接指向 mapped_ptr，GPU CopyImageToBuffer 完成后零额外拷贝。
  VkBuffer readback_buffer = VK_NULL_HANDLE;
  VkDeviceMemory readback_memory = VK_NULL_HANDLE;
  void* readback_mapped = nullptr;
  VkDeviceSize readback_size = 0;

  core::FrameRef owner;

  void destroy_gpu_resources() noexcept;
  ~VulkanTextureStorage();
};

struct VulkanLut3DEntry {
  std::uint64_t hash = 0;
  std::uint32_t edge_size = 0;
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
};

struct VulkanGpuContext::Impl {
  static constexpr std::size_t kMaxTexturePools = 64U;

  struct PoolEntry {
    hal::TextureDescriptor descriptor;
    std::unique_ptr<core::FrameBufferPool> pool;
    std::uint64_t last_used_seq = 0;
  };

  struct PendingFence {
    VkFence fence = VK_NULL_HANDLE;
    std::shared_ptr<core::CallbackAwaiter> awaiter;
    std::function<void()> on_complete;
  };

  // 上传槽：staging 缓冲 + 命令缓冲 + fence 三件套。异步上传后 GPU 仍可能在读
  // staging 数据并向目标 VkImage 拷贝，因此按环复用并保活 held_target，只在上一次提交完成后再覆盖同一槽。
  struct UploadSlot {
    VkCommandPool cmd_pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapped = nullptr;
    VkDeviceSize capacity = 0;
    bool in_flight = false;
    core::FrameRef held_target;
  };

  struct ReadbackComputeState {
    bool initialized = false;
    bool failed = false;
    VkSampler linear_sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout desc_layout = VK_NULL_HANDLE;
    VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
    VkPipeline pipe_u8 = VK_NULL_HANDLE;
    VkPipeline pipe_nv12 = VK_NULL_HANDLE;
    VkPipeline pipe_p010 = VK_NULL_HANDLE;
    VulkanLut3DEntry dummy_lut;
    std::vector<VulkanLut3DEntry> lut_cache;
    VulkanPlane dummy_sub_plane;
    VulkanPlane sub_upload_plane;
    std::uint64_t sub_upload_gen = 0;
  };

  struct ExportSurfaceSlot {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    hal::PixelFormat format = hal::PixelFormat::nv12;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage staging_image = VK_NULL_HANDLE;
    VkDeviceMemory staging_memory = VK_NULL_HANDLE;
    std::shared_ptr<hal::ExternalPlatformBufferBox> box;
  };

  struct ReadbackSlot {
    VkCommandPool cmd_pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapped = nullptr;
    VkDeviceSize capacity = 0;
    bool needs_invalidate = false;
    VkBuffer device_buffer = VK_NULL_HANDLE;
    VkDeviceMemory device_memory = VK_NULL_HANDLE;
    VkDeviceSize device_capacity = 0;
    VkBuffer ubo_buffer = VK_NULL_HANDLE;
    VkDeviceMemory ubo_memory = VK_NULL_HANDLE;
    void* ubo_mapped = nullptr;
    VkDescriptorPool desc_pool = VK_NULL_HANDLE;
    VkDescriptorSet desc_set = VK_NULL_HANDLE;
  };

  explicit Impl(VulkanContextOptions opts);
  ~Impl();

  bool init_instance_and_device(const VulkanContextOptions& opts);
  bool create_timeline_semaphore() noexcept;
  std::uint32_t find_memory_type(std::uint32_t type_filter,
                                 VkMemoryPropertyFlags properties) const noexcept;
  bool ensure_upload_slot(UploadSlot& slot, VkDeviceSize required_bytes) noexcept;
  UploadSlot* acquire_upload_slot_locked(VkDeviceSize required_bytes) noexcept;
  bool ensure_readback_slot(ReadbackSlot& slot, VkDeviceSize required_bytes) noexcept;
  bool ensure_readback_compute_pipeline() noexcept;
  bool ensure_readback_slot_gpu(ReadbackSlot& slot, VkDeviceSize device_bytes) noexcept;
  VkImageView ensure_readback_lut_view(const core::BakedColorLut3D* lut) noexcept;
  void destroy_readback_compute_resources() noexcept;
  core::Status readback_native(const core::FrameRef& frame,
                               const hal::ReadbackTarget& target) noexcept;
  core::Expected<core::FrameRef> export_platform_buffer_native(
      const core::FrameRef& frame, hal::PixelFormat format, const hal::ColorInfo& output_color,
      const core::BakedColorLut3D* output_color_lut,
      const hal::SubtitleOverlayDesc* subtitle_overlay = nullptr) noexcept;
  bool create_image_plane(VkFormat format, std::uint32_t width, std::uint32_t height,
                          VkImageUsageFlags usage, VulkanPlane& out) noexcept;
  bool create_buffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags properties,
                     VkBuffer& out_buffer, VkDeviceMemory& out_memory) noexcept;

  // 以下 *_locked 接口要求调用方已持有 queue_mutex（提交顺序即 timeline 序号顺序）。
  std::uint64_t last_timeline_seq_locked() const noexcept { return timeline_value; }
  std::uint64_t next_timeline_seq_locked() noexcept;
  bool submit_locked(VkCommandBuffer cmd, VkFence fence, std::uint64_t wait_seq,
                     std::uint64_t signal_seq) noexcept;
  bool upload_planes_locked(VulkanTextureStorage& storage, const core::FrameRef& target_owner,
                            const std::uint8_t* src, hal::PixelFormat fmt, std::uint32_t width,
                            std::uint32_t height, std::uint64_t* out_seq) noexcept;

  core::Expected<hal::ImportedTexture> import_external_platform_buffer(
      const hal::ExternalTexture& external);

  bool wait_timeline(std::uint64_t seq) noexcept;
  bool timeline_available() const noexcept { return timeline_sem != VK_NULL_HANDLE; }

  // 渲染器批处理刷新钩子：所有带外队列提交、跨线程等待/回读/呈现与生命周期清理前
  // 必须调用 flush_active_batch()，保证 timeline semaphore 单调递增与数据可见性。
  void set_batch_flush_hook(std::function<void()> hook);
  void clear_batch_flush_hook() noexcept;
  void flush_active_batch() noexcept;

  core::FrameBufferPool& texture_pool(const hal::TextureDescriptor& descriptor);
  void enqueue_fence(VkFence fence, std::shared_ptr<core::CallbackAwaiter> awaiter,
                     std::function<void()> on_complete);
  void drain_fences() noexcept;
  void clear_pools() noexcept;
  void watcher_loop();

  core::ThreadPoolExecutor gpu_pool;
  core::SerialExecutor strand;

  std::shared_ptr<VkDeviceHolder> device_holder;
  VkInstance instance = VK_NULL_HANDLE;
  std::uint32_t instance_api_version = VK_API_VERSION_1_0;
  VkPhysicalDevice physical_device = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkQueue graphics_queue = VK_NULL_HANDLE;
  std::uint32_t graphics_queue_family = UINT32_MAX;
  bool has_swapchain = false;
  bool has_swapchain_colorspace = false;
  bool has_hdr_metadata = false;
  bool has_timeline = false;
  bool has_compute = false;
  VkDeviceSize min_ssbo_align = 256;
  VkDeviceSize min_ubo_align = 256;
  bool has_external_memory_win32 = false;
  bool has_external_memory_dmabuf = false;
  bool has_drm_format_modifier = false;

  // 共享 timeline semaphore：所有渲染/上传提交在此 semaphore 上单调递增取值。
  // 帧只需携带序号即可跨节点表达依赖；驱动不支持 timeline 时保持 VK_NULL_HANDLE，
  // 各提交退回同步等待（行为与引入异步前一致）。
  VkSemaphore timeline_sem = VK_NULL_HANDLE;
  std::uint64_t timeline_value = 0;

  // 保护 batch_flush_hook 的注册、调用与注销（锁序：readback_mutex -> batch_hook_mutex -> batch_mutex -> queue_mutex）。
  std::mutex batch_hook_mutex;
  std::function<void()> batch_flush_hook;

  // 保护 graphics_queue 提交、upload_slots 与 timeline 计数（render / import / swapchain 共用）。
  std::mutex queue_mutex;
  std::vector<UploadSlot> upload_slots;
  std::size_t upload_cursor = 0;

  // 独立跨线程回读通道：仅在 vkQueueSubmit 瞬间短持 queue_mutex，锁外等 Fence 避免饿死渲染。
  std::mutex readback_mutex;
  std::vector<ReadbackSlot> readback_slots;
  std::size_t readback_cursor = 0;
  ReadbackComputeState readback_compute;
  VulkanContextOptions::ExternalExportSurfaceAllocator external_export_allocator;
  std::vector<ExportSurfaceSlot> export_surface_slots;
  std::size_t export_surface_cursor = 0;
  std::unique_ptr<core::FrameBufferPool> exported_platform_pool;

  std::vector<PoolEntry> pools;
  std::uint64_t pool_access_seq = 0;
  std::unique_ptr<core::FrameBufferPool> imported_external_pool;

  // 独立 FIFO Fence 监控线程：零轮询等待 GPU 完成后唤醒协程并回收命令槽与源帧引用。
  std::mutex watcher_mutex;
  std::condition_variable watcher_cv;
  std::deque<PendingFence> pending_fences;
  bool watcher_stop = false;
  std::thread watcher_thread;
};

// 工具函数：插入标准 VkImageMemoryBarrier。
void vk_cmd_transition_image(VkCommandBuffer cmd, VkImage image, VkImageLayout old_layout,
                             VkImageLayout new_layout, VkPipelineStageFlags src_stage,
                             VkPipelineStageFlags dst_stage, VkAccessFlags src_access,
                             VkAccessFlags dst_access) noexcept;

// 工具函数：确保输入纹理所有平面均处于 SHADER_READ_ONLY_OPTIMAL（必要时插入布局转换屏障）。
void vk_ensure_shader_read_layout(VkCommandBuffer cmd, VulkanTextureStorage& storage,
                                  VkPipelineStageFlags dst_stage) noexcept;

// 工具函数：用 SPIR-V 字节数组创建 VkShaderModule。
VkShaderModule vk_create_shader_module(VkDevice device, const std::uint32_t* code,
                                       std::size_t word_count) noexcept;

// 工具函数：销毁 / 上传 3D LUT 纹理（ColorConvert Fragment 与 Readback Compute 共用）。
void vk_destroy_lut3d_entry(VkDevice dev, VulkanLut3DEntry& entry) noexcept;
bool vk_upload_lut3d_entry(VulkanGpuContext::Impl& ctx, std::uint32_t edge,
                           const float* rgba_floats, std::uint64_t hash,
                           VkPipelineStageFlags dst_stage, VulkanLut3DEntry& out) noexcept;

// 工具函数：初始化命令槽（CommandPool + Primary CommandBuffer + Fence）与释放已映射主机缓冲（Upload / Readback 共用）。
bool vk_ensure_cmd_slot(VkDevice device, std::uint32_t queue_family, VkCommandPool& cmd_pool,
                        VkCommandBuffer& cmd, VkFence& fence) noexcept;
void vk_destroy_mapped_buffer(VkDevice device, VkBuffer& buffer, VkDeviceMemory& memory,
                              void*& mapped, VkDeviceSize& capacity) noexcept;

}  // namespace yacut::platform::vulkan
