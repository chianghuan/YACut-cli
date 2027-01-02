// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/pixel_pack_utils.hpp"
#include "yacut/platform/vulkan/vulkan_gpu_context.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "yacut/platform/vulkan/vulkan_internal.hpp"

namespace yacut::platform::vulkan {
namespace {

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
  if (instance_api_version < VK_API_VERSION_1_2 || props.apiVersion < VK_API_VERSION_1_2 ||
      vkGetPhysicalDeviceFeatures2 == nullptr) {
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

std::mutex& lost_devices_mutex() noexcept {
  static std::mutex m;
  return m;
}

std::vector<VkDevice>& lost_devices_list() noexcept {
  static std::vector<VkDevice> lost;
  return lost;
}

void note_device_lost(VkDevice dev) {
  if (dev == VK_NULL_HANDLE) {
    return;
  }
  std::lock_guard<std::mutex> lock(lost_devices_mutex());
  auto& lost = lost_devices_list();
  if (std::find(lost.begin(), lost.end(), dev) == lost.end()) {
    lost.push_back(dev);
  }
}

bool is_device_lost_handle(VkDevice dev) {
  if (dev == VK_NULL_HANDLE) {
    return false;
  }
  std::lock_guard<std::mutex> lock(lost_devices_mutex());
  const auto& lost = lost_devices_list();
  return std::find(lost.begin(), lost.end(), dev) != lost.end();
}

void forget_device_handle(VkDevice dev) {
  if (dev == VK_NULL_HANDLE) {
    return;
  }
  std::lock_guard<std::mutex> lock(lost_devices_mutex());
  auto& lost = lost_devices_list();
  lost.erase(std::remove(lost.begin(), lost.end(), dev), lost.end());
}

}  // namespace

VulkanGpuContext::Impl::Impl(VulkanContextOptions opts)
    : gpu_pool(1, "yacut-vk-gpu"),
      strand(gpu_pool),
      external_export_allocator(std::move(opts.external_export_allocator)) {
  if (init_instance_and_device(opts)) {
    watcher_thread = std::thread([this] { watcher_loop(); });
  }
}

VulkanGpuContext::Impl::~Impl() {
  try {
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
      if (vkDeviceWaitIdle != nullptr) {
        vkDeviceWaitIdle(device);
      }
      for (ReadbackSlot& slot : readback_slots) {
        if (slot.ubo_mapped != nullptr && slot.ubo_memory != VK_NULL_HANDLE) {
          vkUnmapMemory(device, slot.ubo_memory);
          slot.ubo_mapped = nullptr;
        }
        if (slot.ubo_buffer != VK_NULL_HANDLE) {
          vkDestroyBuffer(device, slot.ubo_buffer, nullptr);
          slot.ubo_buffer = VK_NULL_HANDLE;
        }
        if (slot.ubo_memory != VK_NULL_HANDLE) {
          vkFreeMemory(device, slot.ubo_memory, nullptr);
          slot.ubo_memory = VK_NULL_HANDLE;
        }
        if (slot.device_buffer != VK_NULL_HANDLE) {
          vkDestroyBuffer(device, slot.device_buffer, nullptr);
          slot.device_buffer = VK_NULL_HANDLE;
        }
        if (slot.device_memory != VK_NULL_HANDLE) {
          vkFreeMemory(device, slot.device_memory, nullptr);
          slot.device_memory = VK_NULL_HANDLE;
        }
        if (slot.desc_pool != VK_NULL_HANDLE) {
          vkDestroyDescriptorPool(device, slot.desc_pool, nullptr);
          slot.desc_pool = VK_NULL_HANDLE;
          slot.desc_set = VK_NULL_HANDLE;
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
      destroy_readback_compute_resources();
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
    forget_device_handle(device);
    device = VK_NULL_HANDLE;
    instance = VK_NULL_HANDLE;
    device_holder.reset();
  } catch (...) {
    device = VK_NULL_HANDLE;
    instance = VK_NULL_HANDLE;
    device_holder.reset();
  }
}

bool VulkanGpuContext::Impl::init_instance_and_device(const VulkanContextOptions& opts) {
  if (!load_vulkan_global_functions()) {
    return false;
  }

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
  auto push_unique_inst_ext = [&](const char* name) {
    for (const char* existing : enabled_inst_exts) {
      if (std::strcmp(existing, name) == 0) {
        return;
      }
    }
    enabled_inst_exts.push_back(name);
  };
  bool has_surface_ext = false;
  for (const std::string& req : opts.required_instance_extensions) {
    if (!has_extension(avail_exts, req.c_str())) {
      return false;
    }
    push_unique_inst_ext(req.c_str());
    if (req == "VK_KHR_surface") {
      has_surface_ext = true;
    }
  }
  for (const std::string& opt : opts.optional_instance_extensions) {
    if (has_extension(avail_exts, opt.c_str())) {
      push_unique_inst_ext(opt.c_str());
      if (opt == "VK_KHR_surface") {
        has_surface_ext = true;
      } else if (opt == "VK_EXT_swapchain_colorspace") {
        has_swapchain_colorspace = true;
      }
    }
  }
#if defined(__ANDROID__)
  // Android 启用 SwapChain 时自动按需协商 VK_KHR_surface 与 VK_KHR_android_surface，
  // 允许从 ANativeWindow 创建零回读呈现表面。
  if (opts.enable_swapchain) {
    if (has_extension(avail_exts, "VK_KHR_surface")) {
      push_unique_inst_ext("VK_KHR_surface");
      has_surface_ext = true;
    }
    if (has_surface_ext && has_extension(avail_exts, "VK_KHR_android_surface")) {
      push_unique_inst_ext("VK_KHR_android_surface");
    }
  }
#elif defined(__OHOS__)
  // OHOS 启用 SwapChain 时自动按需协商 VK_KHR_surface 与 VK_OHOS_surface，
  // 允许从 OHNativeWindow 创建零回读呈现表面。
  if (opts.enable_swapchain) {
    if (has_extension(avail_exts, "VK_KHR_surface")) {
      push_unique_inst_ext("VK_KHR_surface");
      has_surface_ext = true;
    }
    if (has_surface_ext && has_extension(avail_exts, "VK_OHOS_surface")) {
      push_unique_inst_ext("VK_OHOS_surface");
    }
  }
#endif
  // 启用 SwapChain 时自动按需开启 VK_EXT_swapchain_colorspace，以支持 HDR10 / scRGB 直通上屏。
  if (opts.enable_swapchain && has_surface_ext && !has_swapchain_colorspace &&
      has_extension(avail_exts, "VK_EXT_swapchain_colorspace")) {
    push_unique_inst_ext("VK_EXT_swapchain_colorspace");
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
  if (!load_vulkan_instance_functions(instance)) {
    if (vkDestroyInstance != nullptr) {
      vkDestroyInstance(instance, nullptr);
    }
    instance = VK_NULL_HANDLE;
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
  bool best_has_compute = false;
  VkDeviceSize best_min_ssbo_align = 256;
  VkDeviceSize best_min_ubo_align = 256;

  for (VkPhysicalDevice candidate : devices) {
    std::uint32_t qf_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(candidate, &qf_count, nullptr);
    if (qf_count == 0) {
      continue;
    }
    std::vector<VkQueueFamilyProperties> qfs(qf_count);
    vkGetPhysicalDeviceQueueFamilyProperties(candidate, &qf_count, qfs.data());

    std::uint32_t gfx_idx = UINT32_MAX;
    bool gfx_has_compute = false;
    const VkQueueFlags kGfxAndCompute =
        static_cast<VkQueueFlags>(VK_QUEUE_GRAPHICS_BIT) |
        static_cast<VkQueueFlags>(VK_QUEUE_COMPUTE_BIT);
    for (std::uint32_t i = 0; i < qf_count; ++i) {
      if ((qfs[i].queueFlags & kGfxAndCompute) == kGfxAndCompute) {
        gfx_idx = i;
        gfx_has_compute = true;
        break;
      }
    }
    if (gfx_idx == UINT32_MAX) {
      for (std::uint32_t i = 0; i < qf_count; ++i) {
        if ((qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0) {
          gfx_idx = i;
          gfx_has_compute = (qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0;
          break;
        }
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
#elif defined(__linux__) && !defined(__ANDROID__) && !defined(__OHOS__)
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
      best_has_compute = gfx_has_compute;
      best_min_ssbo_align = std::max<VkDeviceSize>(
          props.limits.minStorageBufferOffsetAlignment, 16U);
      best_min_ubo_align = std::max<VkDeviceSize>(
          props.limits.minUniformBufferOffsetAlignment, 16U);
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
  has_compute = best_has_compute;
  min_ssbo_align = best_min_ssbo_align;
  min_ubo_align = best_min_ubo_align;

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
  if (!load_vulkan_device_functions(device)) {
    return false;
  }
  if (has_timeline && vkWaitSemaphores == nullptr) {
    has_timeline = false;
  }
  if (has_swapchain &&
      (vkCreateSwapchainKHR == nullptr || vkDestroySwapchainKHR == nullptr ||
       vkGetSwapchainImagesKHR == nullptr || vkAcquireNextImageKHR == nullptr ||
       vkQueuePresentKHR == nullptr ||
       vkGetPhysicalDeviceSurfaceCapabilitiesKHR == nullptr ||
       vkGetPhysicalDeviceSurfaceFormatsKHR == nullptr ||
       vkGetPhysicalDeviceSurfacePresentModesKHR == nullptr ||
       vkGetPhysicalDeviceSurfaceSupportKHR == nullptr)) {
    has_swapchain = false;
  }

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
  try {
    if (is_device_lost_handle(device)) {
      if (signal_seq > 0 && signal_seq == timeline_value) {
        --timeline_value;
      }
      return false;
    }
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
    const VkResult submit_res = vkQueueSubmit(graphics_queue, 1, &submit, fence);
    if (submit_res == VK_ERROR_DEVICE_LOST) {
      note_device_lost(device);
    }
    const bool submitted = (submit_res == VK_SUCCESS);
    if (!submitted && signal_seq > 0 && signal_seq == timeline_value) {
      --timeline_value;
    }
    return submitted;
  } catch (...) {
    if (signal_seq > 0 && signal_seq == timeline_value) {
      --timeline_value;
    }
    return false;
  }
}

bool VulkanGpuContext::Impl::wait_timeline(std::uint64_t seq) noexcept {
  try {
    if (seq == 0 || timeline_sem == VK_NULL_HANDLE || device == VK_NULL_HANDLE) {
      return true;
    }
    if (is_device_lost_handle(device)) {
      return false;
    }
    constexpr std::uint64_t kWaitCpuTimeoutNs = 2'000'000'000ULL;  // 2s 上限，防止驱动异常导致呈现/回读线程永久死锁
    VkSemaphoreWaitInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
    info.semaphoreCount = 1;
    info.pSemaphores = &timeline_sem;
    info.pValues = &seq;
    const VkResult wait_res = vkWaitSemaphores(device, &info, kWaitCpuTimeoutNs);
    if (wait_res == VK_ERROR_DEVICE_LOST) {
      note_device_lost(device);
    }
    return wait_res == VK_SUCCESS;
  } catch (...) {
    return false;
  }
}

void VulkanGpuContext::Impl::set_batch_flush_hook(std::function<void()> hook) {
  std::lock_guard<std::mutex> lock(batch_hook_mutex);
  batch_flush_hook = std::move(hook);
}

void VulkanGpuContext::Impl::clear_batch_flush_hook() noexcept {
  try {
    std::lock_guard<std::mutex> lock(batch_hook_mutex);
    batch_flush_hook = nullptr;
  } catch (...) {
    return;
  }
}

void VulkanGpuContext::Impl::flush_active_batch() noexcept {
  try {
    std::lock_guard<std::mutex> lock(batch_hook_mutex);
    if (batch_flush_hook) {
      batch_flush_hook();
    }
  } catch (...) {
    return;
  }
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
  try {
    if (!watcher_thread.joinable()) {
      return;
    }
    std::unique_lock<std::mutex> lock(watcher_mutex);
    watcher_cv.wait(lock, [this] { return pending_fences.empty(); });
  } catch (...) {
    return;
  }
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

    if (device != VK_NULL_HANDLE && item.fence != VK_NULL_HANDLE &&
        !is_device_lost_handle(device)) {
      const VkResult wait_res = vkWaitForFences(device, 1, &item.fence, VK_TRUE, UINT64_MAX);
      if (wait_res == VK_ERROR_DEVICE_LOST) {
        note_device_lost(device);
      }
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
  try {
    flush_active_batch();
    drain_fences();
    std::vector<core::FrameRef> released_uploads;
    if (device != VK_NULL_HANDLE) {
      std::lock_guard<std::mutex> qlock(queue_mutex);
      if (vkDeviceWaitIdle != nullptr) {
        vkDeviceWaitIdle(device);
      }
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
  } catch (...) {
    return;
  }
}

VulkanGpuContext::VulkanGpuContext(VulkanContextOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

VulkanGpuContext::~VulkanGpuContext() = default;

bool VulkanGpuContext::valid() const noexcept {
  return impl_ != nullptr && impl_->instance != VK_NULL_HANDLE && impl_->device != VK_NULL_HANDLE &&
         impl_->graphics_queue != VK_NULL_HANDLE;
}

bool VulkanGpuContext::device_lost() const noexcept {
  try {
    return impl_ != nullptr && is_device_lost_handle(impl_->device);
  } catch (...) {
    return false;
  }
}

void VulkanGpuContext::mark_device_lost() noexcept {
  try {
    if (impl_ != nullptr) {
      note_device_lost(impl_->device);
    }
  } catch (...) {
    return;
  }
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

core::Expected<hal::ImportedTexture> VulkanGpuContext::import_texture(
    const hal::ExternalTexture& external) {
  if (!valid()) {
    return core::ErrorCode::not_ready;
  }
  if (device_lost()) {
    return core::ErrorCode::device_lost;
  }
  if (external.native_handle == nullptr || external.width == 0 || external.height == 0) {
    return core::ErrorCode::invalid_argument;
  }
  if (external.kind == hal::TextureKind::platform_buffer) {
    auto imported = impl_->import_external_platform_buffer(external);
    if (!imported.has_value() && device_lost()) {
      return core::ErrorCode::device_lost;
    }
    return imported;
  }
  if (external.kind != hal::TextureKind::cpu_buffer) {
    return core::ErrorCode::unsupported_format;
  }
  if (!core::is_planar_yuv_format(external.format) &&
      external.format != hal::PixelFormat::bgra8 && external.format != hal::PixelFormat::rgba8) {
    return core::ErrorCode::unsupported_format;
  }

  const hal::TextureDescriptor desc{hal::TextureKind::native_texture, external.format,
                                    external.width, external.height};
  core::BufferHandle handle = texture_pool(desc).acquire();
  if (!handle.valid()) {
    return device_lost() ? core::ErrorCode::device_lost : core::ErrorCode::render_failed;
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
  impl_->flush_active_batch();
  {
    std::lock_guard<std::mutex> qlock(impl_->queue_mutex);
    if (!impl_->upload_planes_locked(*storage, frame,
                                     static_cast<const std::uint8_t*>(external.native_handle),
                                     external.format, external.width, external.height,
                                     &upload_seq)) {
      return device_lost() ? core::ErrorCode::device_lost : core::ErrorCode::render_failed;
    }
  }

  storage->completion_fence = upload_seq;
  frame.set_sync(core::FrameSync{upload_seq});
  return hal::ImportedTexture{std::move(frame), upload_seq};
}

bool VulkanGpuContext::wait_cpu(core::FrameSync sync) {
  if (impl_ == nullptr) {
    return true;
  }
  impl_->flush_active_batch();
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
  if (device_lost()) {
    return core::ErrorCode::device_lost;
  }
  const core::Status st = impl_->readback_native(frame, target);
  if (!st.ok() && device_lost()) {
    return core::ErrorCode::device_lost;
  }
  return st;
}

core::Expected<core::FrameRef> VulkanGpuContext::export_platform_buffer(
    const core::FrameRef& frame, hal::PixelFormat format, const hal::ColorInfo& output_color,
    const std::shared_ptr<const core::BakedColorLut3D>& output_color_lut,
    const hal::SubtitleOverlayDesc* subtitle_overlay) {
  if (!frame.valid() || impl_ == nullptr) {
    return core::ErrorCode::invalid_argument;
  }
  const auto* tex = frame.as<hal::GpuTexture>();
  if (tex == nullptr || tex->kind != hal::TextureKind::native_texture) {
    return core::ErrorCode::unsupported_format;
  }
  if (device_lost()) {
    return core::ErrorCode::device_lost;
  }
  const core::BakedColorLut3D* active_lut =
      (output_color_lut != nullptr && output_color_lut->valid()) ? output_color_lut.get() : nullptr;
  auto exported = impl_->export_platform_buffer_native(frame, format, output_color, active_lut,
                                                       subtitle_overlay);
  if (!exported.has_value() && device_lost()) {
    return core::ErrorCode::device_lost;
  }
  return exported;
}

void VulkanGpuContext::clear_pools() noexcept { impl_->clear_pools(); }

void VulkanGpuContext::trim_caches() noexcept {
  try {
    if (impl_ == nullptr || impl_->device == VK_NULL_HANDLE) {
      return;
    }
    impl_->flush_active_batch();
    VkDevice dev = impl_->device;

    // 1) 非阻塞回收已完成上传槽的 staging 缓冲与目标帧持有引用（绝不破坏在途 GPU 上传）。
    std::vector<core::FrameRef> released_targets;
    {
      std::lock_guard<std::mutex> qlock(impl_->queue_mutex);
      for (Impl::UploadSlot& slot : impl_->upload_slots) {
        if (slot.in_flight && slot.fence != VK_NULL_HANDLE) {
          const VkResult wait_res = vkWaitForFences(dev, 1, &slot.fence, VK_TRUE, 0);
          if (wait_res == VK_ERROR_DEVICE_LOST) {
            note_device_lost(dev);
          } else if (wait_res == VK_SUCCESS) {
            slot.in_flight = false;
            if (slot.held_target.valid()) {
              released_targets.push_back(std::move(slot.held_target));
            }
          }
        }
        if (!slot.in_flight && slot.buffer != VK_NULL_HANDLE) {
          vk_destroy_mapped_buffer(dev, slot.buffer, slot.memory, slot.mapped, slot.capacity);
        }
      }
    }
    // 锁外释放目标帧引用，使归零后的纹理及时回收到空闲池供下一步裁剪。
    released_targets.clear();

    // 2) 仅裁剪各纹理池的空闲保留槽位（已借出/在途帧由 BufferHandle 引用计数保活不受影响）。
    {
      std::lock_guard<std::mutex> qlock(impl_->queue_mutex);
      for (Impl::PoolEntry& entry : impl_->pools) {
        if (entry.pool) {
          entry.pool->clear_retained();
        }
      }
      if (impl_->imported_external_pool) {
        impl_->imported_external_pool->clear_retained();
      }
    }

    // 3) 裁剪空闲回读 staging / device 缓冲与导出平台缓冲空闲池（readback_mutex 保证无在途回读）。
    {
      std::lock_guard<std::mutex> rlock(impl_->readback_mutex);
      if (impl_->exported_platform_pool) {
        impl_->exported_platform_pool->clear_retained();
      }
      for (Impl::ReadbackSlot& slot : impl_->readback_slots) {
        vk_destroy_mapped_buffer(dev, slot.buffer, slot.memory, slot.mapped, slot.capacity);
        if (slot.device_buffer != VK_NULL_HANDLE) {
          vkDestroyBuffer(dev, slot.device_buffer, nullptr);
          slot.device_buffer = VK_NULL_HANDLE;
        }
        if (slot.device_memory != VK_NULL_HANDLE) {
          vkFreeMemory(dev, slot.device_memory, nullptr);
          slot.device_memory = VK_NULL_HANDLE;
        }
        slot.device_capacity = 0;
        slot.needs_invalidate = false;
      }
    }
  } catch (...) {
    return;
  }
}

void* VulkanGpuContext::native_instance() const noexcept {
  return reinterpret_cast<void*>(impl_->instance);
}

void* VulkanGpuContext::native_physical_device() const noexcept {
  return reinterpret_cast<void*>(impl_->physical_device);
}

bool VulkanGpuContext::is_software_device() const noexcept {
  if (impl_->physical_device == VK_NULL_HANDLE) {
    return false;
  }
  VkPhysicalDeviceProperties props{};
  vkGetPhysicalDeviceProperties(impl_->physical_device, &props);
  return props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
}

void* VulkanGpuContext::native_device() const noexcept {
  return reinterpret_cast<void*>(impl_->device);
}

std::uint32_t VulkanGpuContext::graphics_queue_family() const noexcept {
  return impl_->graphics_queue_family;
}

}  // namespace yacut::platform::vulkan
