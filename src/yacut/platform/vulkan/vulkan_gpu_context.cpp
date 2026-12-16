// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/color_math.hpp"
#include "yacut/hal/external_platform_buffer.hpp"
#include "yacut/platform/vulkan/vulkan_gpu_context.hpp"

#if defined(__linux__)
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "yacut/platform/vulkan/vulkan_internal.hpp"

namespace yacut::platform::vulkan {
namespace {

VkFormat vk_format_for_single_plane(hal::PixelFormat fmt) noexcept {
  switch (fmt) {
    case hal::PixelFormat::rgba8:
      return VK_FORMAT_R8G8B8A8_UNORM;
    case hal::PixelFormat::bgra8:
      return VK_FORMAT_B8G8R8A8_UNORM;
    case hal::PixelFormat::rgba16f:
      return VK_FORMAT_R16G16B16A16_SFLOAT;
    case hal::PixelFormat::rgb10a2:
      return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    default:
      return VK_FORMAT_UNDEFINED;
  }
}

bool has_extension(const std::vector<VkExtensionProperties>& available, const char* name) noexcept {
  for (const VkExtensionProperties& prop : available) {
    if (std::strcmp(prop.extensionName, name) == 0) {
      return true;
    }
  }
  return false;
}

int device_type_score(VkPhysicalDeviceType type) noexcept {
  switch (type) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
      return 100;
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
      return 80;
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
      return 40;
    case VK_PHYSICAL_DEVICE_TYPE_CPU:
      return 20;
    default:
      return 10;
  }
}

// timeline semaphore 为 Vulkan 1.2 核心特性：实例与设备都必须声明 1.2 才能启用。
bool timeline_supported(VkPhysicalDevice dev, const VkPhysicalDeviceProperties& props,
                        std::uint32_t instance_api_version) noexcept {
  if (instance_api_version < VK_API_VERSION_1_2 || props.apiVersion < VK_API_VERSION_1_2) {
    return false;
  }
  VkPhysicalDeviceVulkan12Features features12{};
  features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
  VkPhysicalDeviceFeatures2 features{};
  features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  features.pNext = &features12;
  vkGetPhysicalDeviceFeatures2(dev, &features);
  return features12.timelineSemaphore == VK_TRUE;
}

bool is_10bit_yuv(hal::PixelFormat fmt) noexcept {
  return fmt == hal::PixelFormat::p010 || fmt == hal::PixelFormat::yuv420p10le ||
         fmt == hal::PixelFormat::yuv422p10le || fmt == hal::PixelFormat::yuv444p10le ||
         fmt == hal::PixelFormat::yuva420p10le || fmt == hal::PixelFormat::yuva422p10le ||
         fmt == hal::PixelFormat::yuva444p10le;
}

bool is_2plane_yuv(hal::PixelFormat fmt) noexcept {
  return fmt == hal::PixelFormat::nv12 || fmt == hal::PixelFormat::p010;
}

bool is_3plane_yuv(hal::PixelFormat fmt) noexcept {
  return fmt == hal::PixelFormat::yuv420p || fmt == hal::PixelFormat::yuv422p ||
         fmt == hal::PixelFormat::yuv444p || fmt == hal::PixelFormat::yuv420p10le ||
         fmt == hal::PixelFormat::yuv422p10le || fmt == hal::PixelFormat::yuv444p10le;
}

bool is_4plane_yuva(hal::PixelFormat fmt) noexcept {
  return fmt == hal::PixelFormat::yuva420p || fmt == hal::PixelFormat::yuva422p ||
         fmt == hal::PixelFormat::yuva444p || fmt == hal::PixelFormat::yuva420p10le ||
         fmt == hal::PixelFormat::yuva422p10le || fmt == hal::PixelFormat::yuva444p10le;
}

bool is_planar_yuv_format(hal::PixelFormat fmt) noexcept {
  return is_2plane_yuv(fmt) || is_3plane_yuv(fmt) || is_4plane_yuva(fmt);
}

void chroma_dimensions(hal::PixelFormat fmt, std::uint32_t width, std::uint32_t height,
                       std::uint32_t& cw, std::uint32_t& ch) noexcept {
  if (fmt == hal::PixelFormat::yuv444p || fmt == hal::PixelFormat::yuva444p ||
      fmt == hal::PixelFormat::yuv444p10le || fmt == hal::PixelFormat::yuva444p10le) {
    cw = width;
    ch = height;
  } else if (fmt == hal::PixelFormat::yuv422p || fmt == hal::PixelFormat::yuva422p ||
             fmt == hal::PixelFormat::yuv422p10le || fmt == hal::PixelFormat::yuva422p10le) {
    cw = (width + 1U) / 2U;
    ch = height;
  } else {
    cw = (width + 1U) / 2U;
    ch = (height + 1U) / 2U;
  }
}

core::BufferTraits pool_texture_traits(VulkanGpuContext::Impl* ctx,
                                       const hal::TextureDescriptor& descriptor) {
  core::BufferTraits traits;
  traits.create = [ctx, descriptor]() -> void* {
    auto* storage = new VulkanTextureStorage{};
    storage->device_holder = ctx->device_holder;
    storage->device = ctx->device;
    storage->completion_fence = 0;
    storage->width = descriptor.width;
    storage->height = descriptor.height;
    storage->format = descriptor.format;
    storage->kind = descriptor.kind;

    const bool is_yuv = is_planar_yuv_format(descriptor.format);
    const VkImageUsageFlags usage =
        is_yuv ? (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)
               : (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                  VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);

    bool ok = true;
    const VkFormat r_fmt = is_10bit_yuv(descriptor.format) ? VK_FORMAT_R16_UNORM : VK_FORMAT_R8_UNORM;
    const VkFormat rg_fmt =
        is_10bit_yuv(descriptor.format) ? VK_FORMAT_R16G16_UNORM : VK_FORMAT_R8G8_UNORM;
    if (is_2plane_yuv(descriptor.format)) {
      const std::uint32_t cw = (descriptor.width + 1U) / 2U;
      const std::uint32_t ch = (descriptor.height + 1U) / 2U;
      ok = ctx->create_image_plane(r_fmt, descriptor.width, descriptor.height, usage,
                                   storage->planes[0]) &&
           ctx->create_image_plane(rg_fmt, cw, ch, usage, storage->planes[1]);
      storage->plane_count = ok ? 2 : 0;
    } else if (is_3plane_yuv(descriptor.format)) {
      std::uint32_t cw = 0;
      std::uint32_t ch = 0;
      chroma_dimensions(descriptor.format, descriptor.width, descriptor.height, cw, ch);
      ok = ctx->create_image_plane(r_fmt, descriptor.width, descriptor.height, usage,
                                   storage->planes[0]) &&
           ctx->create_image_plane(r_fmt, cw, ch, usage, storage->planes[1]) &&
           ctx->create_image_plane(r_fmt, cw, ch, usage, storage->planes[2]);
      storage->plane_count = ok ? 3 : 0;
    } else if (is_4plane_yuva(descriptor.format)) {
      std::uint32_t cw = 0;
      std::uint32_t ch = 0;
      chroma_dimensions(descriptor.format, descriptor.width, descriptor.height, cw, ch);
      ok = ctx->create_image_plane(r_fmt, descriptor.width, descriptor.height, usage,
                                   storage->planes[0]) &&
           ctx->create_image_plane(r_fmt, cw, ch, usage, storage->planes[1]) &&
           ctx->create_image_plane(r_fmt, cw, ch, usage, storage->planes[2]) &&
           ctx->create_image_plane(r_fmt, descriptor.width, descriptor.height, usage,
                                   storage->planes[3]);
      storage->plane_count = ok ? 4 : 0;
    } else {
      const VkFormat vk_fmt = vk_format_for_single_plane(descriptor.format);
      if (vk_fmt == VK_FORMAT_UNDEFINED) {
        ok = false;
      } else {
        ok = ctx->create_image_plane(vk_fmt, descriptor.width, descriptor.height, usage,
                                     storage->planes[0]);
        storage->plane_count = ok ? 1 : 0;
      }
    }

    if (ok && descriptor.kind == hal::TextureKind::cpu_buffer) {
      const VkDeviceSize bytes =
          static_cast<VkDeviceSize>(descriptor.width) * descriptor.height * 4U;
      ok = ctx->create_buffer(
          bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
          storage->readback_buffer, storage->readback_memory);
      if (ok) {
        if (vkMapMemory(ctx->device, storage->readback_memory, 0, bytes, 0,
                        &storage->readback_mapped) != VK_SUCCESS) {
          ok = false;
        } else {
          storage->readback_size = bytes;
          std::memset(storage->readback_mapped, 0, static_cast<std::size_t>(bytes));
          storage->native_texture = storage->readback_mapped;
        }
      }
    } else if (ok) {
      storage->native_texture = storage;
    }

    if (!ok) {
      delete storage;
      return nullptr;
    }
    return hal::to_texture_payload(storage);
  };
  traits.destroy = [](void* payload) { delete hal::texture_storage_cast<VulkanTextureStorage>(payload); };
  traits.reset = [](void* payload) {
    auto* storage = hal::texture_storage_cast<VulkanTextureStorage>(payload);
    storage->owner.reset();
  };
  traits.payload_size = 0;
  return traits;
}

}  // namespace

void vk_cmd_transition_image(VkCommandBuffer cmd, VkImage image, VkImageLayout old_layout,
                             VkImageLayout new_layout, VkPipelineStageFlags src_stage,
                             VkPipelineStageFlags dst_stage, VkAccessFlags src_access,
                             VkAccessFlags dst_access) noexcept {
  VkImageMemoryBarrier barrier{};
  barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  barrier.oldLayout = old_layout;
  barrier.newLayout = new_layout;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = image;
  barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  barrier.subresourceRange.baseMipLevel = 0;
  barrier.subresourceRange.levelCount = 1;
  barrier.subresourceRange.baseArrayLayer = 0;
  barrier.subresourceRange.layerCount = 1;
  barrier.srcAccessMask = src_access;
  barrier.dstAccessMask = dst_access;
  vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

VkShaderModule vk_create_shader_module(VkDevice device, const std::uint32_t* code,
                                       std::size_t word_count) noexcept {
  if (device == VK_NULL_HANDLE || code == nullptr || word_count == 0) {
    return VK_NULL_HANDLE;
  }
  VkShaderModuleCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
  info.codeSize = word_count * sizeof(std::uint32_t);
  info.pCode = code;
  VkShaderModule mod = VK_NULL_HANDLE;
  if (vkCreateShaderModule(device, &info, nullptr, &mod) != VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }
  return mod;
}

void VulkanTextureStorage::destroy_gpu_resources() noexcept {
  if (device == VK_NULL_HANDLE) {
    return;
  }
  if (cached_framebuffer != VK_NULL_HANDLE) {
    vkDestroyFramebuffer(device, cached_framebuffer, nullptr);
    cached_framebuffer = VK_NULL_HANDLE;
    cached_render_pass = VK_NULL_HANDLE;
  }
  if (readback_mapped != nullptr && readback_memory != VK_NULL_HANDLE) {
    vkUnmapMemory(device, readback_memory);
    readback_mapped = nullptr;
  }
  if (readback_buffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(device, readback_buffer, nullptr);
    readback_buffer = VK_NULL_HANDLE;
  }
  if (readback_memory != VK_NULL_HANDLE) {
    vkFreeMemory(device, readback_memory, nullptr);
    readback_memory = VK_NULL_HANDLE;
  }
  for (VulkanPlane& plane : planes) {
    if (plane.view != VK_NULL_HANDLE) {
      vkDestroyImageView(device, plane.view, nullptr);
      plane.view = VK_NULL_HANDLE;
    }
    if (plane.image != VK_NULL_HANDLE) {
      vkDestroyImage(device, plane.image, nullptr);
      plane.image = VK_NULL_HANDLE;
    }
    if (plane.memory != VK_NULL_HANDLE) {
      vkFreeMemory(device, plane.memory, nullptr);
      plane.memory = VK_NULL_HANDLE;
    }
    plane.layout = VK_IMAGE_LAYOUT_UNDEFINED;
  }
  plane_count = 0;
}

VulkanTextureStorage::~VulkanTextureStorage() {
  owner.reset();
  destroy_gpu_resources();
}

VulkanGpuContext::Impl::Impl(VulkanContextOptions opts)
    : gpu_pool(1, "yacut-vk-gpu"), strand(gpu_pool) {
  if (init_instance_and_device(opts)) {
    watcher_thread = std::thread([this] { watcher_loop(); });
  }
}

VulkanGpuContext::Impl::~Impl() {
  // 严格先停并排空 gpu_pool 工作线程，确保所有在途渲染/上传任务结束后再拆监控线程与 GPU 资源。
  gpu_pool.stop();
  drain_fences();
  {
    std::lock_guard<std::mutex> lock(watcher_mutex);
    watcher_stop = true;
  }
  watcher_cv.notify_all();
  if (watcher_thread.joinable()) {
    watcher_thread.join();
  }

  clear_pools();

  if (device != VK_NULL_HANDLE) {
    std::lock_guard<std::mutex> rlock(readback_mutex);
    std::lock_guard<std::mutex> qlock(queue_mutex);
    vkDeviceWaitIdle(device);
    for (ReadbackSlot& slot : readback_slots) {
      if (slot.mapped != nullptr && slot.memory != VK_NULL_HANDLE) {
        vkUnmapMemory(device, slot.memory);
        slot.mapped = nullptr;
      }
      if (slot.buffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(device, slot.buffer, nullptr);
        slot.buffer = VK_NULL_HANDLE;
      }
      if (slot.memory != VK_NULL_HANDLE) {
        vkFreeMemory(device, slot.memory, nullptr);
        slot.memory = VK_NULL_HANDLE;
      }
      if (slot.fence != VK_NULL_HANDLE) {
        vkDestroyFence(device, slot.fence, nullptr);
        slot.fence = VK_NULL_HANDLE;
      }
      if (slot.cmd_pool != VK_NULL_HANDLE) {
        vkDestroyCommandPool(device, slot.cmd_pool, nullptr);
        slot.cmd_pool = VK_NULL_HANDLE;
        slot.cmd = VK_NULL_HANDLE;
      }
    }
    readback_slots.clear();
    for (UploadSlot& slot : upload_slots) {
      if (slot.mapped != nullptr && slot.memory != VK_NULL_HANDLE) {
        vkUnmapMemory(device, slot.memory);
        slot.mapped = nullptr;
      }
      if (slot.buffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(device, slot.buffer, nullptr);
        slot.buffer = VK_NULL_HANDLE;
      }
      if (slot.memory != VK_NULL_HANDLE) {
        vkFreeMemory(device, slot.memory, nullptr);
        slot.memory = VK_NULL_HANDLE;
      }
      if (slot.fence != VK_NULL_HANDLE) {
        vkDestroyFence(device, slot.fence, nullptr);
        slot.fence = VK_NULL_HANDLE;
      }
      if (slot.cmd_pool != VK_NULL_HANDLE) {
        vkDestroyCommandPool(device, slot.cmd_pool, nullptr);
        slot.cmd_pool = VK_NULL_HANDLE;
        slot.cmd = VK_NULL_HANDLE;
      }
    }
    upload_slots.clear();
    if (timeline_sem != VK_NULL_HANDLE) {
      vkDestroySemaphore(device, timeline_sem, nullptr);
      timeline_sem = VK_NULL_HANDLE;
    }
  }

  // VkDevice 与 VkInstance 交由 device_holder 统一销毁：无残留纹理时当场释放，
  // 若仍有池外 FrameRef 存活则自动保活至最后一张 VulkanTextureStorage 销毁后再释放。
  device = VK_NULL_HANDLE;
  instance = VK_NULL_HANDLE;
  device_holder.reset();
}

bool VulkanGpuContext::Impl::init_instance_and_device(const VulkanContextOptions& opts) {
  std::uint32_t ext_count = 0;
  if (vkEnumerateInstanceExtensionProperties(nullptr, &ext_count, nullptr) != VK_SUCCESS) {
    return false;
  }
  std::vector<VkExtensionProperties> avail_exts(ext_count);
  if (ext_count > 0 &&
      vkEnumerateInstanceExtensionProperties(nullptr, &ext_count, avail_exts.data()) !=
          VK_SUCCESS) {
    return false;
  }

  std::vector<const char*> enabled_inst_exts;
  bool has_surface_ext = false;
  for (const std::string& req : opts.required_instance_extensions) {
    if (!has_extension(avail_exts, req.c_str())) {
      return false;
    }
    enabled_inst_exts.push_back(req.c_str());
    if (req == "VK_KHR_surface") {
      has_surface_ext = true;
    }
  }
  for (const std::string& opt : opts.optional_instance_extensions) {
    if (has_extension(avail_exts, opt.c_str())) {
      enabled_inst_exts.push_back(opt.c_str());
      if (opt == "VK_KHR_surface") {
        has_surface_ext = true;
      } else if (opt == "VK_EXT_swapchain_colorspace") {
        has_swapchain_colorspace = true;
      }
    }
  }
  // 启用 SwapChain 时自动按需开启 VK_EXT_swapchain_colorspace，以支持 HDR10 / scRGB 直通上屏。
  if (opts.enable_swapchain && has_surface_ext && !has_swapchain_colorspace &&
      has_extension(avail_exts, "VK_EXT_swapchain_colorspace")) {
    enabled_inst_exts.push_back("VK_EXT_swapchain_colorspace");
    has_swapchain_colorspace = true;
  }

  VkApplicationInfo app_info{};
  app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
  app_info.pApplicationName = "YACutEditor";
  app_info.applicationVersion = VK_MAKE_VERSION(0, 1, 0);
  app_info.pEngineName = "YACut";
  app_info.engineVersion = VK_MAKE_VERSION(0, 1, 0);

  VkInstanceCreateInfo inst_info{};
  inst_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
  inst_info.pApplicationInfo = &app_info;
  inst_info.enabledExtensionCount = static_cast<std::uint32_t>(enabled_inst_exts.size());
  inst_info.ppEnabledExtensionNames =
      enabled_inst_exts.empty() ? nullptr : enabled_inst_exts.data();

  // 优先 1.2（timeline semaphore 为设备特性，异步帧依赖需要它）；不支持时逐级降级。
  constexpr std::array<std::uint32_t, 3> kApiVersions{VK_API_VERSION_1_2, VK_API_VERSION_1_1,
                                                      VK_API_VERSION_1_0};
  for (const std::uint32_t api_version : kApiVersions) {
    app_info.apiVersion = api_version;
    if (vkCreateInstance(&inst_info, nullptr, &instance) == VK_SUCCESS &&
        instance != VK_NULL_HANDLE) {
      instance_api_version = api_version;
      break;
    }
    instance = VK_NULL_HANDLE;
  }
  if (instance == VK_NULL_HANDLE) {
    return false;
  }
  device_holder = std::make_shared<VkDeviceHolder>();
  device_holder->instance = instance;

  std::uint32_t dev_count = 0;
  if (vkEnumeratePhysicalDevices(instance, &dev_count, nullptr) != VK_SUCCESS || dev_count == 0) {
    return false;
  }
  std::vector<VkPhysicalDevice> devices(dev_count);
  if (vkEnumeratePhysicalDevices(instance, &dev_count, devices.data()) != VK_SUCCESS) {
    return false;
  }

  int best_score = -1;
  VkPhysicalDevice best_dev = VK_NULL_HANDLE;
  std::uint32_t best_family = UINT32_MAX;
  bool best_has_swapchain = false;
  bool best_has_hdr_metadata = false;
  bool best_has_timeline = false;

  for (VkPhysicalDevice candidate : devices) {
    std::uint32_t qf_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(candidate, &qf_count, nullptr);
    if (qf_count == 0) {
      continue;
    }
    std::vector<VkQueueFamilyProperties> qfs(qf_count);
    vkGetPhysicalDeviceQueueFamilyProperties(candidate, &qf_count, qfs.data());

    std::uint32_t gfx_idx = UINT32_MAX;
    for (std::uint32_t i = 0; i < qf_count; ++i) {
      if ((qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0) {
        gfx_idx = i;
        break;
      }
    }
    if (gfx_idx == UINT32_MAX) {
      continue;
    }

    // 探测设备扩展：SwapChain + 可选 HDR 元数据 + 可选外部显存零拷贝（Win32 D3D11 / Linux DMA-BUF）。
    bool swapchain_ok = false;
    bool hdr_meta_ok = false;
    bool ext_win32_ok = false;
    bool ext_dmabuf_ok = false;
    bool ext_drm_mod_ok = false;
    {
      std::uint32_t dext_count = 0;
      if (vkEnumerateDeviceExtensionProperties(candidate, nullptr, &dext_count, nullptr) ==
              VK_SUCCESS &&
          dext_count > 0) {
        std::vector<VkExtensionProperties> dexts(dext_count);
        if (vkEnumerateDeviceExtensionProperties(candidate, nullptr, &dext_count, dexts.data()) ==
            VK_SUCCESS) {
          if (opts.enable_swapchain && has_surface_ext) {
            swapchain_ok = has_extension(dexts, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
            hdr_meta_ok = swapchain_ok && has_extension(dexts, "VK_EXT_hdr_metadata");
          }
          if (instance_api_version >= VK_API_VERSION_1_1) {
#if defined(_WIN32)
            ext_win32_ok = has_extension(dexts, "VK_KHR_external_memory_win32");
#elif defined(__linux__)
            ext_dmabuf_ok = has_extension(dexts, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) &&
                            has_extension(dexts, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
            ext_drm_mod_ok =
                ext_dmabuf_ok && has_extension(dexts, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
#endif
          }
        }
      }
    }

    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(candidate, &props);
    if (props.apiVersion < VK_API_VERSION_1_1) {
      ext_win32_ok = false;
      ext_dmabuf_ok = false;
      ext_drm_mod_ok = false;
    }
    const int score = device_type_score(props.deviceType) + (swapchain_ok ? 1000 : 0);
    if (score > best_score) {
      best_score = score;
      best_dev = candidate;
      best_family = gfx_idx;
      best_has_swapchain = swapchain_ok;
      best_has_hdr_metadata = hdr_meta_ok;
      best_has_timeline = timeline_supported(candidate, props, instance_api_version);
      has_external_memory_win32 = ext_win32_ok;
      has_external_memory_dmabuf = ext_dmabuf_ok;
      has_drm_format_modifier = ext_drm_mod_ok;
    }
  }

  if (best_dev == VK_NULL_HANDLE) {
    return false;
  }

  physical_device = best_dev;
  graphics_queue_family = best_family;
  has_swapchain = best_has_swapchain;
  has_hdr_metadata = best_has_hdr_metadata;
  has_timeline = best_has_timeline;

  const float priority = 1.0F;
  VkDeviceQueueCreateInfo queue_info{};
  queue_info.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
  queue_info.queueFamilyIndex = graphics_queue_family;
  queue_info.queueCount = 1;
  queue_info.pQueuePriorities = &priority;

  std::vector<const char*> dev_exts;
  if (has_swapchain) {
    dev_exts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    if (has_hdr_metadata) {
      dev_exts.push_back("VK_EXT_hdr_metadata");
    }
  }
  if (has_external_memory_win32) {
    dev_exts.push_back("VK_KHR_external_memory_win32");
  }
  if (has_external_memory_dmabuf) {
    dev_exts.push_back(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
    dev_exts.push_back(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
    if (has_drm_format_modifier) {
      dev_exts.push_back(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
    }
  }

  VkPhysicalDeviceVulkan12Features enabled12{};
  enabled12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
  enabled12.timelineSemaphore = VK_TRUE;

  VkDeviceCreateInfo dev_info{};
  dev_info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
  dev_info.pNext = has_timeline ? &enabled12 : nullptr;
  dev_info.queueCreateInfoCount = 1;
  dev_info.pQueueCreateInfos = &queue_info;
  dev_info.enabledExtensionCount = static_cast<std::uint32_t>(dev_exts.size());
  dev_info.ppEnabledExtensionNames = dev_exts.empty() ? nullptr : dev_exts.data();

  if (vkCreateDevice(physical_device, &dev_info, nullptr, &device) != VK_SUCCESS ||
      device == VK_NULL_HANDLE) {
    return false;
  }
  device_holder->device = device;

  vkGetDeviceQueue(device, graphics_queue_family, 0, &graphics_queue);
  return create_timeline_semaphore();
}

bool VulkanGpuContext::Impl::create_timeline_semaphore() noexcept {
  if (!has_timeline) {
    return true;
  }
  VkSemaphoreTypeCreateInfo type_info{};
  type_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
  type_info.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
  type_info.initialValue = 0;

  VkSemaphoreCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
  info.pNext = &type_info;
  if (vkCreateSemaphore(device, &info, nullptr, &timeline_sem) != VK_SUCCESS) {
    timeline_sem = VK_NULL_HANDLE;
    has_timeline = false;
    return false;
  }
  timeline_value = 0;
  return true;
}

std::uint64_t VulkanGpuContext::Impl::next_timeline_seq_locked() noexcept {
  return ++timeline_value;
}

bool VulkanGpuContext::Impl::submit_locked(VkCommandBuffer cmd, VkFence fence,
                                           std::uint64_t wait_seq, std::uint64_t signal_seq) noexcept {
  VkTimelineSemaphoreSubmitInfo timeline_submit{};
  VkSubmitInfo submit{};
  submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  submit.commandBufferCount = 1;
  submit.pCommandBuffers = &cmd;

  VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
  std::uint64_t wait_value = wait_seq;
  std::uint64_t signal_value = signal_seq;
  if (timeline_sem != VK_NULL_HANDLE) {
    timeline_submit.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
    timeline_submit.signalSemaphoreValueCount = 1;
    timeline_submit.pSignalSemaphoreValues = &signal_value;
    submit.pNext = &timeline_submit;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &timeline_sem;
    if (wait_seq > 0) {
      timeline_submit.waitSemaphoreValueCount = 1;
      timeline_submit.pWaitSemaphoreValues = &wait_value;
      submit.waitSemaphoreCount = 1;
      submit.pWaitSemaphores = &timeline_sem;
      submit.pWaitDstStageMask = &wait_stage;
    }
  }
  return vkQueueSubmit(graphics_queue, 1, &submit, fence) == VK_SUCCESS;
}

bool VulkanGpuContext::Impl::wait_timeline(std::uint64_t seq) noexcept {
  if (seq == 0 || timeline_sem == VK_NULL_HANDLE || device == VK_NULL_HANDLE) {
    return true;
  }
  constexpr std::uint64_t kWaitCpuTimeoutNs = 2'000'000'000ULL;  // 2s 上限，防止驱动异常导致呈现/回读线程永久死锁
  VkSemaphoreWaitInfo info{};
  info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
  info.semaphoreCount = 1;
  info.pSemaphores = &timeline_sem;
  info.pValues = &seq;
  return vkWaitSemaphores(device, &info, kWaitCpuTimeoutNs) == VK_SUCCESS;
}

std::uint32_t VulkanGpuContext::Impl::find_memory_type(
    std::uint32_t type_filter, VkMemoryPropertyFlags properties) const noexcept {
  VkPhysicalDeviceMemoryProperties mem_props{};
  vkGetPhysicalDeviceMemoryProperties(physical_device, &mem_props);
  for (std::uint32_t i = 0; i < mem_props.memoryTypeCount; ++i) {
    if ((type_filter & (1U << i)) != 0U &&
        (mem_props.memoryTypes[i].propertyFlags & properties) == properties) {
      return i;
    }
  }
  return UINT32_MAX;
}

bool VulkanGpuContext::Impl::create_buffer(VkDeviceSize size, VkBufferUsageFlags usage,
                                           VkMemoryPropertyFlags properties, VkBuffer& out_buffer,
                                           VkDeviceMemory& out_memory) noexcept {
  VkBufferCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  info.size = size;
  info.usage = usage;
  info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  if (vkCreateBuffer(device, &info, nullptr, &out_buffer) != VK_SUCCESS) {
    return false;
  }

  VkMemoryRequirements req{};
  vkGetBufferMemoryRequirements(device, out_buffer, &req);
  const std::uint32_t mem_type = find_memory_type(req.memoryTypeBits, properties);
  if (mem_type == UINT32_MAX) {
    vkDestroyBuffer(device, out_buffer, nullptr);
    out_buffer = VK_NULL_HANDLE;
    return false;
  }

  VkMemoryAllocateInfo alloc{};
  alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  alloc.allocationSize = req.size;
  alloc.memoryTypeIndex = mem_type;
  if (vkAllocateMemory(device, &alloc, nullptr, &out_memory) != VK_SUCCESS) {
    vkDestroyBuffer(device, out_buffer, nullptr);
    out_buffer = VK_NULL_HANDLE;
    return false;
  }

  if (vkBindBufferMemory(device, out_buffer, out_memory, 0) != VK_SUCCESS) {
    vkFreeMemory(device, out_memory, nullptr);
    vkDestroyBuffer(device, out_buffer, nullptr);
    out_buffer = VK_NULL_HANDLE;
    out_memory = VK_NULL_HANDLE;
    return false;
  }
  return true;
}

bool VulkanGpuContext::Impl::create_image_plane(VkFormat format, std::uint32_t width,
                                                std::uint32_t height, VkImageUsageFlags usage,
                                                VulkanPlane& out) noexcept {
  VkImageCreateInfo img_info{};
  img_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  img_info.imageType = VK_IMAGE_TYPE_2D;
  img_info.format = format;
  img_info.extent.width = width;
  img_info.extent.height = height;
  img_info.extent.depth = 1;
  img_info.mipLevels = 1;
  img_info.arrayLayers = 1;
  img_info.samples = VK_SAMPLE_COUNT_1_BIT;
  img_info.tiling = VK_IMAGE_TILING_OPTIMAL;
  img_info.usage = usage;
  img_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  img_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

  if (vkCreateImage(device, &img_info, nullptr, &out.image) != VK_SUCCESS) {
    return false;
  }

  VkMemoryRequirements req{};
  vkGetImageMemoryRequirements(device, out.image, &req);
  const std::uint32_t mem_type =
      find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (mem_type == UINT32_MAX) {
    vkDestroyImage(device, out.image, nullptr);
    out.image = VK_NULL_HANDLE;
    return false;
  }

  VkMemoryAllocateInfo alloc{};
  alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  alloc.allocationSize = req.size;
  alloc.memoryTypeIndex = mem_type;
  if (vkAllocateMemory(device, &alloc, nullptr, &out.memory) != VK_SUCCESS) {
    vkDestroyImage(device, out.image, nullptr);
    out.image = VK_NULL_HANDLE;
    return false;
  }

  if (vkBindImageMemory(device, out.image, out.memory, 0) != VK_SUCCESS) {
    vkFreeMemory(device, out.memory, nullptr);
    vkDestroyImage(device, out.image, nullptr);
    out.image = VK_NULL_HANDLE;
    out.memory = VK_NULL_HANDLE;
    return false;
  }

  VkImageViewCreateInfo view_info{};
  view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  view_info.image = out.image;
  view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
  view_info.format = format;
  view_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  view_info.subresourceRange.baseMipLevel = 0;
  view_info.subresourceRange.levelCount = 1;
  view_info.subresourceRange.baseArrayLayer = 0;
  view_info.subresourceRange.layerCount = 1;
  if (vkCreateImageView(device, &view_info, nullptr, &out.view) != VK_SUCCESS) {
    vkFreeMemory(device, out.memory, nullptr);
    vkDestroyImage(device, out.image, nullptr);
    out.image = VK_NULL_HANDLE;
    out.memory = VK_NULL_HANDLE;
    return false;
  }

  out.format = format;
  out.layout = VK_IMAGE_LAYOUT_UNDEFINED;
  out.width = width;
  out.height = height;
  return true;
}

bool VulkanGpuContext::Impl::ensure_upload_slot(UploadSlot& slot,
                                                VkDeviceSize required_bytes) noexcept {
  if (slot.cmd_pool == VK_NULL_HANDLE) {
    VkCommandPoolCreateInfo pool_info{};
    pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool_info.queueFamilyIndex = graphics_queue_family;
    if (vkCreateCommandPool(device, &pool_info, nullptr, &slot.cmd_pool) != VK_SUCCESS) {
      return false;
    }

    VkCommandBufferAllocateInfo alloc_info{};
    alloc_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    alloc_info.commandPool = slot.cmd_pool;
    alloc_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc_info.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(device, &alloc_info, &slot.cmd) != VK_SUCCESS) {
      return false;
    }

    VkFenceCreateInfo fence_info{};
    fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (vkCreateFence(device, &fence_info, nullptr, &slot.fence) != VK_SUCCESS) {
      return false;
    }
  }

  if (slot.buffer != VK_NULL_HANDLE && slot.capacity >= required_bytes) {
    return true;
  }
  if (slot.mapped != nullptr && slot.memory != VK_NULL_HANDLE) {
    vkUnmapMemory(device, slot.memory);
    slot.mapped = nullptr;
  }
  if (slot.buffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(device, slot.buffer, nullptr);
    slot.buffer = VK_NULL_HANDLE;
  }
  if (slot.memory != VK_NULL_HANDLE) {
    vkFreeMemory(device, slot.memory, nullptr);
    slot.memory = VK_NULL_HANDLE;
  }
  slot.capacity = 0;

  const VkDeviceSize alloc_size = std::max<VkDeviceSize>(required_bytes, 4U * 1024U * 1024U);
  if (!create_buffer(alloc_size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                     slot.buffer, slot.memory)) {
    return false;
  }
  if (vkMapMemory(device, slot.memory, 0, alloc_size, 0, &slot.mapped) != VK_SUCCESS) {
    vkDestroyBuffer(device, slot.buffer, nullptr);
    vkFreeMemory(device, slot.memory, nullptr);
    slot.buffer = VK_NULL_HANDLE;
    slot.memory = VK_NULL_HANDLE;
    return false;
  }
  slot.capacity = alloc_size;
  return true;
}

VulkanGpuContext::Impl::UploadSlot* VulkanGpuContext::Impl::acquire_upload_slot_locked(
    VkDeviceSize required_bytes) noexcept {
  if (upload_slots.empty()) {
    upload_slots.resize(3);
  }
  UploadSlot& slot = upload_slots[upload_cursor];
  upload_cursor = (upload_cursor + 1U) % upload_slots.size();

  // 槽位仍在被 GPU 读取时先等它完成：环深 3，正常情况下无需等待。
  if (slot.in_flight) {
    if (slot.fence == VK_NULL_HANDLE ||
        vkWaitForFences(device, 1, &slot.fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) {
      return nullptr;
    }
    slot.in_flight = false;
    slot.held_target.reset();
  }
  if (!ensure_upload_slot(slot, required_bytes)) {
    return nullptr;
  }
  vkResetCommandBuffer(slot.cmd, 0);
  return &slot;
}

bool VulkanGpuContext::Impl::upload_planes_locked(VulkanTextureStorage& storage,
                                                  const core::FrameRef& target_owner,
                                                  const std::uint8_t* src, hal::PixelFormat fmt,
                                                  std::uint32_t width, std::uint32_t height,
                                                  std::uint64_t* out_seq) noexcept {
  std::uint32_t cw = 0;
  std::uint32_t ch = 0;
  chroma_dimensions(fmt, width, height, cw, ch);
  const std::size_t bps = is_10bit_yuv(fmt) ? 2U : 1U;
  const std::size_t y_bytes = static_cast<std::size_t>(width) * height * bps;
  const std::size_t c_bytes = static_cast<std::size_t>(cw) * ch * bps;

  VkDeviceSize total_bytes = 0;
  std::array<VkDeviceSize, 4> offsets{0, 0, 0, 0};
  if (is_2plane_yuv(fmt)) {
    offsets[0] = 0;
    offsets[1] = static_cast<VkDeviceSize>(y_bytes);
    total_bytes = static_cast<VkDeviceSize>(y_bytes + c_bytes * 2U);
  } else if (is_3plane_yuv(fmt)) {
    offsets[0] = 0;
    offsets[1] = static_cast<VkDeviceSize>(y_bytes);
    offsets[2] = static_cast<VkDeviceSize>(y_bytes + c_bytes);
    total_bytes = static_cast<VkDeviceSize>(y_bytes + c_bytes * 2U);
  } else if (is_4plane_yuva(fmt)) {
    offsets[0] = 0;
    offsets[1] = static_cast<VkDeviceSize>(y_bytes);
    offsets[2] = static_cast<VkDeviceSize>(y_bytes + c_bytes);
    offsets[3] = static_cast<VkDeviceSize>(y_bytes + c_bytes * 2U);
    total_bytes = static_cast<VkDeviceSize>(y_bytes * 2U + c_bytes * 2U);
  } else {
    offsets[0] = 0;
    total_bytes = static_cast<VkDeviceSize>(width) * height * 4U;
  }

  UploadSlot* slot = acquire_upload_slot_locked(total_bytes);
  if (slot == nullptr) {
    return false;
  }
  std::memcpy(slot->mapped, src, static_cast<std::size_t>(total_bytes));

  VkCommandBufferBeginInfo begin_info{};
  begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (vkBeginCommandBuffer(slot->cmd, &begin_info) != VK_SUCCESS) {
    return false;
  }

  for (std::size_t i = 0; i < storage.plane_count; ++i) {
    VulkanPlane& plane = storage.planes[i];
    vk_cmd_transition_image(slot->cmd, plane.image, VK_IMAGE_LAYOUT_UNDEFINED,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);

    VkBufferImageCopy region{};
    region.bufferOffset = offsets[i];
    region.bufferRowLength = 0;
    region.bufferImageHeight = 0;
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = 0;
    region.imageSubresource.baseArrayLayer = 0;
    region.imageSubresource.layerCount = 1;
    region.imageExtent.width = plane.width;
    region.imageExtent.height = plane.height;
    region.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(slot->cmd, slot->buffer, plane.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    vk_cmd_transition_image(slot->cmd, plane.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    plane.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  }

  if (vkEndCommandBuffer(slot->cmd) != VK_SUCCESS) {
    return false;
  }

  vkResetFences(device, 1, &slot->fence);
  // 等上一次分配的序号：同队列提交只有执行顺序保证，内存依赖仍需 semaphore 显式建立。
  const std::uint64_t wait_seq = last_timeline_seq_locked();
  std::uint64_t seq = next_timeline_seq_locked();
  if (!submit_locked(slot->cmd, slot->fence, wait_seq, seq)) {
    return false;
  }
  if (timeline_sem == VK_NULL_HANDLE) {
    // 无 timeline 能力的驱动退回同步上传：提交后立即等待，后续读取必然可见。
    if (vkWaitForFences(device, 1, &slot->fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) {
      return false;
    }
    seq = 0;
  } else {
    slot->in_flight = true;
    // 保活目标纹理句柄直至上传 fence 完成：即使下游因 token 取消提前释放 FrameRef，
    // 也不会在 vkCmdCopyBufferToImage 未完成前把同一 VkImage 归还纹理池造成跨帧画面污染。
    slot->held_target = target_owner;
  }

  if (out_seq != nullptr) {
    *out_seq = seq;
  }
  return true;
}

core::FrameBufferPool& VulkanGpuContext::Impl::texture_pool(
    const hal::TextureDescriptor& descriptor) {
  std::lock_guard<std::mutex> lock(queue_mutex);
  for (PoolEntry& entry : pools) {
    if (entry.descriptor == descriptor) {
      return *entry.pool;
    }
  }
  pools.push_back(PoolEntry{
      descriptor,
      std::make_unique<core::FrameBufferPool>(pool_texture_traits(this, descriptor), 16)});
  return *pools.back().pool;
}

void VulkanGpuContext::Impl::enqueue_fence(VkFence fence,
                                           std::shared_ptr<core::CallbackAwaiter> awaiter,
                                           std::function<void()> on_complete) {
  {
    std::lock_guard<std::mutex> lock(watcher_mutex);
    pending_fences.push_back(PendingFence{fence, std::move(awaiter), std::move(on_complete)});
  }
  watcher_cv.notify_one();
}

void VulkanGpuContext::Impl::drain_fences() noexcept {
  if (!watcher_thread.joinable()) {
    return;
  }
  std::unique_lock<std::mutex> lock(watcher_mutex);
  watcher_cv.wait(lock, [this] { return pending_fences.empty(); });
}

void VulkanGpuContext::Impl::watcher_loop() {
  for (;;) {
    PendingFence item;
    {
      std::unique_lock<std::mutex> lock(watcher_mutex);
      watcher_cv.wait(lock, [this] { return watcher_stop || !pending_fences.empty(); });
      if (pending_fences.empty()) {
        if (watcher_stop) {
          return;
        }
        continue;
      }
      item = std::move(pending_fences.front());
    }

    if (device != VK_NULL_HANDLE && item.fence != VK_NULL_HANDLE) {
      static_cast<void>(vkWaitForFences(device, 1, &item.fence, VK_TRUE, UINT64_MAX));
    }
    if (item.on_complete) {
      item.on_complete();
    }
    if (item.awaiter) {
      item.awaiter->complete();
    }

    {
      std::lock_guard<std::mutex> lock(watcher_mutex);
      if (!pending_fences.empty()) {
        pending_fences.pop_front();
      }
    }
    watcher_cv.notify_all();
  }
}

void VulkanGpuContext::Impl::clear_pools() noexcept {
  drain_fences();
  std::vector<core::FrameRef> released_uploads;
  if (device != VK_NULL_HANDLE) {
    std::lock_guard<std::mutex> qlock(queue_mutex);
    vkDeviceWaitIdle(device);
    for (UploadSlot& slot : upload_slots) {
      slot.in_flight = false;
      if (slot.held_target.valid()) {
        released_uploads.push_back(std::move(slot.held_target));
      }
    }
  }
  released_uploads.clear();
  std::vector<PoolEntry> old_pools;
  std::unique_ptr<core::FrameBufferPool> old_ext_pool;
  {
    std::lock_guard<std::mutex> lock(queue_mutex);
    old_pools.swap(pools);
    old_ext_pool.swap(imported_external_pool);
  }
  old_ext_pool.reset();
  old_pools.clear();
}

VulkanGpuContext::VulkanGpuContext(VulkanContextOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

VulkanGpuContext::~VulkanGpuContext() = default;

bool VulkanGpuContext::valid() const noexcept {
  return impl_ != nullptr && impl_->instance != VK_NULL_HANDLE && impl_->device != VK_NULL_HANDLE &&
         impl_->graphics_queue != VK_NULL_HANDLE;
}

bool VulkanGpuContext::swapchain_supported() const noexcept {
  return valid() && impl_->has_swapchain;
}

bool VulkanGpuContext::swapchain_colorspace_supported() const noexcept {
  return valid() && impl_->has_swapchain_colorspace;
}

bool VulkanGpuContext::hdr_metadata_supported() const noexcept {
  return valid() && impl_->has_hdr_metadata;
}

core::SerialExecutor& VulkanGpuContext::executor() noexcept { return impl_->strand; }

core::FrameBufferPool& VulkanGpuContext::texture_pool(const hal::TextureDescriptor& descriptor) {
  return impl_->texture_pool(descriptor);
}

bool VulkanGpuContext::supports_platform_buffer_import() const noexcept {
  return valid() && (impl_->has_external_memory_win32 || impl_->has_external_memory_dmabuf);
}

core::Expected<hal::ImportedTexture> VulkanGpuContext::Impl::import_external_platform_buffer(
    const hal::ExternalTexture& external) {
#if !defined(_WIN32) && !defined(__linux__)
  (void)external;
  return core::ErrorCode::unsupported_format;
#else
  const auto* box = static_cast<const hal::ExternalPlatformBufferBox*>(external.native_handle);
  if (box == nullptr || box->magic != hal::kExternalPlatformBufferMagic) {
    return core::ErrorCode::unsupported_format;
  }
  const bool is_nv12 = (external.format == hal::PixelFormat::nv12);
  const bool is_p010 = (external.format == hal::PixelFormat::p010);
  if (!is_nv12 && !is_p010) {
    return core::ErrorCode::unsupported_format;
  }

  const VkFormat multi_fmt =
      is_p010 ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16
              : VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
  const VkFormat y_view_fmt = is_p010 ? VK_FORMAT_R16_UNORM : VK_FORMAT_R8_UNORM;
  const VkFormat uv_view_fmt = is_p010 ? VK_FORMAT_R16G16_UNORM : VK_FORMAT_R8G8_UNORM;

  // 校验驱动支持对该 2-plane 外部纹理创建分平面采样视图。
  VkFormatProperties fmt_props{};
  vkGetPhysicalDeviceFormatProperties(physical_device, multi_fmt, &fmt_props);
  if ((fmt_props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) == 0U) {
    return core::ErrorCode::unsupported_format;
  }

  VkExternalMemoryHandleTypeFlagBits handle_type{};
#if defined(_WIN32)
  if (box->kind != hal::ExternalMemoryHandleKind::win32_nt_handle || !has_external_memory_win32 ||
      box->win32_nt_handle == nullptr) {
    return core::ErrorCode::unsupported_format;
  }
  handle_type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
#elif defined(__linux__)
  if (box->kind != hal::ExternalMemoryHandleKind::linux_dma_buf || !has_external_memory_dmabuf ||
      box->object_count == 0 || box->object_fds[0] < 0 || box->plane_count < 2) {
    return core::ErrorCode::unsupported_format;
  }
  // 当前单内存对象多平面（标准 VA-API NV12/P010 DRM_PRIME 布局）直通导入；
  // 极少数多独立 object 分散内存布局自动返回 unsupported_format 走 CPU 回退。
  if (box->plane_object_index[0] != 0 || box->plane_object_index[1] != 0) {
    return core::ErrorCode::unsupported_format;
  }
  handle_type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
#endif

  VkExternalMemoryImageCreateInfo ext_img_info{};
  ext_img_info.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
  ext_img_info.handleTypes = handle_type;

  VkImageCreateInfo img_info{};
  img_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  img_info.pNext = &ext_img_info;
  img_info.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
  img_info.imageType = VK_IMAGE_TYPE_2D;
  img_info.format = multi_fmt;
  img_info.extent = {external.width, external.height, 1};
  img_info.mipLevels = 1;
  img_info.arrayLayers = 1;
  img_info.samples = VK_SAMPLE_COUNT_1_BIT;
  img_info.tiling = VK_IMAGE_TILING_OPTIMAL;
  img_info.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
  img_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  img_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

#if defined(__linux__)
  VkSubresourceLayout plane_layouts[2]{};
  VkImageDrmFormatModifierExplicitCreateInfoEXT drm_mod_info{};
  if (has_drm_format_modifier && box->object_modifiers[0] != 0 &&
      box->object_modifiers[0] != 0x00FFFFFFFFFFFFFFULL) {
    plane_layouts[0].offset = box->plane_offset[0];
    plane_layouts[0].rowPitch = box->plane_pitch[0];
    plane_layouts[1].offset = box->plane_offset[1];
    plane_layouts[1].rowPitch = box->plane_pitch[1];
    drm_mod_info.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT;
    drm_mod_info.pNext = ext_img_info.pNext;
    drm_mod_info.drmFormatModifier = box->object_modifiers[0];
    drm_mod_info.drmFormatModifierPlaneCount = 2;
    drm_mod_info.pPlaneLayouts = plane_layouts;
    ext_img_info.pNext = &drm_mod_info;
    img_info.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
  }
#endif

  core::FrameBufferPool* ext_pool = nullptr;
  {
    std::lock_guard<std::mutex> lock(queue_mutex);
    if (!imported_external_pool) {
      core::BufferTraits ext_traits;
      ext_traits.create = []() -> void* {
        return hal::to_texture_payload(new VulkanTextureStorage{});
      };
      ext_traits.destroy = [](void* payload) {
        delete hal::texture_storage_cast<VulkanTextureStorage>(payload);
      };
      ext_traits.reset = [](void* payload) {
        auto* s = hal::texture_storage_cast<VulkanTextureStorage>(payload);
        s->owner.reset();
        s->destroy_gpu_resources();
        s->device_holder.reset();
        s->device = VK_NULL_HANDLE;
        s->native_texture = nullptr;
        s->completion_fence = 0;
      };
      ext_traits.payload_size = 0;
      imported_external_pool = std::make_unique<core::FrameBufferPool>(ext_traits, 32);
    }
    ext_pool = imported_external_pool.get();
  }

  core::BufferHandle handle = ext_pool->acquire();
  if (!handle.valid()) {
    return core::ErrorCode::render_failed;
  }
  auto* storage = hal::texture_storage_cast<VulkanTextureStorage>(handle.data());
  storage->device_holder = device_holder;
  storage->device = device;
  storage->width = external.width;
  storage->height = external.height;
  storage->format = external.format;
  storage->kind = hal::TextureKind::native_texture;
  storage->color = external.color;
  storage->owner = external.owner;
  storage->native_texture = storage;

  if (vkCreateImage(device, &img_info, nullptr, &storage->planes[0].image) != VK_SUCCESS) {
    return core::ErrorCode::unsupported_format;
  }

  VkMemoryRequirements mem_req{};
  vkGetImageMemoryRequirements(device, storage->planes[0].image, &mem_req);
  const std::uint32_t mem_type =
      find_memory_type(mem_req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (mem_type == UINT32_MAX) {
    return core::ErrorCode::unsupported_format;
  }

  VkMemoryDedicatedAllocateInfo dedicated{};
  dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
  dedicated.image = storage->planes[0].image;

  VkMemoryAllocateInfo alloc_info{};
  alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  alloc_info.allocationSize = mem_req.size;
  alloc_info.memoryTypeIndex = mem_type;

#if defined(_WIN32)
  // 遵循 Vulkan 1.1+ VK_KHR_external_memory_win32 ABI，避免本目录引入 <windows.h>。
  struct VkImportMemoryWin32HandleInfoCompat {
    VkStructureType sType;
    const void* pNext;
    VkExternalMemoryHandleTypeFlagBits handleType;
    void* handle;
    const wchar_t* name;
  };
  constexpr VkStructureType kImportWin32SType = static_cast<VkStructureType>(1000073000);
  VkImportMemoryWin32HandleInfoCompat import_win32{};
  import_win32.sType = kImportWin32SType;
  import_win32.pNext = &dedicated;
  import_win32.handleType = handle_type;
  import_win32.handle = box->win32_nt_handle;
  import_win32.name = nullptr;
  if (box->allocation_size > alloc_info.allocationSize) {
    alloc_info.allocationSize = box->allocation_size;
  }
  alloc_info.pNext = &import_win32;
  if (vkAllocateMemory(device, &alloc_info, nullptr, &storage->planes[0].memory) != VK_SUCCESS) {
    return core::ErrorCode::unsupported_format;
  }
#elif defined(__linux__)
  // Vulkan 规范规定 vkAllocateMemory 成功导入 fd 后接管所有权，因此必须先 dup 副本。
  const int dup_fd = ::dup(box->object_fds[0]);
  if (dup_fd < 0) {
    return core::ErrorCode::unsupported_format;
  }
  VkImportMemoryFdInfoKHR import_fd{};
  import_fd.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
  import_fd.pNext = &dedicated;
  import_fd.handleType = handle_type;
  import_fd.fd = dup_fd;
  if (box->object_sizes[0] > alloc_info.allocationSize) {
    alloc_info.allocationSize = box->object_sizes[0];
  }
  alloc_info.pNext = &import_fd;
  if (vkAllocateMemory(device, &alloc_info, nullptr, &storage->planes[0].memory) != VK_SUCCESS) {
    ::close(dup_fd);
    return core::ErrorCode::unsupported_format;
  }
#endif

  if (vkBindImageMemory(device, storage->planes[0].image, storage->planes[0].memory, 0) !=
      VK_SUCCESS) {
    return core::ErrorCode::unsupported_format;
  }

  VkImageViewCreateInfo y_view{};
  y_view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  y_view.image = storage->planes[0].image;
  y_view.viewType = VK_IMAGE_VIEW_TYPE_2D;
  y_view.format = y_view_fmt;
  y_view.subresourceRange.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
  y_view.subresourceRange.baseMipLevel = 0;
  y_view.subresourceRange.levelCount = 1;
  y_view.subresourceRange.baseArrayLayer = 0;
  y_view.subresourceRange.layerCount = 1;
  if (vkCreateImageView(device, &y_view, nullptr, &storage->planes[0].view) != VK_SUCCESS) {
    return core::ErrorCode::unsupported_format;
  }

  VkImageViewCreateInfo uv_view{};
  uv_view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  uv_view.image = storage->planes[0].image;
  uv_view.viewType = VK_IMAGE_VIEW_TYPE_2D;
  uv_view.format = uv_view_fmt;
  uv_view.subresourceRange.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
  uv_view.subresourceRange.baseMipLevel = 0;
  uv_view.subresourceRange.levelCount = 1;
  uv_view.subresourceRange.baseArrayLayer = 0;
  uv_view.subresourceRange.layerCount = 1;
  if (vkCreateImageView(device, &uv_view, nullptr, &storage->planes[1].view) != VK_SUCCESS) {
    return core::ErrorCode::unsupported_format;
  }

  storage->planes[0].format = y_view_fmt;
  storage->planes[0].width = external.width;
  storage->planes[0].height = external.height;
  storage->planes[0].layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  storage->planes[1].format = uv_view_fmt;
  storage->planes[1].width = (external.width + 1U) / 2U;
  storage->planes[1].height = (external.height + 1U) / 2U;
  storage->planes[1].layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  storage->plane_count = 2;

  // 在图形队列上做一次 UNDEFINED -> SHADER_READ_ONLY_OPTIMAL 布局转换。
  std::uint64_t seq = 0;
  {
    std::lock_guard<std::mutex> qlock(queue_mutex);
    UploadSlot* slot = acquire_upload_slot_locked(4096);
    if (slot == nullptr || vkResetFences(device, 1, &slot->fence) != VK_SUCCESS ||
        vkResetCommandBuffer(slot->cmd, 0) != VK_SUCCESS) {
      return core::ErrorCode::render_failed;
    }
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(slot->cmd, &bi) != VK_SUCCESS) {
      return core::ErrorCode::render_failed;
    }
    vk_cmd_transition_image(slot->cmd, storage->planes[0].image, VK_IMAGE_LAYOUT_UNDEFINED,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, VK_ACCESS_SHADER_READ_BIT);
    if (vkEndCommandBuffer(slot->cmd) != VK_SUCCESS) {
      return core::ErrorCode::render_failed;
    }
    const std::uint64_t wait_seq = last_timeline_seq_locked();
    seq = next_timeline_seq_locked();
    if (!submit_locked(slot->cmd, slot->fence, wait_seq, seq)) {
      return core::ErrorCode::render_failed;
    }
    static_cast<void>(vkWaitForFences(device, 1, &slot->fence, VK_TRUE, 2'000'000'000ULL));
  }

  storage->completion_fence = seq;
  core::FrameRef frame(std::move(handle));
  frame.set_sync(core::FrameSync{seq});
  return hal::ImportedTexture{std::move(frame), seq};
#endif
}

core::Expected<hal::ImportedTexture> VulkanGpuContext::import_texture(
    const hal::ExternalTexture& external) {
  if (!valid()) {
    return core::ErrorCode::not_ready;
  }
  if (external.native_handle == nullptr || external.width == 0 || external.height == 0) {
    return core::ErrorCode::invalid_argument;
  }
  if (external.kind == hal::TextureKind::platform_buffer) {
    return impl_->import_external_platform_buffer(external);
  }
  if (external.kind != hal::TextureKind::cpu_buffer) {
    return core::ErrorCode::unsupported_format;
  }
  if (!is_planar_yuv_format(external.format) &&
      external.format != hal::PixelFormat::bgra8 && external.format != hal::PixelFormat::rgba8) {
    return core::ErrorCode::unsupported_format;
  }

  const hal::TextureDescriptor desc{hal::TextureKind::native_texture, external.format,
                                    external.width, external.height};
  core::BufferHandle handle = texture_pool(desc).acquire();
  if (!handle.valid()) {
    return core::ErrorCode::render_failed;
  }

  auto* storage = hal::texture_storage_cast<VulkanTextureStorage>(handle.data());
  if (storage == nullptr || storage->plane_count == 0) {
    return core::ErrorCode::render_failed;
  }

  storage->color = external.color;
  storage->kind = hal::TextureKind::native_texture;
  storage->native_texture = storage;
  core::FrameRef frame(std::move(handle));

  std::uint64_t upload_seq = 0;
  {
    std::lock_guard<std::mutex> qlock(impl_->queue_mutex);
    if (!impl_->upload_planes_locked(*storage, frame,
                                     static_cast<const std::uint8_t*>(external.native_handle),
                                     external.format, external.width, external.height,
                                     &upload_seq)) {
      return core::ErrorCode::render_failed;
    }
  }

  storage->completion_fence = upload_seq;
  frame.set_sync(core::FrameSync{upload_seq});
  return hal::ImportedTexture{std::move(frame), upload_seq};
}

bool VulkanGpuContext::Impl::ensure_readback_slot(ReadbackSlot& slot,
                                                  VkDeviceSize required_bytes) noexcept {
  if (slot.cmd_pool == VK_NULL_HANDLE) {
    VkCommandPoolCreateInfo pool_info{};
    pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool_info.queueFamilyIndex = graphics_queue_family;
    if (vkCreateCommandPool(device, &pool_info, nullptr, &slot.cmd_pool) != VK_SUCCESS) {
      return false;
    }
    VkCommandBufferAllocateInfo alloc_info{};
    alloc_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    alloc_info.commandPool = slot.cmd_pool;
    alloc_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc_info.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(device, &alloc_info, &slot.cmd) != VK_SUCCESS) {
      return false;
    }
    VkFenceCreateInfo fence_info{};
    fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (vkCreateFence(device, &fence_info, nullptr, &slot.fence) != VK_SUCCESS) {
      return false;
    }
  }
  if (slot.buffer != VK_NULL_HANDLE && slot.capacity >= required_bytes) {
    return true;
  }
  if (slot.mapped != nullptr && slot.memory != VK_NULL_HANDLE) {
    vkUnmapMemory(device, slot.memory);
    slot.mapped = nullptr;
  }
  if (slot.buffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(device, slot.buffer, nullptr);
    slot.buffer = VK_NULL_HANDLE;
  }
  if (slot.memory != VK_NULL_HANDLE) {
    vkFreeMemory(device, slot.memory, nullptr);
    slot.memory = VK_NULL_HANDLE;
  }
  slot.capacity = 0;

  const VkDeviceSize alloc_size = std::max<VkDeviceSize>(required_bytes, 4U * 1024U * 1024U);
  if (!create_buffer(alloc_size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                     slot.buffer, slot.memory)) {
    return false;
  }
  if (vkMapMemory(device, slot.memory, 0, alloc_size, 0, &slot.mapped) != VK_SUCCESS) {
    vkDestroyBuffer(device, slot.buffer, nullptr);
    vkFreeMemory(device, slot.memory, nullptr);
    slot.buffer = VK_NULL_HANDLE;
    slot.memory = VK_NULL_HANDLE;
    return false;
  }
  slot.capacity = alloc_size;
  return true;
}

core::Status VulkanGpuContext::Impl::readback_native(const core::FrameRef& frame,
                                                     const hal::ReadbackTarget& target) noexcept {
  if (device == VK_NULL_HANDLE || graphics_queue == VK_NULL_HANDLE) {
    return core::ErrorCode::render_failed;
  }
  const auto* storage = hal::texture_storage_cast<VulkanTextureStorage>(frame.payload());
  if (storage == nullptr || storage->plane_count == 0 ||
      storage->planes[0].image == VK_NULL_HANDLE || storage->width != target.width ||
      storage->height != target.height) {
    return core::ErrorCode::invalid_argument;
  }
  const bool src_supported =
      (storage->format == hal::PixelFormat::bgra8 || storage->format == hal::PixelFormat::rgba8 ||
       storage->format == hal::PixelFormat::rgba16f);
  const bool dst_supported =
      (target.format == hal::PixelFormat::bgra8 || target.format == hal::PixelFormat::rgba8 ||
       target.format == hal::PixelFormat::nv12 || target.format == hal::PixelFormat::p010);
  if (!src_supported || !dst_supported) {
    return core::ErrorCode::unsupported_format;
  }
  if ((target.format == hal::PixelFormat::nv12 || target.format == hal::PixelFormat::p010) &&
      target.uv_data == nullptr) {
    return core::ErrorCode::invalid_argument;
  }

  const std::size_t src_bpp = (storage->format == hal::PixelFormat::rgba16f) ? 8U : 4U;
  const std::size_t src_row_bytes = static_cast<std::size_t>(target.width) * src_bpp;
  const std::size_t dst_row_bytes =
      (target.format == hal::PixelFormat::nv12)
          ? static_cast<std::size_t>(target.width)
          : (target.format == hal::PixelFormat::p010 ? static_cast<std::size_t>(target.width) * 2U
                                                     : static_cast<std::size_t>(target.width) * 4U);
  const std::size_t dst_stride = target.stride == 0 ? dst_row_bytes : target.stride;
  if (dst_stride < dst_row_bytes) {
    return core::ErrorCode::invalid_argument;
  }
  const VkDeviceSize total_bytes = static_cast<VkDeviceSize>(src_row_bytes) * target.height;

  std::lock_guard<std::mutex> rlock(readback_mutex);
  if (readback_slots.empty()) {
    readback_slots.resize(2);
  }
  ReadbackSlot& slot = readback_slots[readback_cursor];
  readback_cursor = (readback_cursor + 1U) % readback_slots.size();
  if (!ensure_readback_slot(slot, total_bytes)) {
    return core::ErrorCode::render_failed;
  }

  if (vkResetFences(device, 1, &slot.fence) != VK_SUCCESS ||
      vkResetCommandBuffer(slot.cmd, 0) != VK_SUCCESS) {
    return core::ErrorCode::render_failed;
  }

  VkCommandBufferBeginInfo bi{};
  bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (vkBeginCommandBuffer(slot.cmd, &bi) != VK_SUCCESS) {
    return core::ErrorCode::render_failed;
  }

  // 合成/色转 RenderPass 的 finalLayout 恒为 SHADER_READ_ONLY_OPTIMAL；
  // 同命令缓冲内做 SHADER_READ_ONLY -> TRANSFER_SRC -> SHADER_READ_ONLY 闭环还原，不改写 plane.layout。
  VkImage src_image = storage->planes[0].image;
  vk_cmd_transition_image(slot.cmd, src_image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                              VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
                          VK_ACCESS_TRANSFER_READ_BIT);

  VkBufferImageCopy region{};
  region.bufferOffset = 0;
  region.bufferRowLength = 0;
  region.bufferImageHeight = 0;
  region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  region.imageSubresource.mipLevel = 0;
  region.imageSubresource.baseArrayLayer = 0;
  region.imageSubresource.layerCount = 1;
  region.imageExtent = {target.width, target.height, 1};
  vkCmdCopyImageToBuffer(slot.cmd, src_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, slot.buffer, 1,
                         &region);

  vk_cmd_transition_image(slot.cmd, src_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                              VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                          VK_ACCESS_TRANSFER_READ_BIT,
                          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);

  if (vkEndCommandBuffer(slot.cmd) != VK_SUCCESS) {
    return core::ErrorCode::render_failed;
  }

  // 仅在 vkQueueSubmit 瞬间短持 queue_mutex，在锁外等待 Fence 避免阻塞渲染提交。
  const std::uint64_t wait_seq = frame.sync().seq;
  VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
  VkTimelineSemaphoreSubmitInfo timeline_submit{};
  timeline_submit.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
  VkSubmitInfo submit{};
  submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  submit.commandBufferCount = 1;
  submit.pCommandBuffers = &slot.cmd;
  if (timeline_sem != VK_NULL_HANDLE && wait_seq > 0) {
    timeline_submit.waitSemaphoreValueCount = 1;
    timeline_submit.pWaitSemaphoreValues = &wait_seq;
    submit.pNext = &timeline_submit;
    submit.waitSemaphoreCount = 1;
    submit.pWaitSemaphores = &timeline_sem;
    submit.pWaitDstStageMask = &wait_stage;
  }

  VkResult submit_res = VK_SUCCESS;
  {
    std::lock_guard<std::mutex> qlock(queue_mutex);
    submit_res = vkQueueSubmit(graphics_queue, 1, &submit, slot.fence);
  }
  if (submit_res != VK_SUCCESS) {
    return core::ErrorCode::render_failed;
  }

  constexpr std::uint64_t kReadbackTimeoutNs = 2'000'000'000ULL;
  if (vkWaitForFences(device, 1, &slot.fence, VK_TRUE, kReadbackTimeoutNs) != VK_SUCCESS) {
    return core::ErrorCode::render_failed;
  }

  const auto* src = static_cast<const std::uint8_t*>(slot.mapped);
  const auto f16_to_f32 = [](std::uint16_t h) noexcept -> float {
    const std::uint32_t sign = static_cast<std::uint32_t>(h & 0x8000U) << 16U;
    const std::uint32_t exp = (h >> 10U) & 0x1FU;
    const std::uint32_t mant = h & 0x03FFU;
    std::uint32_t bits = 0;
    if (exp == 0) {
      if (mant != 0) {
        float v = static_cast<float>(mant) / 1024.0F * (1.0F / 16384.0F);
        return (sign != 0U) ? -v : v;
      }
      bits = sign;
    } else if (exp == 31U) {
      bits = sign | 0x7F800000U | (mant << 13U);
    } else {
      bits = sign | ((exp + 112U) << 23U) | (mant << 13U);
    }
    float out = 0.0F;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
  };

  if (storage->format == hal::PixelFormat::rgba16f || target.format == hal::PixelFormat::nv12 ||
      target.format == hal::PixelFormat::p010) {
    const std::uint32_t src_tf =
        (storage->format == hal::PixelFormat::rgba16f &&
         (storage->color.transfer == hal::TransferFunction::linear ||
          storage->color.transfer == hal::TransferFunction::unspecified))
            ? core::color_math::kTransferLinear
            : core::color_math::transfer_code(storage->color.transfer);
    const std::uint32_t dst_tf = core::color_math::transfer_code(
        target.output_color.transfer == hal::TransferFunction::unspecified
            ? hal::TransferFunction::sdr
            : target.output_color.transfer);
    const hal::ColorPrimaries sp = core::color_math::effective_primaries(storage->color.primaries);
    const hal::ColorPrimaries dp =
        core::color_math::effective_primaries(target.output_color.primaries);
    const bool apply_gamut = (sp != dp);
    const core::color_math::Mat3 gm =
        apply_gamut ? core::color_math::gamut_matrix(sp, dp) : core::color_math::Mat3{};
    const bool src_is_f16 = (storage->format == hal::PixelFormat::rgba16f);
    const bool src_is_bgra = (storage->format == hal::PixelFormat::bgra8);
    const bool need_color =
        (src_tf == core::color_math::kTransferLinear) || apply_gamut || (src_tf != dst_tf);

    const auto fetch_encoded_rgb = [&](std::uint32_t x, std::uint32_t y, float& r, float& g,
                                       float& b, float& a) noexcept {
      if (src_is_f16) {
        const auto* px = reinterpret_cast<const std::uint16_t*>(
            src + (static_cast<std::size_t>(y) * target.width + x) * 8U);
        r = std::max(f16_to_f32(px[0]), 0.0F);
        g = std::max(f16_to_f32(px[1]), 0.0F);
        b = std::max(f16_to_f32(px[2]), 0.0F);
        a = std::clamp(f16_to_f32(px[3]), 0.0F, 1.0F);
      } else {
        const std::uint8_t* px = src + (static_cast<std::size_t>(y) * target.width + x) * 4U;
        r = static_cast<float>(src_is_bgra ? px[2] : px[0]) / 255.0F;
        g = static_cast<float>(px[1]) / 255.0F;
        b = static_cast<float>(src_is_bgra ? px[0] : px[2]) / 255.0F;
        a = static_cast<float>(px[3]) / 255.0F;
      }
      if (!need_color) {
        r = std::clamp(r, 0.0F, 1.0F);
        g = std::clamp(g, 0.0F, 1.0F);
        b = std::clamp(b, 0.0F, 1.0F);
        return;
      }
      if (src_tf != core::color_math::kTransferLinear) {
        r = core::color_math::to_linear(r, src_tf);
        g = core::color_math::to_linear(g, src_tf);
        b = core::color_math::to_linear(b, src_tf);
      }
      if (apply_gamut) {
        const float nr = gm.m[0][0] * r + gm.m[0][1] * g + gm.m[0][2] * b;
        const float ng = gm.m[1][0] * r + gm.m[1][1] * g + gm.m[1][2] * b;
        const float nb = gm.m[2][0] * r + gm.m[2][1] * g + gm.m[2][2] * b;
        r = std::max(nr, 0.0F);
        g = std::max(ng, 0.0F);
        b = std::max(nb, 0.0F);
      }
      const auto enc = core::color_math::linear_to_encoded_rgb(r, g, b, dst_tf);
      r = enc[0];
      g = enc[1];
      b = enc[2];
    };

    if (target.format == hal::PixelFormat::nv12 || target.format == hal::PixelFormat::p010) {
      const bool is_p010 = (target.format == hal::PixelFormat::p010);
      const std::uint32_t cw = (target.width + 1U) / 2U;
      const std::uint32_t ch = (target.height + 1U) / 2U;
      const std::size_t uv_row_bytes = static_cast<std::size_t>(cw) * (is_p010 ? 4U : 2U);
      const std::size_t uv_dst_stride = target.uv_stride == 0 ? uv_row_bytes : target.uv_stride;
      if (uv_dst_stride < uv_row_bytes) {
        return core::ErrorCode::invalid_argument;
      }
      const hal::MatrixCoefficients out_mat =
          (target.output_color.matrix == hal::MatrixCoefficients::identity ||
           target.output_color.matrix == hal::MatrixCoefficients::unspecified)
              ? (dp == hal::ColorPrimaries::bt2020 ? hal::MatrixCoefficients::bt2020_ncl
                                                   : hal::MatrixCoefficients::bt709)
              : target.output_color.matrix;
      const hal::ColorRange out_range = target.output_color.range == hal::ColorRange::unspecified
                                            ? hal::ColorRange::limited
                                            : target.output_color.range;
      const core::color_math::RgbToYuvCoeffs r2y =
          core::color_math::rgb_to_yuv_coeffs(out_mat, out_range, is_p010);
      for (std::uint32_t cy = 0; cy < ch; ++cy) {
        const std::uint32_t y0 = cy * 2U;
        const std::uint32_t y1 = std::min(y0 + 1U, target.height - 1U);
        std::uint8_t* uv_row = target.uv_data + static_cast<std::size_t>(cy) * uv_dst_stride;
        for (std::uint32_t cx = 0; cx < cw; ++cx) {
          const std::uint32_t x0 = cx * 2U;
          const std::uint32_t x1 = std::min(x0 + 1U, target.width - 1U);
          float r00 = 0, g00 = 0, b00 = 0, a00 = 0;
          float r10 = 0, g10 = 0, b10 = 0, a10 = 0;
          float r01 = 0, g01 = 0, b01 = 0, a01 = 0;
          float r11 = 0, g11 = 0, b11 = 0, a11 = 0;
          fetch_encoded_rgb(x0, y0, r00, g00, b00, a00);
          fetch_encoded_rgb(x1, y0, r10, g10, b10, a10);
          fetch_encoded_rgb(x0, y1, r01, g01, b01, a01);
          fetch_encoded_rgb(x1, y1, r11, g11, b11, a11);
          if (is_p010) {
            auto to_y10 = [&](float r, float g, float b) noexcept -> std::uint16_t {
              const float v = r2y.y_offset + r2y.y_scale * (r2y.kr * r + r2y.kg * g + r2y.kb * b);
              const auto q10 = static_cast<std::uint16_t>(
                  std::clamp(std::lround(v * 1023.0F), 0L, 1023L));
              return static_cast<std::uint16_t>(q10 << 6U);
            };
            auto* y0_row = reinterpret_cast<std::uint16_t*>(
                target.data + static_cast<std::size_t>(y0) * dst_stride);
            y0_row[x0] = to_y10(r00, g00, b00);
            if (x0 + 1U < target.width) {
              y0_row[x0 + 1U] = to_y10(r10, g10, b10);
            }
            if (y0 + 1U < target.height) {
              auto* y1_row = reinterpret_cast<std::uint16_t*>(
                  target.data + static_cast<std::size_t>(y0 + 1U) * dst_stride);
              y1_row[x0] = to_y10(r01, g01, b01);
              if (x0 + 1U < target.width) {
                y1_row[x0 + 1U] = to_y10(r11, g11, b11);
              }
            }
            const float ar = 0.25F * (r00 + r10 + r01 + r11);
            const float ag = 0.25F * (g00 + g10 + g01 + g11);
            const float ab = 0.25F * (b00 + b10 + b01 + b11);
            const float luma = r2y.kr * ar + r2y.kg * ag + r2y.kb * ab;
            const float cb = r2y.uv_offset + r2y.uv_scale * ((ab - luma) / (2.0F * (1.0F - r2y.kb)));
            const float cr = r2y.uv_offset + r2y.uv_scale * ((ar - luma) / (2.0F * (1.0F - r2y.kr)));
            auto* uv16 = reinterpret_cast<std::uint16_t*>(uv_row);
            uv16[cx * 2U + 0] = static_cast<std::uint16_t>(
                std::clamp(std::lround(cb * 1023.0F), 0L, 1023L) << 6U);
            uv16[cx * 2U + 1] = static_cast<std::uint16_t>(
                std::clamp(std::lround(cr * 1023.0F), 0L, 1023L) << 6U);
          } else {
            auto to_y = [&](float r, float g, float b) noexcept -> std::uint8_t {
              const float v = r2y.y_offset + r2y.y_scale * (r2y.kr * r + r2y.kg * g + r2y.kb * b);
              return static_cast<std::uint8_t>(std::clamp(std::lround(v * 255.0F), 0L, 255L));
            };
            target.data[static_cast<std::size_t>(y0) * dst_stride + x0] = to_y(r00, g00, b00);
            if (x0 + 1U < target.width) {
              target.data[static_cast<std::size_t>(y0) * dst_stride + (x0 + 1U)] =
                  to_y(r10, g10, b10);
            }
            if (y0 + 1U < target.height) {
              target.data[static_cast<std::size_t>(y0 + 1U) * dst_stride + x0] =
                  to_y(r01, g01, b01);
              if (x0 + 1U < target.width) {
                target.data[static_cast<std::size_t>(y0 + 1U) * dst_stride + (x0 + 1U)] =
                    to_y(r11, g11, b11);
              }
            }
            const float ar = 0.25F * (r00 + r10 + r01 + r11);
            const float ag = 0.25F * (g00 + g10 + g01 + g11);
            const float ab = 0.25F * (b00 + b10 + b01 + b11);
            const float luma = r2y.kr * ar + r2y.kg * ag + r2y.kb * ab;
            const float cb = r2y.uv_offset + r2y.uv_scale * ((ab - luma) / (2.0F * (1.0F - r2y.kb)));
            const float cr = r2y.uv_offset + r2y.uv_scale * ((ar - luma) / (2.0F * (1.0F - r2y.kr)));
            uv_row[cx * 2U + 0] =
                static_cast<std::uint8_t>(std::clamp(std::lround(cb * 255.0F), 0L, 255L));
            uv_row[cx * 2U + 1] =
                static_cast<std::uint8_t>(std::clamp(std::lround(cr * 255.0F), 0L, 255L));
          }
        }
      }
      return {};
    }

    const bool dst_is_bgra = (target.format == hal::PixelFormat::bgra8);
    for (std::uint32_t y = 0; y < target.height; ++y) {
      std::uint8_t* dst_row = target.data + static_cast<std::size_t>(y) * dst_stride;
      for (std::uint32_t x = 0; x < target.width; ++x) {
        float r = 0, g = 0, b = 0, a = 0;
        fetch_encoded_rgb(x, y, r, g, b, a);
        const auto ru = static_cast<std::uint8_t>(std::clamp(std::lround(r * 255.0F), 0L, 255L));
        const auto gu = static_cast<std::uint8_t>(std::clamp(std::lround(g * 255.0F), 0L, 255L));
        const auto bu = static_cast<std::uint8_t>(std::clamp(std::lround(b * 255.0F), 0L, 255L));
        const auto au = static_cast<std::uint8_t>(std::clamp(std::lround(a * 255.0F), 0L, 255L));
        dst_row[x * 4U + 0] = dst_is_bgra ? bu : ru;
        dst_row[x * 4U + 1] = gu;
        dst_row[x * 4U + 2] = dst_is_bgra ? ru : bu;
        dst_row[x * 4U + 3] = au;
      }
    }
    return {};
  }

  const bool swap_rb = (storage->format != target.format);
  if (!swap_rb && dst_stride == dst_row_bytes) {
    std::memcpy(target.data, src, static_cast<std::size_t>(total_bytes));
    return {};
  }
  for (std::uint32_t y = 0; y < target.height; ++y) {
    const std::uint8_t* src_row = src + static_cast<std::size_t>(y) * src_row_bytes;
    std::uint8_t* dst_row = target.data + static_cast<std::size_t>(y) * dst_stride;
    if (!swap_rb) {
      std::memcpy(dst_row, src_row, dst_row_bytes);
    } else {
      for (std::uint32_t x = 0; x < target.width; ++x) {
        dst_row[x * 4U + 0] = src_row[x * 4U + 2];
        dst_row[x * 4U + 1] = src_row[x * 4U + 1];
        dst_row[x * 4U + 2] = src_row[x * 4U + 0];
        dst_row[x * 4U + 3] = src_row[x * 4U + 3];
      }
    }
  }
  return {};
}

bool VulkanGpuContext::wait_cpu(core::FrameSync sync) {
  if (impl_ == nullptr) {
    return true;
  }
  return impl_->wait_timeline(sync.seq);
}

core::Status VulkanGpuContext::readback(const core::FrameRef& frame,
                                        const hal::ReadbackTarget& target) {
  if (!frame.valid() || target.data == nullptr || target.width == 0 || target.height == 0) {
    return core::ErrorCode::invalid_argument;
  }
  const auto* tex = frame.as<hal::GpuTexture>();
  if (tex == nullptr) {
    return core::ErrorCode::invalid_argument;
  }
  if (tex->kind == hal::TextureKind::cpu_buffer) {
    return hal::IGpuContext::readback(frame, target);
  }
  if (tex->kind != hal::TextureKind::native_texture || impl_ == nullptr) {
    return core::ErrorCode::unsupported_format;
  }
  return impl_->readback_native(frame, target);
}

void VulkanGpuContext::clear_pools() noexcept { impl_->clear_pools(); }

void* VulkanGpuContext::native_instance() const noexcept {
  return reinterpret_cast<void*>(impl_->instance);
}

void* VulkanGpuContext::native_physical_device() const noexcept {
  return reinterpret_cast<void*>(impl_->physical_device);
}

void* VulkanGpuContext::native_device() const noexcept {
  return reinterpret_cast<void*>(impl_->device);
}

std::uint32_t VulkanGpuContext::graphics_queue_family() const noexcept {
  return impl_->graphics_queue_family;
}

}  // namespace yacut::platform::vulkan
