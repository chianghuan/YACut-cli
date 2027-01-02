// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// Vulkan 外部平台缓冲零拷贝导入（Win32 D3D11 NT Handle / Linux VA-API DMA-BUF）。

#include "yacut/hal/external_platform_buffer.hpp"
#include "yacut/platform/vulkan/vulkan_internal.hpp"

#if defined(__linux__)
#include <unistd.h>
#endif

#include <utility>

namespace yacut::platform::vulkan {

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
        // 先销毁 Vulkan 侧 VkImageView/VkImage/VkDeviceMemory，再释放外部平台缓冲 owner，
        // 确保底层 D3D11 共享纹理 / DMA-BUF 归还池中或关闭句柄前 Vulkan 已完全解绑。
        s->destroy_gpu_resources();
        s->owner.reset();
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
  flush_active_batch();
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

}  // namespace yacut::platform::vulkan
