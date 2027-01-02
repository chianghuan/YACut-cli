// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/vulkan/vulkan_internal.hpp"

#include <cstring>

namespace yacut::platform::vulkan {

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

void vk_ensure_shader_read_layout(VkCommandBuffer cmd, VulkanTextureStorage& storage,
                                  VkPipelineStageFlags dst_stage) noexcept {
  for (std::size_t i = 0; i < storage.plane_count; ++i) {
    VulkanPlane& plane = storage.planes[i];
    if (plane.image == VK_NULL_HANDLE ||
        plane.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
      continue;
    }
    VkPipelineStageFlags src_stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    VkAccessFlags src_access = 0;
    if (plane.layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
      src_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
      src_access = VK_ACCESS_TRANSFER_READ_BIT;
    } else if (plane.layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
      src_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
      src_access = VK_ACCESS_TRANSFER_WRITE_BIT;
    } else if (plane.layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
      src_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
      src_access = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    } else if (plane.layout == VK_IMAGE_LAYOUT_GENERAL) {
      src_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
      src_access = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    }
    vk_cmd_transition_image(cmd, plane.image, plane.layout,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, src_stage, dst_stage,
                            src_access, VK_ACCESS_SHADER_READ_BIT);
    plane.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  }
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

namespace {

std::uint16_t vk_float32_to_float16(float value) noexcept {
  std::uint32_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  const std::uint32_t sign = (bits >> 16U) & 0x8000U;
  const std::int32_t exp = static_cast<std::int32_t>((bits >> 23U) & 0xFFU) - 127 + 15;
  const std::uint32_t mant = bits & 0x007FFFFFU;
  if (exp <= 0) {
    if (exp < -10) {
      return static_cast<std::uint16_t>(sign);
    }
    const std::uint32_t m = (mant | 0x00800000U) >> static_cast<std::uint32_t>(1 - exp);
    return static_cast<std::uint16_t>(sign | ((m + 0x00001000U) >> 13U));
  }
  if (exp >= 31) {
    return static_cast<std::uint16_t>(sign | 0x7BFFU);
  }
  return static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(exp) << 10U) |
                                    ((mant + 0x00001000U) >> 13U));
}

}  // namespace

void vk_destroy_lut3d_entry(VkDevice dev, VulkanLut3DEntry& entry) noexcept {
  if (entry.view != VK_NULL_HANDLE) {
    vkDestroyImageView(dev, entry.view, nullptr);
  }
  if (entry.image != VK_NULL_HANDLE) {
    vkDestroyImage(dev, entry.image, nullptr);
  }
  if (entry.memory != VK_NULL_HANDLE) {
    vkFreeMemory(dev, entry.memory, nullptr);
  }
  entry = {};
}

bool vk_upload_lut3d_entry(VulkanGpuContext::Impl& ctx, std::uint32_t edge,
                           const float* rgba_floats, std::uint64_t hash,
                           VkPipelineStageFlags dst_stage, VulkanLut3DEntry& out) noexcept {
  if (ctx.device == VK_NULL_HANDLE || ctx.physical_device == VK_NULL_HANDLE || edge < 1U ||
      rgba_floats == nullptr) {
    return false;
  }
  VkFormatProperties fp{};
  vkGetPhysicalDeviceFormatProperties(ctx.physical_device, VK_FORMAT_R32G32B32A32_SFLOAT, &fp);
  const bool use_f32 =
      (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0U;
  const VkFormat fmt = use_f32 ? VK_FORMAT_R32G32B32A32_SFLOAT : VK_FORMAT_R16G16B16A16_SFLOAT;
  const std::size_t texel_count = static_cast<std::size_t>(edge) * edge * edge;
  const VkDeviceSize upload_bytes =
      static_cast<VkDeviceSize>(texel_count) * (use_f32 ? 16U : 8U);

  VkBuffer staging = VK_NULL_HANDLE;
  VkDeviceMemory staging_mem = VK_NULL_HANDLE;
  if (!ctx.create_buffer(upload_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                         staging, staging_mem)) {
    return false;
  }
  void* mapped = nullptr;
  if (vkMapMemory(ctx.device, staging_mem, 0, upload_bytes, 0, &mapped) != VK_SUCCESS ||
      mapped == nullptr) {
    vkDestroyBuffer(ctx.device, staging, nullptr);
    vkFreeMemory(ctx.device, staging_mem, nullptr);
    return false;
  }
  if (use_f32) {
    std::memcpy(mapped, rgba_floats, static_cast<std::size_t>(upload_bytes));
  } else {
    auto* dst16 = static_cast<std::uint16_t*>(mapped);
    const std::size_t n_floats = texel_count * 4U;
    for (std::size_t i = 0; i < n_floats; ++i) {
      dst16[i] = vk_float32_to_float16(rgba_floats[i]);
    }
  }
  vkUnmapMemory(ctx.device, staging_mem);

  VulkanLut3DEntry entry{};
  entry.hash = hash;
  entry.edge_size = edge;

  VkImageCreateInfo img_info{};
  img_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  img_info.imageType = VK_IMAGE_TYPE_3D;
  img_info.format = fmt;
  img_info.extent = {edge, edge, edge};
  img_info.mipLevels = 1;
  img_info.arrayLayers = 1;
  img_info.samples = VK_SAMPLE_COUNT_1_BIT;
  img_info.tiling = VK_IMAGE_TILING_OPTIMAL;
  img_info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  img_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  img_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

  bool ok = (vkCreateImage(ctx.device, &img_info, nullptr, &entry.image) == VK_SUCCESS);
  if (ok) {
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(ctx.device, entry.image, &req);
    const std::uint32_t mem_type =
        ctx.find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = mem_type;
    ok = (mem_type != UINT32_MAX &&
          vkAllocateMemory(ctx.device, &ai, nullptr, &entry.memory) == VK_SUCCESS &&
          vkBindImageMemory(ctx.device, entry.image, entry.memory, 0) == VK_SUCCESS);
  }
  if (ok) {
    VkImageViewCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = entry.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_3D;
    vi.format = fmt;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = 1;
    vi.subresourceRange.layerCount = 1;
    ok = (vkCreateImageView(ctx.device, &vi, nullptr, &entry.view) == VK_SUCCESS);
  }

  VkCommandPool pool = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  if (ok) {
    VkCommandPoolCreateInfo cp{};
    cp.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cp.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    cp.queueFamilyIndex = ctx.graphics_queue_family;
    VkFenceCreateInfo fi{};
    fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    ok = (vkCreateCommandPool(ctx.device, &cp, nullptr, &pool) == VK_SUCCESS &&
          vkCreateFence(ctx.device, &fi, nullptr, &fence) == VK_SUCCESS);
    if (ok) {
      VkCommandBufferAllocateInfo cba{};
      cba.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
      cba.commandPool = pool;
      cba.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
      cba.commandBufferCount = 1;
      ok = (vkAllocateCommandBuffers(ctx.device, &cba, &cmd) == VK_SUCCESS);
    }
  }
  if (ok) {
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    ok = (vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS);
    if (ok) {
      vk_cmd_transition_image(cmd, entry.image, VK_IMAGE_LAYOUT_UNDEFINED,
                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                              VK_ACCESS_TRANSFER_WRITE_BIT);
      VkBufferImageCopy copy{};
      copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      copy.imageSubresource.layerCount = 1;
      copy.imageExtent = {edge, edge, edge};
      vkCmdCopyBufferToImage(cmd, staging, entry.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                             &copy);
      vk_cmd_transition_image(cmd, entry.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, dst_stage,
                              VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
      ok = (vkEndCommandBuffer(cmd) == VK_SUCCESS);
    }
    if (ok) {
      VkSubmitInfo si{};
      si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
      si.commandBufferCount = 1;
      si.pCommandBuffers = &cmd;
      std::lock_guard<std::mutex> qlock(ctx.queue_mutex);
      ok = (vkQueueSubmit(ctx.graphics_queue, 1, &si, fence) == VK_SUCCESS);
    }
    if (ok) {
      ok = (vkWaitForFences(ctx.device, 1, &fence, VK_TRUE, 2'000'000'000ULL) == VK_SUCCESS);
    }
  }

  if (fence != VK_NULL_HANDLE) vkDestroyFence(ctx.device, fence, nullptr);
  if (pool != VK_NULL_HANDLE) vkDestroyCommandPool(ctx.device, pool, nullptr);
  vkDestroyBuffer(ctx.device, staging, nullptr);
  vkFreeMemory(ctx.device, staging_mem, nullptr);

  if (!ok) {
    vk_destroy_lut3d_entry(ctx.device, entry);
    return false;
  }
  out = entry;
  return true;
}

bool vk_ensure_cmd_slot(VkDevice device, std::uint32_t queue_family, VkCommandPool& cmd_pool,
                        VkCommandBuffer& cmd, VkFence& fence) noexcept {
  if (cmd_pool != VK_NULL_HANDLE) {
    return true;
  }
  VkCommandPoolCreateInfo pool_info{};
  pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
  pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pool_info.queueFamilyIndex = queue_family;
  if (vkCreateCommandPool(device, &pool_info, nullptr, &cmd_pool) != VK_SUCCESS) {
    return false;
  }
  VkCommandBufferAllocateInfo alloc_info{};
  alloc_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
  alloc_info.commandPool = cmd_pool;
  alloc_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  alloc_info.commandBufferCount = 1;
  if (vkAllocateCommandBuffers(device, &alloc_info, &cmd) != VK_SUCCESS) {
    return false;
  }
  VkFenceCreateInfo fence_info{};
  fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
  return vkCreateFence(device, &fence_info, nullptr, &fence) == VK_SUCCESS;
}

void vk_destroy_mapped_buffer(VkDevice device, VkBuffer& buffer, VkDeviceMemory& memory,
                              void*& mapped, VkDeviceSize& capacity) noexcept {
  if (mapped != nullptr && memory != VK_NULL_HANDLE) {
    vkUnmapMemory(device, memory);
    mapped = nullptr;
  }
  if (buffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(device, buffer, nullptr);
    buffer = VK_NULL_HANDLE;
  }
  if (memory != VK_NULL_HANDLE) {
    vkFreeMemory(device, memory, nullptr);
    memory = VK_NULL_HANDLE;
  }
  capacity = 0;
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

}  // namespace yacut::platform::vulkan
