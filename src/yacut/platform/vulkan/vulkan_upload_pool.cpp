// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/pixel_pack_utils.hpp"
#include "yacut/platform/vulkan/vulkan_internal.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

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

using core::chroma_dimensions;
using core::is_10bit_yuv;
using core::is_2plane_yuv;
using core::is_3plane_yuv;
using core::is_4plane_yuva;
using core::is_planar_yuv_format;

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
               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                   VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
               storage->readback_buffer, storage->readback_memory) ||
           ctx->create_buffer(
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

bool VulkanGpuContext::Impl::ensure_upload_slot(UploadSlot& slot,
                                                VkDeviceSize required_bytes) noexcept {
  if (!vk_ensure_cmd_slot(device, graphics_queue_family, slot.cmd_pool, slot.cmd, slot.fence)) {
    return false;
  }
  if (slot.buffer != VK_NULL_HANDLE && slot.capacity >= required_bytes) {
    return true;
  }
  vk_destroy_mapped_buffer(device, slot.buffer, slot.memory, slot.mapped, slot.capacity);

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
  const std::uint64_t seq = ++pool_access_seq;
  for (PoolEntry& entry : pools) {
    if (entry.descriptor == descriptor) {
      entry.last_used_seq = seq;
      return *entry.pool;
    }
  }
  pools.push_back(PoolEntry{
      descriptor,
      std::make_unique<core::FrameBufferPool>(pool_texture_traits(this, descriptor), 16), seq});
  if (pools.size() > kMaxTexturePools) {
    std::vector<std::uint64_t> seqs;
    seqs.reserve(pools.size());
    for (const PoolEntry& entry : pools) {
      seqs.push_back(entry.last_used_seq);
    }
    const auto nth = seqs.begin() + static_cast<std::ptrdiff_t>(pools.size() - kMaxTexturePools);
    std::nth_element(seqs.begin(), nth, seqs.end());
    const std::uint64_t cutoff = *nth;
    for (PoolEntry& entry : pools) {
      if (entry.last_used_seq < cutoff && entry.pool && entry.pool->retained_count() > 0U) {
        entry.pool->clear_retained();
      }
    }
  }
  return *pools.back().pool;
}

}  // namespace yacut::platform::vulkan
