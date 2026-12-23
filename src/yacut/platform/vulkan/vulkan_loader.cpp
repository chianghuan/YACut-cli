// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/vulkan/vulkan_loader.hpp"

#include <cstring>
#include <mutex>

#include "yacut/platform/vulkan/vulkan_gpu_context.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace yacut::platform::vulkan {

PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;

PFN_vkEnumerateInstanceExtensionProperties vkEnumerateInstanceExtensionProperties = nullptr;
PFN_vkCreateInstance vkCreateInstance = nullptr;

PFN_vkDestroyInstance vkDestroyInstance = nullptr;
PFN_vkEnumeratePhysicalDevices vkEnumeratePhysicalDevices = nullptr;
PFN_vkGetPhysicalDeviceFormatProperties vkGetPhysicalDeviceFormatProperties = nullptr;
PFN_vkGetPhysicalDeviceMemoryProperties vkGetPhysicalDeviceMemoryProperties = nullptr;
PFN_vkGetPhysicalDeviceProperties vkGetPhysicalDeviceProperties = nullptr;
PFN_vkGetPhysicalDeviceQueueFamilyProperties vkGetPhysicalDeviceQueueFamilyProperties = nullptr;
PFN_vkEnumerateDeviceExtensionProperties vkEnumerateDeviceExtensionProperties = nullptr;
PFN_vkCreateDevice vkCreateDevice = nullptr;
PFN_vkGetDeviceProcAddr vkGetDeviceProcAddr = nullptr;

PFN_vkGetPhysicalDeviceFeatures2 vkGetPhysicalDeviceFeatures2 = nullptr;
PFN_vkDestroySurfaceKHR vkDestroySurfaceKHR = nullptr;
PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR vkGetPhysicalDeviceSurfaceCapabilitiesKHR = nullptr;
PFN_vkGetPhysicalDeviceSurfaceFormatsKHR vkGetPhysicalDeviceSurfaceFormatsKHR = nullptr;
PFN_vkGetPhysicalDeviceSurfacePresentModesKHR vkGetPhysicalDeviceSurfacePresentModesKHR = nullptr;
PFN_vkGetPhysicalDeviceSurfaceSupportKHR vkGetPhysicalDeviceSurfaceSupportKHR = nullptr;
#if defined(__ANDROID__)
PFN_vkCreateAndroidSurfaceKHR vkCreateAndroidSurfaceKHR = nullptr;
#endif
#if defined(__OHOS__)
PFN_vkCreateSurfaceOHOS vkCreateSurfaceOHOS = nullptr;
#endif

PFN_vkDestroyDevice vkDestroyDevice = nullptr;
PFN_vkDeviceWaitIdle vkDeviceWaitIdle = nullptr;
PFN_vkGetDeviceQueue vkGetDeviceQueue = nullptr;
PFN_vkAllocateCommandBuffers vkAllocateCommandBuffers = nullptr;
PFN_vkAllocateDescriptorSets vkAllocateDescriptorSets = nullptr;
PFN_vkAllocateMemory vkAllocateMemory = nullptr;
PFN_vkBeginCommandBuffer vkBeginCommandBuffer = nullptr;
PFN_vkBindBufferMemory vkBindBufferMemory = nullptr;
PFN_vkBindImageMemory vkBindImageMemory = nullptr;
PFN_vkCmdBeginRenderPass vkCmdBeginRenderPass = nullptr;
PFN_vkCmdBindDescriptorSets vkCmdBindDescriptorSets = nullptr;
PFN_vkCmdBindPipeline vkCmdBindPipeline = nullptr;
PFN_vkCmdCopyBuffer vkCmdCopyBuffer = nullptr;
PFN_vkCmdCopyBufferToImage vkCmdCopyBufferToImage = nullptr;
PFN_vkCmdCopyImageToBuffer vkCmdCopyImageToBuffer = nullptr;
PFN_vkCmdDispatch vkCmdDispatch = nullptr;
PFN_vkCmdDraw vkCmdDraw = nullptr;
PFN_vkCmdEndRenderPass vkCmdEndRenderPass = nullptr;
PFN_vkCmdPipelineBarrier vkCmdPipelineBarrier = nullptr;
PFN_vkCmdPushConstants vkCmdPushConstants = nullptr;
PFN_vkCmdSetScissor vkCmdSetScissor = nullptr;
PFN_vkCmdSetViewport vkCmdSetViewport = nullptr;
PFN_vkCreateBuffer vkCreateBuffer = nullptr;
PFN_vkCreateCommandPool vkCreateCommandPool = nullptr;
PFN_vkCreateComputePipelines vkCreateComputePipelines = nullptr;
PFN_vkCreateDescriptorPool vkCreateDescriptorPool = nullptr;
PFN_vkCreateDescriptorSetLayout vkCreateDescriptorSetLayout = nullptr;
PFN_vkCreateFence vkCreateFence = nullptr;
PFN_vkCreateFramebuffer vkCreateFramebuffer = nullptr;
PFN_vkCreateGraphicsPipelines vkCreateGraphicsPipelines = nullptr;
PFN_vkCreateImage vkCreateImage = nullptr;
PFN_vkCreateImageView vkCreateImageView = nullptr;
PFN_vkCreatePipelineLayout vkCreatePipelineLayout = nullptr;
PFN_vkCreateRenderPass vkCreateRenderPass = nullptr;
PFN_vkCreateSampler vkCreateSampler = nullptr;
PFN_vkCreateSemaphore vkCreateSemaphore = nullptr;
PFN_vkCreateShaderModule vkCreateShaderModule = nullptr;
PFN_vkDestroyBuffer vkDestroyBuffer = nullptr;
PFN_vkDestroyCommandPool vkDestroyCommandPool = nullptr;
PFN_vkDestroyDescriptorPool vkDestroyDescriptorPool = nullptr;
PFN_vkDestroyDescriptorSetLayout vkDestroyDescriptorSetLayout = nullptr;
PFN_vkDestroyFence vkDestroyFence = nullptr;
PFN_vkDestroyFramebuffer vkDestroyFramebuffer = nullptr;
PFN_vkDestroyImage vkDestroyImage = nullptr;
PFN_vkDestroyImageView vkDestroyImageView = nullptr;
PFN_vkDestroyPipeline vkDestroyPipeline = nullptr;
PFN_vkDestroyPipelineLayout vkDestroyPipelineLayout = nullptr;
PFN_vkDestroyRenderPass vkDestroyRenderPass = nullptr;
PFN_vkDestroySampler vkDestroySampler = nullptr;
PFN_vkDestroySemaphore vkDestroySemaphore = nullptr;
PFN_vkDestroyShaderModule vkDestroyShaderModule = nullptr;
PFN_vkEndCommandBuffer vkEndCommandBuffer = nullptr;
PFN_vkFreeMemory vkFreeMemory = nullptr;
PFN_vkGetBufferMemoryRequirements vkGetBufferMemoryRequirements = nullptr;
PFN_vkGetImageMemoryRequirements vkGetImageMemoryRequirements = nullptr;
PFN_vkGetImageSubresourceLayout vkGetImageSubresourceLayout = nullptr;
PFN_vkInvalidateMappedMemoryRanges vkInvalidateMappedMemoryRanges = nullptr;
PFN_vkMapMemory vkMapMemory = nullptr;
PFN_vkQueueSubmit vkQueueSubmit = nullptr;
PFN_vkResetCommandBuffer vkResetCommandBuffer = nullptr;
PFN_vkResetDescriptorPool vkResetDescriptorPool = nullptr;
PFN_vkResetFences vkResetFences = nullptr;
PFN_vkUnmapMemory vkUnmapMemory = nullptr;
PFN_vkUpdateDescriptorSets vkUpdateDescriptorSets = nullptr;
PFN_vkWaitForFences vkWaitForFences = nullptr;

PFN_vkWaitSemaphores vkWaitSemaphores = nullptr;
PFN_vkCreateSwapchainKHR vkCreateSwapchainKHR = nullptr;
PFN_vkDestroySwapchainKHR vkDestroySwapchainKHR = nullptr;
PFN_vkGetSwapchainImagesKHR vkGetSwapchainImagesKHR = nullptr;
PFN_vkAcquireNextImageKHR vkAcquireNextImageKHR = nullptr;
PFN_vkQueuePresentKHR vkQueuePresentKHR = nullptr;

namespace {

std::mutex g_loader_mutex;
void* g_vulkan_library = nullptr;

template <typename Fn>
void copy_proc(Fn& dst, PFN_vkVoidFunction src) noexcept {
  if (src != nullptr) {
    static_assert(sizeof(dst) == sizeof(src));
    // NOLINTNEXTLINE(bugprone-bitwise-pointer-cast,bugprone-multi-level-implicit-pointer-conversion) — Vulkan vkGet*ProcAddr typed fn ptr
    std::memcpy(static_cast<void*>(&dst), static_cast<const void*>(&src), sizeof(dst));
  }
}

template <typename Fn>
void load_instance_fn(VkInstance instance, Fn& target, const char* name) noexcept {
  if (target != nullptr || vkGetInstanceProcAddr == nullptr) {
    return;
  }
  copy_proc(target, vkGetInstanceProcAddr(instance, name));
}

template <typename Fn>
void load_device_fn(VkDevice device, Fn& target, const char* name) noexcept {
  if (vkGetDeviceProcAddr == nullptr) {
    return;
  }
  const PFN_vkVoidFunction proc = vkGetDeviceProcAddr(device, name);
  if (proc != nullptr) {
    copy_proc(target, proc);
  }
}

bool ensure_library_loaded_locked() noexcept {
  if (vkGetInstanceProcAddr != nullptr) {
    return true;
  }

#if defined(_WIN32)
  if (g_vulkan_library == nullptr) {
    g_vulkan_library = static_cast<void*>(LoadLibraryA("vulkan-1.dll"));
  }
  if (g_vulkan_library == nullptr) {
    return false;
  }
  const FARPROC raw =
      GetProcAddress(static_cast<HMODULE>(g_vulkan_library), "vkGetInstanceProcAddr");
  if (raw == nullptr) {
    FreeLibrary(static_cast<HMODULE>(g_vulkan_library));
    g_vulkan_library = nullptr;
    return false;
  }
  static_assert(sizeof(vkGetInstanceProcAddr) == sizeof(raw));
  // NOLINTNEXTLINE(bugprone-bitwise-pointer-cast,bugprone-multi-level-implicit-pointer-conversion) — dynamic loader symbol to typed fn ptr
  std::memcpy(static_cast<void*>(&vkGetInstanceProcAddr), static_cast<const void*>(&raw),
              sizeof(vkGetInstanceProcAddr));
#else
  if (g_vulkan_library == nullptr) {
#if defined(__ANDROID__) || defined(__OHOS__)
    g_vulkan_library = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (g_vulkan_library == nullptr) {
      g_vulkan_library = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    }
#else
    g_vulkan_library = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (g_vulkan_library == nullptr) {
      g_vulkan_library = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    }
#endif
  }
  if (g_vulkan_library == nullptr) {
    return false;
  }
  void* raw = dlsym(g_vulkan_library, "vkGetInstanceProcAddr");
  if (raw == nullptr) {
    dlclose(g_vulkan_library);
    g_vulkan_library = nullptr;
    return false;
  }
  static_assert(sizeof(vkGetInstanceProcAddr) == sizeof(raw));
  // NOLINTNEXTLINE(bugprone-bitwise-pointer-cast,bugprone-multi-level-implicit-pointer-conversion) — dynamic loader symbol to typed fn ptr
  std::memcpy(static_cast<void*>(&vkGetInstanceProcAddr), static_cast<const void*>(&raw),
              sizeof(vkGetInstanceProcAddr));
#endif

  return vkGetInstanceProcAddr != nullptr;
}

}  // namespace

bool load_vulkan_global_functions() noexcept {
  std::lock_guard<std::mutex> lock(g_loader_mutex);
  if (!ensure_library_loaded_locked()) {
    return false;
  }
  load_instance_fn(VK_NULL_HANDLE, vkEnumerateInstanceExtensionProperties,
                   "vkEnumerateInstanceExtensionProperties");
  load_instance_fn(VK_NULL_HANDLE, vkCreateInstance, "vkCreateInstance");
  return vkEnumerateInstanceExtensionProperties != nullptr && vkCreateInstance != nullptr;
}

bool load_vulkan_instance_functions(VkInstance instance) noexcept {
  if (instance == VK_NULL_HANDLE) {
    return false;
  }
  std::lock_guard<std::mutex> lock(g_loader_mutex);
  if (!ensure_library_loaded_locked()) {
    return false;
  }

#define YACUT_VK_LOAD_INST(fn) load_instance_fn(instance, fn, #fn)

  // 实例级核心函数
  YACUT_VK_LOAD_INST(vkDestroyInstance);
  YACUT_VK_LOAD_INST(vkEnumeratePhysicalDevices);
  YACUT_VK_LOAD_INST(vkGetPhysicalDeviceFormatProperties);
  YACUT_VK_LOAD_INST(vkGetPhysicalDeviceMemoryProperties);
  YACUT_VK_LOAD_INST(vkGetPhysicalDeviceProperties);
  YACUT_VK_LOAD_INST(vkGetPhysicalDeviceQueueFamilyProperties);
  YACUT_VK_LOAD_INST(vkEnumerateDeviceExtensionProperties);
  YACUT_VK_LOAD_INST(vkCreateDevice);
  YACUT_VK_LOAD_INST(vkGetDeviceProcAddr);

  // 实例级可选函数
  YACUT_VK_LOAD_INST(vkGetPhysicalDeviceFeatures2);
  YACUT_VK_LOAD_INST(vkDestroySurfaceKHR);
  YACUT_VK_LOAD_INST(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
  YACUT_VK_LOAD_INST(vkGetPhysicalDeviceSurfaceFormatsKHR);
  YACUT_VK_LOAD_INST(vkGetPhysicalDeviceSurfacePresentModesKHR);
  YACUT_VK_LOAD_INST(vkGetPhysicalDeviceSurfaceSupportKHR);
#if defined(__ANDROID__)
  YACUT_VK_LOAD_INST(vkCreateAndroidSurfaceKHR);
#endif
#if defined(__OHOS__)
  YACUT_VK_LOAD_INST(vkCreateSurfaceOHOS);
#endif

  // 设备级核心函数（通过实例级 loader trampoline 加载，多设备并发安全）
  YACUT_VK_LOAD_INST(vkDestroyDevice);
  YACUT_VK_LOAD_INST(vkDeviceWaitIdle);
  YACUT_VK_LOAD_INST(vkGetDeviceQueue);
  YACUT_VK_LOAD_INST(vkAllocateCommandBuffers);
  YACUT_VK_LOAD_INST(vkAllocateDescriptorSets);
  YACUT_VK_LOAD_INST(vkAllocateMemory);
  YACUT_VK_LOAD_INST(vkBeginCommandBuffer);
  YACUT_VK_LOAD_INST(vkBindBufferMemory);
  YACUT_VK_LOAD_INST(vkBindImageMemory);
  YACUT_VK_LOAD_INST(vkCmdBeginRenderPass);
  YACUT_VK_LOAD_INST(vkCmdBindDescriptorSets);
  YACUT_VK_LOAD_INST(vkCmdBindPipeline);
  YACUT_VK_LOAD_INST(vkCmdCopyBuffer);
  YACUT_VK_LOAD_INST(vkCmdCopyBufferToImage);
  YACUT_VK_LOAD_INST(vkCmdCopyImageToBuffer);
  YACUT_VK_LOAD_INST(vkCmdDispatch);
  YACUT_VK_LOAD_INST(vkCmdDraw);
  YACUT_VK_LOAD_INST(vkCmdEndRenderPass);
  YACUT_VK_LOAD_INST(vkCmdPipelineBarrier);
  YACUT_VK_LOAD_INST(vkCmdPushConstants);
  YACUT_VK_LOAD_INST(vkCmdSetScissor);
  YACUT_VK_LOAD_INST(vkCmdSetViewport);
  YACUT_VK_LOAD_INST(vkCreateBuffer);
  YACUT_VK_LOAD_INST(vkCreateCommandPool);
  YACUT_VK_LOAD_INST(vkCreateComputePipelines);
  YACUT_VK_LOAD_INST(vkCreateDescriptorPool);
  YACUT_VK_LOAD_INST(vkCreateDescriptorSetLayout);
  YACUT_VK_LOAD_INST(vkCreateFence);
  YACUT_VK_LOAD_INST(vkCreateFramebuffer);
  YACUT_VK_LOAD_INST(vkCreateGraphicsPipelines);
  YACUT_VK_LOAD_INST(vkCreateImage);
  YACUT_VK_LOAD_INST(vkCreateImageView);
  YACUT_VK_LOAD_INST(vkCreatePipelineLayout);
  YACUT_VK_LOAD_INST(vkCreateRenderPass);
  YACUT_VK_LOAD_INST(vkCreateSampler);
  YACUT_VK_LOAD_INST(vkCreateSemaphore);
  YACUT_VK_LOAD_INST(vkCreateShaderModule);
  YACUT_VK_LOAD_INST(vkDestroyBuffer);
  YACUT_VK_LOAD_INST(vkDestroyCommandPool);
  YACUT_VK_LOAD_INST(vkDestroyDescriptorPool);
  YACUT_VK_LOAD_INST(vkDestroyDescriptorSetLayout);
  YACUT_VK_LOAD_INST(vkDestroyFence);
  YACUT_VK_LOAD_INST(vkDestroyFramebuffer);
  YACUT_VK_LOAD_INST(vkDestroyImage);
  YACUT_VK_LOAD_INST(vkDestroyImageView);
  YACUT_VK_LOAD_INST(vkDestroyPipeline);
  YACUT_VK_LOAD_INST(vkDestroyPipelineLayout);
  YACUT_VK_LOAD_INST(vkDestroyRenderPass);
  YACUT_VK_LOAD_INST(vkDestroySampler);
  YACUT_VK_LOAD_INST(vkDestroySemaphore);
  YACUT_VK_LOAD_INST(vkDestroyShaderModule);
  YACUT_VK_LOAD_INST(vkEndCommandBuffer);
  YACUT_VK_LOAD_INST(vkFreeMemory);
  YACUT_VK_LOAD_INST(vkGetBufferMemoryRequirements);
  YACUT_VK_LOAD_INST(vkGetImageMemoryRequirements);
  YACUT_VK_LOAD_INST(vkGetImageSubresourceLayout);
  YACUT_VK_LOAD_INST(vkInvalidateMappedMemoryRanges);
  YACUT_VK_LOAD_INST(vkMapMemory);
  YACUT_VK_LOAD_INST(vkQueueSubmit);
  YACUT_VK_LOAD_INST(vkResetCommandBuffer);
  YACUT_VK_LOAD_INST(vkResetDescriptorPool);
  YACUT_VK_LOAD_INST(vkResetFences);
  YACUT_VK_LOAD_INST(vkUnmapMemory);
  YACUT_VK_LOAD_INST(vkUpdateDescriptorSets);
  YACUT_VK_LOAD_INST(vkWaitForFences);

  // 设备级可选函数
  YACUT_VK_LOAD_INST(vkWaitSemaphores);
  YACUT_VK_LOAD_INST(vkCreateSwapchainKHR);
  YACUT_VK_LOAD_INST(vkDestroySwapchainKHR);
  YACUT_VK_LOAD_INST(vkGetSwapchainImagesKHR);
  YACUT_VK_LOAD_INST(vkAcquireNextImageKHR);
  YACUT_VK_LOAD_INST(vkQueuePresentKHR);

#undef YACUT_VK_LOAD_INST

  return vkDestroyInstance != nullptr && vkEnumeratePhysicalDevices != nullptr &&
         vkGetPhysicalDeviceFormatProperties != nullptr &&
         vkGetPhysicalDeviceMemoryProperties != nullptr &&
         vkGetPhysicalDeviceProperties != nullptr &&
         vkGetPhysicalDeviceQueueFamilyProperties != nullptr &&
         vkEnumerateDeviceExtensionProperties != nullptr && vkCreateDevice != nullptr &&
         vkGetDeviceProcAddr != nullptr;
}

bool load_vulkan_device_functions(VkDevice device) noexcept {
  if (device == VK_NULL_HANDLE) {
    return false;
  }
  std::lock_guard<std::mutex> lock(g_loader_mutex);
  if (vkGetDeviceProcAddr == nullptr) {
    return false;
  }

#define YACUT_VK_LOAD_DEV(fn) load_device_fn(device, fn, #fn)

  // 基于当前 VkDevice 重新解析全部设备级函数，确保重建 VulkanGpuContext 时不沿用旧设备 proc；
  // 若某驱动对个别核心函数返回 nullptr，则保留实例级 loader trampoline 作为回退。
  YACUT_VK_LOAD_DEV(vkDestroyDevice);
  YACUT_VK_LOAD_DEV(vkDeviceWaitIdle);
  YACUT_VK_LOAD_DEV(vkGetDeviceQueue);
  YACUT_VK_LOAD_DEV(vkAllocateCommandBuffers);
  YACUT_VK_LOAD_DEV(vkAllocateDescriptorSets);
  YACUT_VK_LOAD_DEV(vkAllocateMemory);
  YACUT_VK_LOAD_DEV(vkBeginCommandBuffer);
  YACUT_VK_LOAD_DEV(vkBindBufferMemory);
  YACUT_VK_LOAD_DEV(vkBindImageMemory);
  YACUT_VK_LOAD_DEV(vkCmdBeginRenderPass);
  YACUT_VK_LOAD_DEV(vkCmdBindDescriptorSets);
  YACUT_VK_LOAD_DEV(vkCmdBindPipeline);
  YACUT_VK_LOAD_DEV(vkCmdCopyBuffer);
  YACUT_VK_LOAD_DEV(vkCmdCopyBufferToImage);
  YACUT_VK_LOAD_DEV(vkCmdCopyImageToBuffer);
  YACUT_VK_LOAD_DEV(vkCmdDispatch);
  YACUT_VK_LOAD_DEV(vkCmdDraw);
  YACUT_VK_LOAD_DEV(vkCmdEndRenderPass);
  YACUT_VK_LOAD_DEV(vkCmdPipelineBarrier);
  YACUT_VK_LOAD_DEV(vkCmdPushConstants);
  YACUT_VK_LOAD_DEV(vkCmdSetScissor);
  YACUT_VK_LOAD_DEV(vkCmdSetViewport);
  YACUT_VK_LOAD_DEV(vkCreateBuffer);
  YACUT_VK_LOAD_DEV(vkCreateCommandPool);
  YACUT_VK_LOAD_DEV(vkCreateComputePipelines);
  YACUT_VK_LOAD_DEV(vkCreateDescriptorPool);
  YACUT_VK_LOAD_DEV(vkCreateDescriptorSetLayout);
  YACUT_VK_LOAD_DEV(vkCreateFence);
  YACUT_VK_LOAD_DEV(vkCreateFramebuffer);
  YACUT_VK_LOAD_DEV(vkCreateGraphicsPipelines);
  YACUT_VK_LOAD_DEV(vkCreateImage);
  YACUT_VK_LOAD_DEV(vkCreateImageView);
  YACUT_VK_LOAD_DEV(vkCreatePipelineLayout);
  YACUT_VK_LOAD_DEV(vkCreateRenderPass);
  YACUT_VK_LOAD_DEV(vkCreateSampler);
  YACUT_VK_LOAD_DEV(vkCreateSemaphore);
  YACUT_VK_LOAD_DEV(vkCreateShaderModule);
  YACUT_VK_LOAD_DEV(vkDestroyBuffer);
  YACUT_VK_LOAD_DEV(vkDestroyCommandPool);
  YACUT_VK_LOAD_DEV(vkDestroyDescriptorPool);
  YACUT_VK_LOAD_DEV(vkDestroyDescriptorSetLayout);
  YACUT_VK_LOAD_DEV(vkDestroyFence);
  YACUT_VK_LOAD_DEV(vkDestroyFramebuffer);
  YACUT_VK_LOAD_DEV(vkDestroyImage);
  YACUT_VK_LOAD_DEV(vkDestroyImageView);
  YACUT_VK_LOAD_DEV(vkDestroyPipeline);
  YACUT_VK_LOAD_DEV(vkDestroyPipelineLayout);
  YACUT_VK_LOAD_DEV(vkDestroyRenderPass);
  YACUT_VK_LOAD_DEV(vkDestroySampler);
  YACUT_VK_LOAD_DEV(vkDestroySemaphore);
  YACUT_VK_LOAD_DEV(vkDestroyShaderModule);
  YACUT_VK_LOAD_DEV(vkEndCommandBuffer);
  YACUT_VK_LOAD_DEV(vkFreeMemory);
  YACUT_VK_LOAD_DEV(vkGetBufferMemoryRequirements);
  YACUT_VK_LOAD_DEV(vkGetImageMemoryRequirements);
  YACUT_VK_LOAD_DEV(vkGetImageSubresourceLayout);
  YACUT_VK_LOAD_DEV(vkInvalidateMappedMemoryRanges);
  YACUT_VK_LOAD_DEV(vkMapMemory);
  YACUT_VK_LOAD_DEV(vkQueueSubmit);
  YACUT_VK_LOAD_DEV(vkResetCommandBuffer);
  YACUT_VK_LOAD_DEV(vkResetDescriptorPool);
  YACUT_VK_LOAD_DEV(vkResetFences);
  YACUT_VK_LOAD_DEV(vkUnmapMemory);
  YACUT_VK_LOAD_DEV(vkUpdateDescriptorSets);
  YACUT_VK_LOAD_DEV(vkWaitForFences);

  YACUT_VK_LOAD_DEV(vkWaitSemaphores);
  YACUT_VK_LOAD_DEV(vkCreateSwapchainKHR);
  YACUT_VK_LOAD_DEV(vkDestroySwapchainKHR);
  YACUT_VK_LOAD_DEV(vkGetSwapchainImagesKHR);
  YACUT_VK_LOAD_DEV(vkAcquireNextImageKHR);
  YACUT_VK_LOAD_DEV(vkQueuePresentKHR);

#undef YACUT_VK_LOAD_DEV

  return vkDestroyDevice != nullptr && vkDeviceWaitIdle != nullptr &&
         vkGetDeviceQueue != nullptr && vkAllocateCommandBuffers != nullptr &&
         vkAllocateDescriptorSets != nullptr && vkAllocateMemory != nullptr &&
         vkBeginCommandBuffer != nullptr && vkBindBufferMemory != nullptr &&
         vkBindImageMemory != nullptr && vkCmdBeginRenderPass != nullptr &&
         vkCmdBindDescriptorSets != nullptr && vkCmdBindPipeline != nullptr &&
         vkCmdCopyBuffer != nullptr && vkCmdCopyBufferToImage != nullptr &&
         vkCmdCopyImageToBuffer != nullptr && vkCmdDispatch != nullptr && vkCmdDraw != nullptr &&
         vkCmdEndRenderPass != nullptr && vkCmdPipelineBarrier != nullptr &&
         vkCmdPushConstants != nullptr && vkCmdSetScissor != nullptr &&
         vkCmdSetViewport != nullptr && vkCreateBuffer != nullptr &&
         vkCreateCommandPool != nullptr && vkCreateComputePipelines != nullptr &&
         vkCreateDescriptorPool != nullptr && vkCreateDescriptorSetLayout != nullptr &&
         vkCreateFence != nullptr && vkCreateFramebuffer != nullptr &&
         vkCreateGraphicsPipelines != nullptr && vkCreateImage != nullptr &&
         vkCreateImageView != nullptr && vkCreatePipelineLayout != nullptr &&
         vkCreateRenderPass != nullptr && vkCreateSampler != nullptr &&
         vkCreateSemaphore != nullptr && vkCreateShaderModule != nullptr &&
         vkDestroyBuffer != nullptr && vkDestroyCommandPool != nullptr &&
         vkDestroyDescriptorPool != nullptr && vkDestroyDescriptorSetLayout != nullptr &&
         vkDestroyFence != nullptr && vkDestroyFramebuffer != nullptr &&
         vkDestroyImage != nullptr && vkDestroyImageView != nullptr &&
         vkDestroyPipeline != nullptr && vkDestroyPipelineLayout != nullptr &&
         vkDestroyRenderPass != nullptr && vkDestroySampler != nullptr &&
         vkDestroySemaphore != nullptr && vkDestroyShaderModule != nullptr &&
         vkEndCommandBuffer != nullptr && vkFreeMemory != nullptr &&
         vkGetBufferMemoryRequirements != nullptr && vkGetImageMemoryRequirements != nullptr &&
         vkGetImageSubresourceLayout != nullptr && vkInvalidateMappedMemoryRanges != nullptr &&
         vkMapMemory != nullptr && vkQueueSubmit != nullptr && vkResetCommandBuffer != nullptr &&
         vkResetDescriptorPool != nullptr && vkResetFences != nullptr &&
         vkUnmapMemory != nullptr && vkUpdateDescriptorSets != nullptr &&
         vkWaitForFences != nullptr;
}

VulkanProcAddr get_instance_proc_addr(void* instance, const char* name) noexcept {
  if (name == nullptr) {
    return nullptr;
  }
  PFN_vkGetInstanceProcAddr loader_fn = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_loader_mutex);
    if (!ensure_library_loaded_locked()) {
      return nullptr;
    }
    loader_fn = vkGetInstanceProcAddr;
  }
  const PFN_vkVoidFunction raw = loader_fn(static_cast<VkInstance>(instance), name);
  VulkanProcAddr out = nullptr;
  if (raw != nullptr) {
    static_assert(sizeof(out) == sizeof(raw));
    // NOLINTNEXTLINE(bugprone-bitwise-pointer-cast,bugprone-multi-level-implicit-pointer-conversion) — opaque VulkanProcAddr export
    std::memcpy(static_cast<void*>(&out), static_cast<const void*>(&raw), sizeof(out));
  }
  return out;
}

}  // namespace yacut::platform::vulkan
