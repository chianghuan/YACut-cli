// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/vulkan/vulkan_swapchain.hpp"
#include "yacut/core/present_geometry.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <type_traits>
#include <vector>

#include "yacut/core/color_math.hpp"
#include "yacut/core/hdr_display_policy.hpp"
#include "yacut/platform/vulkan/vulkan_internal.hpp"
#include "present_frag_spv.hpp"
#include "present_vert_spv.hpp"

namespace yacut::platform::vulkan {
namespace {

template <typename HandleT>
HandleT handle_from_u64(std::uint64_t raw) noexcept {
  if constexpr (std::is_pointer_v<HandleT>) {
    // NOLINTNEXTLINE(performance-no-int-to-ptr) — opaque VkSurfaceKHR passed across C++ ABI as uint64_t
    return reinterpret_cast<HandleT>(static_cast<std::uintptr_t>(raw));
  } else {
    return static_cast<HandleT>(raw);
  }
}

#if defined(__ANDROID__) || defined(__OHOS__)
template <typename HandleT>
std::uint64_t handle_to_u64(HandleT handle) noexcept {
  if constexpr (std::is_pointer_v<HandleT>) {
    return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(handle));
  } else {
    return static_cast<std::uint64_t>(handle);
  }
}
#endif

struct PresentPushConstants {
  float rect_norm[4];
  std::uint32_t apply_gamut;
  std::uint32_t is_overlay;
  float lut_size;
  std::uint32_t color_flags;  // bit0: src_is_linear; bits1..2: dst_mode; bit3: odt_shaper; bit4: sub_enabled
  float gamut_row0[4];
  float gamut_row1[4];
  float gamut_row2[4];
  float odt_domain_min[4];      // xyz = domain_min, w = odt_lut_size (>1.0 启用 ODT LUT)
  float odt_domain_inv_span[4]; // xyz = 1 / (domain_max - domain_min), w = sub_ref_white_nits
  float sub_rect_uv[4];         // (u0, v0, du, dv) in video UV [0, 1] space
};
static_assert(sizeof(PresentPushConstants) == 128);

void set_gamut_matrix(PresentPushConstants& pc, const core::color_math::Mat3& gm) noexcept {
  pc.apply_gamut = 1U;
  pc.gamut_row0[0] = gm.m[0][0];
  pc.gamut_row0[1] = gm.m[0][1];
  pc.gamut_row0[2] = gm.m[0][2];
  pc.gamut_row1[0] = gm.m[1][0];
  pc.gamut_row1[1] = gm.m[1][1];
  pc.gamut_row1[2] = gm.m[1][2];
  pc.gamut_row2[0] = gm.m[2][0];
  pc.gamut_row2[1] = gm.m[2][1];
  pc.gamut_row2[2] = gm.m[2][2];
}

constexpr std::size_t kFramesInFlight = 2;

}  // namespace

struct VulkanSwapchain::Impl {
  struct PresentSync {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkDescriptorPool desc_pool = VK_NULL_HANDLE;
    VkSemaphore image_available = VK_NULL_HANDLE;
    VkSemaphore render_finished = VK_NULL_HANDLE;
    VkFence in_flight = VK_NULL_HANDLE;
    core::FrameRef held_video;
    core::FrameRef held_subtitle;
    std::vector<VulkanPlane> retired_planes;
  };

  Impl(VulkanGpuContext& context, std::uint64_t surface_handle, VulkanSwapchainOptions options)
      : owner_ctx(&context),
        ctx_impl(context.impl()),
        surface(handle_from_u64<VkSurfaceKHR>(surface_handle)),
        prefer_hdr_output(options.prefer_hdr_output) {
    if (!context.swapchain_supported() || ctx_impl == nullptr || surface == VK_NULL_HANDLE) {
      return;
    }
    VkBool32 present_supported = VK_FALSE;
    if (vkGetPhysicalDeviceSurfaceSupportKHR(ctx_impl->physical_device,
                                             ctx_impl->graphics_queue_family, surface,
                                             &present_supported) != VK_SUCCESS ||
        present_supported == VK_FALSE) {
      return;
    }
    ready = init_static_resources();
  }

  ~Impl() { destroy(); }

  bool init_static_resources() {
    VkDevice dev = ctx_impl->device;

    VkSamplerCreateInfo s_info{};
    s_info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    s_info.magFilter = VK_FILTER_LINEAR;
    s_info.minFilter = VK_FILTER_LINEAR;
    s_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    s_info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    s_info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    s_info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(dev, &s_info, nullptr, &sampler) != VK_SUCCESS) {
      return false;
    }

    VkDescriptorSetLayoutBinding bindings[4]{};
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    bindings[1].binding = 1;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    bindings[2].binding = 2;
    bindings[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[2].descriptorCount = 1;
    bindings[2].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    bindings[3].binding = 3;
    bindings[3].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[3].descriptorCount = 1;
    bindings[3].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo dsl_info{};
    dsl_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dsl_info.bindingCount = 4;
    dsl_info.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(dev, &dsl_info, nullptr, &set_layout) != VK_SUCCESS) {
      return false;
    }

    VkPushConstantRange pc_range{};
    pc_range.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pc_range.offset = 0;
    pc_range.size = sizeof(PresentPushConstants);

    VkPipelineLayoutCreateInfo pl_info{};
    pl_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pl_info.setLayoutCount = 1;
    pl_info.pSetLayouts = &set_layout;
    pl_info.pushConstantRangeCount = 1;
    pl_info.pPushConstantRanges = &pc_range;
    if (vkCreatePipelineLayout(dev, &pl_info, nullptr, &pipe_layout) != VK_SUCCESS) {
      return false;
    }

    VkCommandPoolCreateInfo cp_info{};
    cp_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cp_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cp_info.queueFamilyIndex = ctx_impl->graphics_queue_family;
    if (vkCreateCommandPool(dev, &cp_info, nullptr, &cmd_pool) != VK_SUCCESS) {
      return false;
    }

    for (std::size_t i = 0; i < kFramesInFlight; ++i) {
      VkCommandBufferAllocateInfo cb_info{};
      cb_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
      cb_info.commandPool = cmd_pool;
      cb_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
      cb_info.commandBufferCount = 1;
      if (vkAllocateCommandBuffers(dev, &cb_info, &syncs[i].cmd) != VK_SUCCESS) {
        return false;
      }

      VkDescriptorPoolSize pool_size{};
      pool_size.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      pool_size.descriptorCount = 16;
      VkDescriptorPoolCreateInfo dp_info{};
      dp_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
      dp_info.maxSets = 4;
      dp_info.poolSizeCount = 1;
      dp_info.pPoolSizes = &pool_size;
      if (vkCreateDescriptorPool(dev, &dp_info, nullptr, &syncs[i].desc_pool) != VK_SUCCESS) {
        return false;
      }

      VkSemaphoreCreateInfo sem_info{};
      sem_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
      if (vkCreateSemaphore(dev, &sem_info, nullptr, &syncs[i].image_available) != VK_SUCCESS ||
          vkCreateSemaphore(dev, &sem_info, nullptr, &syncs[i].render_finished) != VK_SUCCESS) {
        return false;
      }

      VkFenceCreateInfo fence_info{};
      fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
      fence_info.flags = VK_FENCE_CREATE_SIGNALED_BIT;
      if (vkCreateFence(dev, &fence_info, nullptr, &syncs[i].in_flight) != VK_SUCCESS) {
        return false;
      }
    }
    // 创建 2×2×2 恒等 3D LUT 占位纹理，确保 binding 1 始终有效（即使直通模式不采样）。
    const std::array<std::uint16_t, std::size_t{2} * 2 * 2 * 4> identity_lut = {
        0, 0, 0, 65535,         65535, 0, 0, 65535,
        0, 65535, 0, 65535,     65535, 65535, 0, 65535,
        0, 0, 65535, 65535,     65535, 0, 65535, 65535,
        0, 65535, 65535, 65535, 65535, 65535, 65535, 65535,
    };
    if (!upload_lut3d_image(2U, identity_lut.data(), identity_lut.size() * sizeof(std::uint16_t))) {
      return false;
    }
    const float dummy_odt_rgba[4] = {0.0F, 0.0F, 0.0F, 1.0F};
    if (!vk_upload_lut3d_entry(*ctx_impl, 1U, dummy_odt_rgba, 0U,
                               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, dummy_odt_lut)) {
      return false;
    }
    const std::uint8_t dummy_sub_px[4] = {0, 0, 0, 0};
    const std::uint8_t dummy_blk_px[4] = {0, 0, 0, 255};
    if (!upload_rgba8_plane_locked(dummy_sub_plane, VK_FORMAT_R8G8B8A8_UNORM, dummy_sub_px, 1U, 1U,
                                   4U) ||
        !upload_rgba8_plane_locked(dummy_black_plane, VK_FORMAT_R8G8B8A8_UNORM, dummy_blk_px, 1U,
                                   1U, 4U)) {
      return false;
    }
    lut_generation = 0;
    has_custom_lut = false;
    return true;
  }

  struct RebuildResult {
    core::Status status{};
    bool skipped_minimized = false;
  };

  core::ErrorCode map_vk_error(VkResult res) {
    if (res == VK_ERROR_SURFACE_LOST_KHR) {
      return core::ErrorCode::surface_lost;
    }
    if (res == VK_ERROR_DEVICE_LOST) {
      if (owner_ctx != nullptr) {
        owner_ctx->mark_device_lost();
      }
      return core::ErrorCode::device_lost;
    }
    return core::ErrorCode::render_failed;
  }

  bool wait_upload_fence_locked(VkFence fence) {
    const VkResult res = vkWaitForFences(ctx_impl->device, 1, &fence, VK_TRUE, UINT64_MAX);
    if (res == VK_ERROR_DEVICE_LOST && owner_ctx != nullptr) {
      owner_ctx->mark_device_lost();
    }
    return res == VK_SUCCESS;
  }

  void destroy_plane(VulkanPlane& p) noexcept {
    if (ctx_impl == nullptr || ctx_impl->device == VK_NULL_HANDLE) {
      return;
    }
    VkDevice dev = ctx_impl->device;
    if (p.view != VK_NULL_HANDLE) vkDestroyImageView(dev, p.view, nullptr);
    if (p.image != VK_NULL_HANDLE) vkDestroyImage(dev, p.image, nullptr);
    if (p.memory != VK_NULL_HANDLE) vkFreeMemory(dev, p.memory, nullptr);
    p = {};
  }

  bool upload_rgba8_plane_locked(VulkanPlane& plane, VkFormat vk_fmt, const std::uint8_t* pixels,
                                 std::uint32_t w, std::uint32_t h,
                                 std::size_t src_stride) {
    if (ctx_impl == nullptr || ctx_impl->device == VK_NULL_HANDLE || pixels == nullptr || w == 0 ||
        h == 0) {
      return false;
    }
    const std::size_t row_bytes = static_cast<std::size_t>(w) * 4U;
    const std::size_t eff_stride = (src_stride == 0) ? row_bytes : src_stride;
    if (eff_stride < row_bytes) {
      return false;
    }
    ctx_impl->flush_active_batch();
    std::lock_guard<std::mutex> qlock(ctx_impl->queue_mutex);
    if (plane.image == VK_NULL_HANDLE || plane.width != w || plane.height != h ||
        plane.format != vk_fmt) {
      if (plane.image != VK_NULL_HANDLE) {
        // 延迟到上一帧 in_flight fence 完成后销毁，避免字幕切句换尺寸时调用 vkDeviceWaitIdle 停顿整条 GPU 管线。
        const std::size_t prev_slot = (frame_cursor + kFramesInFlight - 1U) % kFramesInFlight;
        syncs[prev_slot].retired_planes.push_back(plane);
        plane = {};
      }
      if (!ctx_impl->create_image_plane(
              vk_fmt, w, h, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, plane)) {
        return false;
      }
    }
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(row_bytes) * h;
    auto* slot = ctx_impl->acquire_upload_slot_locked(bytes);
    if (slot == nullptr) {
      return false;
    }
    if (eff_stride == row_bytes) {
      std::memcpy(slot->mapped, pixels, static_cast<std::size_t>(bytes));
    } else {
      auto* dst = static_cast<std::uint8_t*>(slot->mapped);
      for (std::uint32_t y = 0; y < h; ++y) {
        std::memcpy(dst + static_cast<std::size_t>(y) * row_bytes,
                    pixels + static_cast<std::size_t>(y) * eff_stride, row_bytes);
      }
    }
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(slot->cmd, &bi) != VK_SUCCESS) {
      return false;
    }
    vk_cmd_transition_image(slot->cmd, plane.image, VK_IMAGE_LAYOUT_UNDEFINED,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkBufferImageCopy region{};
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.layerCount = 1;
    region.imageExtent = {w, h, 1};
    vkCmdCopyBufferToImage(slot->cmd, slot->buffer, plane.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    vk_cmd_transition_image(slot->cmd, plane.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    plane.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    if (vkEndCommandBuffer(slot->cmd) != VK_SUCCESS) {
      return false;
    }
    vkResetFences(ctx_impl->device, 1, &slot->fence);
    const std::uint64_t wait_seq = ctx_impl->last_timeline_seq_locked();
    return ctx_impl->submit_locked(slot->cmd, slot->fence, wait_seq,
                                   ctx_impl->next_timeline_seq_locked()) &&
           wait_upload_fence_locked(slot->fence);
  }

  VkImageView resolve_subtitle_locked(const hal::SubtitleOverlayDesc* sub,
                                      std::uint64_t& sub_seq,
                                      core::FrameRef& held_sub) {
    sub_seq = 0;
    held_sub.reset();
    if (sub == nullptr) {
      return dummy_sub_plane.view;
    }
    if (!sub->texture.valid() && sub->cpu_pixels == nullptr) {
      if (sub->generation != 0 && sub_upload_gen == sub->generation &&
          sub_upload_plane.view != VK_NULL_HANDLE && sub_upload_plane.width == sub->src_width &&
          sub_upload_plane.height == sub->src_height) {
        return sub_upload_plane.view;
      }
      return dummy_sub_plane.view;
    }
    if (!sub->valid()) {
      return dummy_sub_plane.view;
    }
    if (sub->texture.valid()) {
      const auto* gtex = sub->texture.as<hal::GpuTexture>();
      if (gtex != nullptr && gtex->kind == hal::TextureKind::native_texture) {
        const auto* st = hal::texture_storage_cast<VulkanTextureStorage>(sub->texture.payload());
        if (st != nullptr && st->plane_count > 0 && st->planes[0].view != VK_NULL_HANDLE) {
          sub_seq = sub->texture.sync().seq;
          held_sub = sub->texture;
          return st->planes[0].view;
        }
      } else if (gtex != nullptr && gtex->kind == hal::TextureKind::cpu_buffer &&
                 gtex->native_texture != nullptr) {
        const VkFormat fmt = (gtex->format == hal::PixelFormat::bgra8) ? VK_FORMAT_B8G8R8A8_UNORM
                                                                       : VK_FORMAT_R8G8B8A8_UNORM;
        const bool cached = (sub->generation != 0 && sub_upload_gen == sub->generation &&
                             sub_upload_plane.view != VK_NULL_HANDLE &&
                             sub_upload_plane.width == gtex->width &&
                             sub_upload_plane.height == gtex->height &&
                             sub_upload_plane.format == fmt);
        if (cached || upload_rgba8_plane_locked(
                          sub_upload_plane, fmt,
                          static_cast<const std::uint8_t*>(gtex->native_texture), gtex->width,
                          gtex->height, 0)) {
          sub_upload_gen = sub->generation;
          return sub_upload_plane.view;
        }
      }
    } else if (sub->cpu_pixels != nullptr) {
      const VkFormat fmt = (sub->format == hal::PixelFormat::bgra8) ? VK_FORMAT_B8G8R8A8_UNORM
                                                                    : VK_FORMAT_R8G8B8A8_UNORM;
      const bool cached = (sub->generation != 0 && sub_upload_gen == sub->generation &&
                           sub_upload_plane.view != VK_NULL_HANDLE &&
                           sub_upload_plane.width == sub->src_width &&
                           sub_upload_plane.height == sub->src_height &&
                           sub_upload_plane.format == fmt);
      if (cached || upload_rgba8_plane_locked(sub_upload_plane, fmt, sub->cpu_pixels,
                                              sub->src_width, sub->src_height, sub->src_stride)) {
        sub_upload_gen = sub->generation;
        return sub_upload_plane.view;
      }
    }
    return dummy_sub_plane.view;
  }

  VkImageView sync_odt_lut_locked() {
    if (!pending_odt_lut || !pending_odt_lut->valid()) {
      return dummy_odt_lut.view;
    }
    if (active_odt_lut.view != VK_NULL_HANDLE &&
        active_odt_lut.hash == pending_odt_lut->hash &&
        active_odt_lut.edge_size == pending_odt_lut->edge_size) {
      return active_odt_lut.view;
    }
    if (active_odt_lut.view != VK_NULL_HANDLE) {
      {
        std::lock_guard<std::mutex> qlock(ctx_impl->queue_mutex);
        vkDeviceWaitIdle(ctx_impl->device);
      }
      vk_destroy_lut3d_entry(ctx_impl->device, active_odt_lut);
    }
    if (!vk_upload_lut3d_entry(*ctx_impl, pending_odt_lut->edge_size, pending_odt_lut->rgba.data(),
                               pending_odt_lut->hash, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                               active_odt_lut)) {
      return dummy_odt_lut.view;
    }
    return active_odt_lut.view;
  }

  void destroy_lut3d_image() noexcept {
    if (ctx_impl == nullptr || ctx_impl->device == VK_NULL_HANDLE) {
      return;
    }
    VkDevice dev = ctx_impl->device;
    if (lut_view != VK_NULL_HANDLE) {
      vkDestroyImageView(dev, lut_view, nullptr);
      lut_view = VK_NULL_HANDLE;
    }
    if (lut_image != VK_NULL_HANDLE) {
      vkDestroyImage(dev, lut_image, nullptr);
      lut_image = VK_NULL_HANDLE;
    }
    if (lut_memory != VK_NULL_HANDLE) {
      vkFreeMemory(dev, lut_memory, nullptr);
      lut_memory = VK_NULL_HANDLE;
    }
    lut_size = 0;
    lut_generation = 0;
    has_custom_lut = false;
  }

  bool upload_lut3d_image(std::uint32_t size, const std::uint16_t* rgba16,
                          std::size_t byte_size) {
    if (ctx_impl == nullptr || ctx_impl->device == VK_NULL_HANDLE || size < 2U ||
        rgba16 == nullptr) {
      return false;
    }
    VkDevice dev = ctx_impl->device;
    ctx_impl->flush_active_batch();
    std::lock_guard<std::mutex> qlock(ctx_impl->queue_mutex);

    if (lut_image == VK_NULL_HANDLE || lut_size != size) {
      vkDeviceWaitIdle(dev);
      destroy_lut3d_image();

      VkImageCreateInfo img_info{};  // NOLINT(bugprone-invalid-enum-default-initialization)
      img_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
      img_info.imageType = VK_IMAGE_TYPE_3D;
      img_info.format = VK_FORMAT_R16G16B16A16_UNORM;
      img_info.extent = {size, size, size};
      img_info.mipLevels = 1;
      img_info.arrayLayers = 1;
      img_info.samples = VK_SAMPLE_COUNT_1_BIT;
      img_info.tiling = VK_IMAGE_TILING_OPTIMAL;
      img_info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
      img_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
      img_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      if (vkCreateImage(dev, &img_info, nullptr, &lut_image) != VK_SUCCESS) {
        return false;
      }

      VkMemoryRequirements req{};
      vkGetImageMemoryRequirements(dev, lut_image, &req);
      const std::uint32_t mem_idx =
          ctx_impl->find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      if (mem_idx == UINT32_MAX) {
        destroy_lut3d_image();
        return false;
      }
      VkMemoryAllocateInfo alloc{};
      alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
      alloc.allocationSize = req.size;
      alloc.memoryTypeIndex = mem_idx;
      if (vkAllocateMemory(dev, &alloc, nullptr, &lut_memory) != VK_SUCCESS ||
          vkBindImageMemory(dev, lut_image, lut_memory, 0) != VK_SUCCESS) {
        destroy_lut3d_image();
        return false;
      }

      VkImageViewCreateInfo iv_info{};
      iv_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
      iv_info.image = lut_image;
      iv_info.viewType = VK_IMAGE_VIEW_TYPE_3D;
      iv_info.format = VK_FORMAT_R16G16B16A16_UNORM;
      iv_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      iv_info.subresourceRange.levelCount = 1;
      iv_info.subresourceRange.layerCount = 1;
      if (vkCreateImageView(dev, &iv_info, nullptr, &lut_view) != VK_SUCCESS) {
        destroy_lut3d_image();
        return false;
      }
      lut_size = size;
    }

    auto* slot = ctx_impl->acquire_upload_slot_locked(static_cast<VkDeviceSize>(byte_size));
    if (slot == nullptr) {
      return false;
    }
    std::memcpy(slot->mapped, rgba16, byte_size);

    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(slot->cmd, &bi) != VK_SUCCESS) {
      return false;
    }
    vk_cmd_transition_image(slot->cmd, lut_image, VK_IMAGE_LAYOUT_UNDEFINED,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);

    VkBufferImageCopy region{};
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.layerCount = 1;
    region.imageExtent = {size, size, size};
    vkCmdCopyBufferToImage(slot->cmd, slot->buffer, lut_image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    vk_cmd_transition_image(slot->cmd, lut_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

    if (vkEndCommandBuffer(slot->cmd) != VK_SUCCESS) {
      return false;
    }
    vkResetFences(dev, 1, &slot->fence);
    const std::uint64_t wait_seq = ctx_impl->last_timeline_seq_locked();
    return ctx_impl->submit_locked(slot->cmd, slot->fence, wait_seq,
                                   ctx_impl->next_timeline_seq_locked()) &&
           wait_upload_fence_locked(slot->fence);
  }

  void maybe_upload_display_lut(const DisplayColorTransform& display_color) {
    if (!display_color.has_lut()) {
      has_custom_lut = false;
      return;
    }
    if (has_custom_lut && lut_generation == display_color.lut_generation &&
        lut_size == display_color.lut_size) {
      return;
    }
    const std::size_t bytes = display_color.lut_rgba16->size() * sizeof(std::uint16_t);
    if (upload_lut3d_image(display_color.lut_size, display_color.lut_rgba16->data(), bytes)) {
      lut_generation = display_color.lut_generation;
      has_custom_lut = true;
    }
  }

  void destroy_swapchain_only() noexcept {
    if (ctx_impl == nullptr || ctx_impl->device == VK_NULL_HANDLE) {
      return;
    }
    VkDevice dev = ctx_impl->device;
    for (VkFramebuffer fb : framebuffers) {
      if (fb != VK_NULL_HANDLE) vkDestroyFramebuffer(dev, fb, nullptr);
    }
    framebuffers.clear();
    for (VkImageView iv : image_views) {
      if (iv != VK_NULL_HANDLE) vkDestroyImageView(dev, iv, nullptr);
    }
    image_views.clear();
    images.clear();
    if (pipe_video != VK_NULL_HANDLE) {
      vkDestroyPipeline(dev, pipe_video, nullptr);
      pipe_video = VK_NULL_HANDLE;
    }
    if (pipe_overlay != VK_NULL_HANDLE) {
      vkDestroyPipeline(dev, pipe_overlay, nullptr);
      pipe_overlay = VK_NULL_HANDLE;
    }
    if (render_pass != VK_NULL_HANDLE) {
      vkDestroyRenderPass(dev, render_pass, nullptr);
      render_pass = VK_NULL_HANDLE;
    }
    if (swapchain != VK_NULL_HANDLE) {
      vkDestroySwapchainKHR(dev, swapchain, nullptr);
      swapchain = VK_NULL_HANDLE;
    }
    extent = {0, 0};
  }

  void destroy_overlay_image() noexcept {
    if (ctx_impl == nullptr || ctx_impl->device == VK_NULL_HANDLE) {
      return;
    }
    VkDevice dev = ctx_impl->device;
    if (overlay_plane.view != VK_NULL_HANDLE) {
      vkDestroyImageView(dev, overlay_plane.view, nullptr);
      overlay_plane.view = VK_NULL_HANDLE;
    }
    if (overlay_plane.image != VK_NULL_HANDLE) {
      vkDestroyImage(dev, overlay_plane.image, nullptr);
      overlay_plane.image = VK_NULL_HANDLE;
    }
    if (overlay_plane.memory != VK_NULL_HANDLE) {
      vkFreeMemory(dev, overlay_plane.memory, nullptr);
      overlay_plane.memory = VK_NULL_HANDLE;
    }
    overlay_plane.width = 0;
    overlay_plane.height = 0;
    overlay_generation = 0;
    has_overlay_uploaded = false;
  }

  void release_cached_frame() noexcept {
    try {
      std::lock_guard<std::mutex> lock(present_mutex);
      if (ctx_impl != nullptr && ctx_impl->device != VK_NULL_HANDLE) {
        ctx_impl->flush_active_batch();
        std::lock_guard<std::mutex> qlock(ctx_impl->queue_mutex);
        vkDeviceWaitIdle(ctx_impl->device);
      }
      last_video_frame.reset();
      has_last_subtitle = false;
      last_subtitle = {};
      for (PresentSync& s : syncs) {
        s.held_video.reset();
        s.held_subtitle.reset();
      }
    } catch (...) {
      return;
    }
  }

  void destroy() noexcept {
    try {
      std::lock_guard<std::mutex> lock(present_mutex);
      if (destroyed) {
        return;
      }
      destroyed = true;
      ready = false;
      if (ctx_impl == nullptr || ctx_impl->device == VK_NULL_HANDLE) {
        return;
      }
      VkDevice dev = ctx_impl->device;
      ctx_impl->flush_active_batch();
      {
        std::lock_guard<std::mutex> qlock(ctx_impl->queue_mutex);
        vkDeviceWaitIdle(dev);
      }
      last_video_frame.reset();
      has_last_subtitle = false;
      last_subtitle = {};
      for (PresentSync& s : syncs) {
        s.held_video.reset();
        s.held_subtitle.reset();
        for (auto& rp : s.retired_planes) {
          destroy_plane(rp);
        }
        s.retired_planes.clear();
        if (s.in_flight != VK_NULL_HANDLE) {
          vkDestroyFence(dev, s.in_flight, nullptr);
          s.in_flight = VK_NULL_HANDLE;
        }
        if (s.image_available != VK_NULL_HANDLE) {
          vkDestroySemaphore(dev, s.image_available, nullptr);
          s.image_available = VK_NULL_HANDLE;
        }
        if (s.render_finished != VK_NULL_HANDLE) {
          vkDestroySemaphore(dev, s.render_finished, nullptr);
          s.render_finished = VK_NULL_HANDLE;
        }
        if (s.desc_pool != VK_NULL_HANDLE) {
          vkDestroyDescriptorPool(dev, s.desc_pool, nullptr);
          s.desc_pool = VK_NULL_HANDLE;
        }
      }
      destroy_lut3d_image();
      vk_destroy_lut3d_entry(dev, active_odt_lut);
      vk_destroy_lut3d_entry(dev, dummy_odt_lut);
      pending_odt_lut.reset();
      destroy_overlay_image();
      destroy_plane(sub_upload_plane);
      destroy_plane(dummy_sub_plane);
      destroy_plane(dummy_black_plane);
      sub_upload_gen = 0;
      destroy_swapchain_only();
      if (cmd_pool != VK_NULL_HANDLE) {
        vkDestroyCommandPool(dev, cmd_pool, nullptr);
        cmd_pool = VK_NULL_HANDLE;
      }
      if (pipe_layout != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(dev, pipe_layout, nullptr);
        pipe_layout = VK_NULL_HANDLE;
      }
      if (set_layout != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(dev, set_layout, nullptr);
        set_layout = VK_NULL_HANDLE;
      }
      if (sampler != VK_NULL_HANDLE) {
        vkDestroySampler(dev, sampler, nullptr);
        sampler = VK_NULL_HANDLE;
      }
    } catch (...) {
      destroyed = true;
      ready = false;
      return;
    }
  }

  void apply_hdr_metadata_locked(const std::optional<hal::HdrStaticMetadata>& meta) noexcept {
#if defined(VK_EXT_hdr_metadata)
    if (ctx_impl == nullptr || !ctx_impl->has_hdr_metadata || swapchain == VK_NULL_HANDLE ||
        active_mode != core::HdrDisplayMode::hdr10_pq) {
      return;
    }
    auto set_hdr_metadata = reinterpret_cast<PFN_vkSetHdrMetadataEXT>(
        vkGetDeviceProcAddr(ctx_impl->device, "vkSetHdrMetadataEXT"));
    if (set_hdr_metadata == nullptr) {
      return;
    }
    VkHdrMetadataEXT vk_meta{};
    vk_meta.sType = VK_STRUCTURE_TYPE_HDR_METADATA_EXT;
    // 默认 BT.2020 原色 + D65 白点（ITU-R BT.2100），若流级携带静态元数据则优先采用。
    vk_meta.displayPrimaryRed = {0.708F, 0.292F};
    vk_meta.displayPrimaryGreen = {0.170F, 0.797F};
    vk_meta.displayPrimaryBlue = {0.131F, 0.046F};
    vk_meta.whitePoint = {0.3127F, 0.3290F};
    vk_meta.maxLuminance = 1000.0F;
    vk_meta.minLuminance = 0.005F;
    vk_meta.maxContentLightLevel = 1000.0F;
    vk_meta.maxFrameAverageLightLevel = 400.0F;
    if (meta.has_value()) {
      if (meta->mastering_max_luminance > 0.0F) {
        vk_meta.maxLuminance = meta->mastering_max_luminance;
      }
      if (meta->mastering_min_luminance > 0.0F) {
        vk_meta.minLuminance = meta->mastering_min_luminance;
      }
      if (meta->max_content_light_level > 0.0F) {
        vk_meta.maxContentLightLevel = meta->max_content_light_level;
      }
      if (meta->max_frame_average_light_level > 0.0F) {
        vk_meta.maxFrameAverageLightLevel = meta->max_frame_average_light_level;
      }
    }
    set_hdr_metadata(ctx_impl->device, 1, &swapchain, &vk_meta);
#else
    (void)meta;
#endif
  }

  RebuildResult rebuild_swapchain(std::uint32_t width, std::uint32_t height,
                                  bool want_hdr) {
    VkDevice dev = ctx_impl->device;
    VkPhysicalDevice phys = ctx_impl->physical_device;

    // 先查询表面能力：若窗口最小化 / 0x0 尺寸则静默跳过，严禁先销毁已有 SwapChain 与管线。
    VkSurfaceCapabilitiesKHR caps{};  // NOLINT(bugprone-invalid-enum-default-initialization)
    const VkResult caps_res = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface, &caps);
    if (caps_res != VK_SUCCESS) {
      return {map_vk_error(caps_res), false};
    }
    VkExtent2D target_extent{};
    if (caps.currentExtent.width != UINT32_MAX) {
      target_extent = caps.currentExtent;
    } else {
      target_extent.width = std::clamp(width, caps.minImageExtent.width, caps.maxImageExtent.width);
      target_extent.height =
          std::clamp(height, caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    if (target_extent.width == 0 || target_extent.height == 0) {
      return {{}, true};
    }

    std::uint32_t fmt_count = 0;
    VkResult fmt_res = vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &fmt_count, nullptr);
    if (fmt_res != VK_SUCCESS) {
      return {map_vk_error(fmt_res), false};
    }
    if (fmt_count == 0) {
      return {core::ErrorCode::render_failed, false};
    }
    std::vector<VkSurfaceFormatKHR> formats(fmt_count);
    fmt_res = vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &fmt_count, formats.data());
    if (fmt_res != VK_SUCCESS) {
      return {map_vk_error(fmt_res), false};
    }

    std::uint32_t pm_count = 0;
    VkResult pm_res =
        vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &pm_count, nullptr);
    if (pm_res == VK_ERROR_SURFACE_LOST_KHR || pm_res == VK_ERROR_DEVICE_LOST) {
      return {map_vk_error(pm_res), false};
    }
    std::vector<VkPresentModeKHR> modes(pm_count);
    if (pm_count > 0) {
      pm_res = vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &pm_count, modes.data());
      if (pm_res == VK_ERROR_SURFACE_LOST_KHR || pm_res == VK_ERROR_DEVICE_LOST) {
        return {map_vk_error(pm_res), false};
      }
    }

    VkResult idle_res = VK_SUCCESS;
    {
      std::lock_guard<std::mutex> qlock(ctx_impl->queue_mutex);
      idle_res = vkDeviceWaitIdle(dev);
    }
    if (idle_res == VK_ERROR_DEVICE_LOST) {
      return {map_vk_error(idle_res), false};
    }
    destroy_swapchain_only();
    extent = target_extent;

    std::vector<core::VulkanSurfaceFormatCandidate> candidates;
    candidates.reserve(formats.size());
    for (const VkSurfaceFormatKHR& f : formats) {
      candidates.push_back(core::VulkanSurfaceFormatCandidate{
          static_cast<std::uint32_t>(f.format), static_cast<std::uint32_t>(f.colorSpace)});
    }
    const core::VulkanSwapchainFormatChoice choice = core::select_vulkan_swapchain_format(
        candidates, want_hdr, ctx_impl->has_swapchain_colorspace);
    VkSurfaceFormatKHR chosen = formats[0];
    if (choice.valid) {
      chosen.format = static_cast<VkFormat>(choice.format);
      chosen.colorSpace = static_cast<VkColorSpaceKHR>(choice.color_space);
    }
    swapchain_format = chosen.format;
    active_mode = choice.valid ? choice.mode : core::HdrDisplayMode::sdr;
    requested_hdr_mode = want_hdr;

    VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
    for (VkPresentModeKHR m : modes) {
      if (m == VK_PRESENT_MODE_MAILBOX_KHR) {
        present_mode = m;
        break;
      }
    }

    std::uint32_t image_count = caps.minImageCount + 1U;
    if (caps.maxImageCount > 0 && image_count > caps.maxImageCount) {
      image_count = caps.maxImageCount;
    }

    VkCompositeAlphaFlagBitsKHR composite_alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if ((caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) == 0U) {
      if ((caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) != 0U) {
        composite_alpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
      } else if ((caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR) != 0U) {
        composite_alpha = VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
      } else if ((caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR) != 0U) {
        composite_alpha = VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR;
      }
    }

    VkSwapchainCreateInfoKHR sc_info{};  // NOLINT(bugprone-invalid-enum-default-initialization)
    sc_info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sc_info.surface = surface;
    sc_info.minImageCount = image_count;
    sc_info.imageFormat = chosen.format;
    sc_info.imageColorSpace = chosen.colorSpace;
    sc_info.imageExtent = extent;
    sc_info.imageArrayLayers = 1;
    sc_info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    sc_info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
#if defined(__ANDROID__)
    sc_info.preTransform =
        ((caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) != 0U)
            ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
            : caps.currentTransform;
#else
    sc_info.preTransform = caps.currentTransform;
#endif
    sc_info.compositeAlpha = composite_alpha;
    sc_info.presentMode = present_mode;
    sc_info.clipped = VK_TRUE;

    const VkResult sc_res = vkCreateSwapchainKHR(dev, &sc_info, nullptr, &swapchain);
    if (sc_res != VK_SUCCESS) {
      destroy_swapchain_only();
      return {map_vk_error(sc_res), false};
    }
    if (active_mode == core::HdrDisplayMode::hdr10_pq) {
      apply_hdr_metadata_locked(last_hdr_metadata);
    }

    std::uint32_t actual_count = 0;
    VkResult img_res = vkGetSwapchainImagesKHR(dev, swapchain, &actual_count, nullptr);
    if (img_res != VK_SUCCESS) {
      destroy_swapchain_only();
      return {map_vk_error(img_res), false};
    }
    if (actual_count == 0) {
      destroy_swapchain_only();
      return {core::ErrorCode::render_failed, false};
    }
    images.resize(actual_count);
    img_res = vkGetSwapchainImagesKHR(dev, swapchain, &actual_count, images.data());
    if (img_res != VK_SUCCESS) {
      destroy_swapchain_only();
      return {map_vk_error(img_res), false};
    }

    // RenderPass: clear black -> draw video + optional overlay -> PRESENT_SRC_KHR
    VkAttachmentDescription att{};  // NOLINT(bugprone-invalid-enum-default-initialization)
    att.format = swapchain_format;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    VkAttachmentReference ref{};
    ref.attachment = 0;
    ref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &ref;

    VkSubpassDependency dep{};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.srcAccessMask = 0;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo rp_info{};
    rp_info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rp_info.attachmentCount = 1;
    rp_info.pAttachments = &att;
    rp_info.subpassCount = 1;
    rp_info.pSubpasses = &subpass;
    rp_info.dependencyCount = 1;
    rp_info.pDependencies = &dep;
    const VkResult rp_res = vkCreateRenderPass(dev, &rp_info, nullptr, &render_pass);
    if (rp_res != VK_SUCCESS) {
      destroy_swapchain_only();
      return {map_vk_error(rp_res), false};
    }

    VkShaderModule vs = vk_create_shader_module(
        dev, kSpvPresentVert, sizeof(kSpvPresentVert) / sizeof(std::uint32_t));
    VkShaderModule fs = vk_create_shader_module(
        dev, kSpvPresentFrag, sizeof(kSpvPresentFrag) / sizeof(std::uint32_t));
    if (vs == VK_NULL_HANDLE || fs == VK_NULL_HANDLE) {
      if (vs != VK_NULL_HANDLE) vkDestroyShaderModule(dev, vs, nullptr);
      if (fs != VK_NULL_HANDLE) vkDestroyShaderModule(dev, fs, nullptr);
      destroy_swapchain_only();
      return {core::ErrorCode::render_failed, false};
    }

    VkResult pipe_res = VK_SUCCESS;
    auto make_present_pipe = [&](bool enable_blend) -> VkPipeline {
      // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
      std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
      stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
      stages[0].module = vs;
      stages[0].pName = "main";
      stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
      stages[1].module = fs;
      stages[1].pName = "main";

      VkPipelineVertexInputStateCreateInfo vi{};
      vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

      VkPipelineInputAssemblyStateCreateInfo ia{};
      ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
      ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;

      VkPipelineViewportStateCreateInfo vp_st{};
      vp_st.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
      vp_st.viewportCount = 1;
      vp_st.scissorCount = 1;

      VkPipelineRasterizationStateCreateInfo rs{};
      rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
      rs.polygonMode = VK_POLYGON_MODE_FILL;
      rs.cullMode = VK_CULL_MODE_NONE;
      rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
      rs.lineWidth = 1.0F;

      VkPipelineMultisampleStateCreateInfo ms{};  // NOLINT(bugprone-invalid-enum-default-initialization)
      ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
      ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

      VkPipelineColorBlendAttachmentState ba{};
      ba.colorWriteMask = static_cast<VkColorComponentFlags>(VK_COLOR_COMPONENT_R_BIT) |
                          static_cast<VkColorComponentFlags>(VK_COLOR_COMPONENT_G_BIT) |
                          static_cast<VkColorComponentFlags>(VK_COLOR_COMPONENT_B_BIT) |
                          static_cast<VkColorComponentFlags>(VK_COLOR_COMPONENT_A_BIT);
      if (enable_blend) {
        ba.blendEnable = VK_TRUE;
        ba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        ba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        ba.colorBlendOp = VK_BLEND_OP_ADD;
        ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        ba.alphaBlendOp = VK_BLEND_OP_ADD;
      }

      VkPipelineColorBlendStateCreateInfo cb{};
      cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
      cb.attachmentCount = 1;
      cb.pAttachments = &ba;

      const std::array<VkDynamicState, 2> dyn{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
      VkPipelineDynamicStateCreateInfo ds{};
      ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
      ds.dynamicStateCount = static_cast<std::uint32_t>(dyn.size());
      ds.pDynamicStates = dyn.data();

      VkGraphicsPipelineCreateInfo pi{};
      pi.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
      pi.stageCount = static_cast<std::uint32_t>(stages.size());
      pi.pStages = stages.data();
      pi.pVertexInputState = &vi;
      pi.pInputAssemblyState = &ia;
      pi.pViewportState = &vp_st;
      pi.pRasterizationState = &rs;
      pi.pMultisampleState = &ms;
      pi.pColorBlendState = &cb;
      pi.pDynamicState = &ds;
      pi.layout = pipe_layout;
      pi.renderPass = render_pass;
      pi.subpass = 0;

      VkPipeline p = VK_NULL_HANDLE;
      pipe_res = vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &pi, nullptr, &p);
      if (pipe_res != VK_SUCCESS) {
        return VK_NULL_HANDLE;
      }
      return p;
    };

    pipe_video = make_present_pipe(false);
    if (pipe_video != VK_NULL_HANDLE) {
      pipe_overlay = make_present_pipe(true);
    }
    vkDestroyShaderModule(dev, vs, nullptr);
    vkDestroyShaderModule(dev, fs, nullptr);
    if (pipe_video == VK_NULL_HANDLE || pipe_overlay == VK_NULL_HANDLE) {
      destroy_swapchain_only();
      return {map_vk_error(pipe_res), false};
    }

    image_views.resize(images.size(), VK_NULL_HANDLE);
    framebuffers.resize(images.size(), VK_NULL_HANDLE);
    for (std::size_t i = 0; i < images.size(); ++i) {
      VkImageViewCreateInfo iv_info{};
      iv_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
      iv_info.image = images[i];
      iv_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
      iv_info.format = swapchain_format;
      iv_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      iv_info.subresourceRange.baseMipLevel = 0;
      iv_info.subresourceRange.levelCount = 1;
      iv_info.subresourceRange.baseArrayLayer = 0;
      iv_info.subresourceRange.layerCount = 1;
      const VkResult iv_res = vkCreateImageView(dev, &iv_info, nullptr, &image_views[i]);
      if (iv_res != VK_SUCCESS) {
        destroy_swapchain_only();
        return {map_vk_error(iv_res), false};
      }

      VkFramebufferCreateInfo fb_info{};
      fb_info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
      fb_info.renderPass = render_pass;
      fb_info.attachmentCount = 1;
      fb_info.pAttachments = &image_views[i];
      fb_info.width = extent.width;
      fb_info.height = extent.height;
      fb_info.layers = 1;
      const VkResult fb_res = vkCreateFramebuffer(dev, &fb_info, nullptr, &framebuffers[i]);
      if (fb_res != VK_SUCCESS) {
        destroy_swapchain_only();
        return {map_vk_error(fb_res), false};
      }
    }
    return {{}, false};
  }

  void maybe_upload_overlay(const OverlayBitmap* overlay) {
    if (overlay == nullptr || overlay->bgra == nullptr || overlay->width == 0 ||
        overlay->height == 0) {
      has_overlay_uploaded = false;
      return;
    }
    if (has_overlay_uploaded && overlay->generation == overlay_generation &&
        overlay_plane.width == overlay->width && overlay_plane.height == overlay->height) {
      return;
    }

    ctx_impl->flush_active_batch();
    std::lock_guard<std::mutex> qlock(ctx_impl->queue_mutex);
    if (overlay_plane.image == VK_NULL_HANDLE || overlay_plane.width != overlay->width ||
        overlay_plane.height != overlay->height) {
      vkDeviceWaitIdle(ctx_impl->device);
      destroy_overlay_image();
      if (!ctx_impl->create_image_plane(
              VK_FORMAT_B8G8R8A8_UNORM, overlay->width, overlay->height,
              VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, overlay_plane)) {
        return;
      }
    }

    const VkDeviceSize bytes = static_cast<VkDeviceSize>(overlay->width) * overlay->height * 4U;
    auto* slot = ctx_impl->acquire_upload_slot_locked(bytes);
    if (slot == nullptr) {
      return;
    }
    std::memcpy(slot->mapped, overlay->bgra, static_cast<std::size_t>(bytes));

    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(slot->cmd, &bi) != VK_SUCCESS) {
      return;
    }
    vk_cmd_transition_image(slot->cmd, overlay_plane.image, VK_IMAGE_LAYOUT_UNDEFINED,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);

    VkBufferImageCopy region{};
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.layerCount = 1;
    region.imageExtent = {overlay->width, overlay->height, 1};
    vkCmdCopyBufferToImage(slot->cmd, slot->buffer, overlay_plane.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    vk_cmd_transition_image(slot->cmd, overlay_plane.image,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    overlay_plane.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    if (vkEndCommandBuffer(slot->cmd) != VK_SUCCESS) {
      return;
    }

    // 叠加层是一张静态图：上传后立即同步等待，后续呈现直接采样。
    vkResetFences(ctx_impl->device, 1, &slot->fence);
    const std::uint64_t wait_seq = ctx_impl->last_timeline_seq_locked();
    if (ctx_impl->submit_locked(slot->cmd, slot->fence, wait_seq,
                                ctx_impl->next_timeline_seq_locked()) &&
        wait_upload_fence_locked(slot->fence)) {
      overlay_generation = overlay->generation;
      has_overlay_uploaded = true;
    }
  }

  core::Status present_locked(const core::FrameRef& video_frame, std::uint32_t viewport_width,
                              std::uint32_t viewport_height, std::uint32_t rect_x,
                              std::uint32_t rect_y, std::uint32_t rect_w, std::uint32_t rect_h,
                              const DisplayColorTransform& display_color,
                              const OverlayBitmap* overlay,
                              const hal::SubtitleOverlayDesc* subtitle_overlay) {
    if (!ready || destroyed) {
      return core::ErrorCode::not_ready;
    }
    if (owner_ctx != nullptr && owner_ctx->device_lost()) {
      return core::ErrorCode::device_lost;
    }
    if (viewport_width == 0 || viewport_height == 0) {
      return {};
    }

    const VulkanTextureStorage* video_storage =
        video_frame.valid() ? hal::texture_storage_cast<VulkanTextureStorage>(video_frame.payload())
                            : nullptr;
    const bool want_hdr =
        prefer_hdr_output ||
        (display_color.advanced_color_active && video_storage != nullptr &&
         core::frame_prefers_hdr_passthrough(video_storage->format, video_storage->color));

    if (swapchain == VK_NULL_HANDLE || extent.width != viewport_width ||
        extent.height != viewport_height || want_hdr != requested_hdr_mode) {
      const RebuildResult rb = rebuild_swapchain(viewport_width, viewport_height, want_hdr);
      if (!rb.status.ok()) {
        return rb.status;
      }
      if (rb.skipped_minimized) {
        return {};
      }
    }

    maybe_upload_overlay(overlay);
    maybe_upload_display_lut(display_color);
    if (owner_ctx != nullptr && owner_ctx->device_lost()) {
      return core::ErrorCode::device_lost;
    }

    VkDevice dev = ctx_impl->device;
    PresentSync& sync = syncs[frame_cursor];
    const VkResult wait_res = vkWaitForFences(dev, 1, &sync.in_flight, VK_TRUE, UINT64_MAX);
    if (wait_res != VK_SUCCESS) {
      return map_vk_error(wait_res);
    }
    sync.held_video.reset();
    sync.held_subtitle.reset();
    for (auto& rp : sync.retired_planes) {
      destroy_plane(rp);
    }
    sync.retired_planes.clear();

    std::uint32_t image_index = 0;
    VkResult acq = vkAcquireNextImageKHR(dev, swapchain, UINT64_MAX, sync.image_available,
                                         VK_NULL_HANDLE, &image_index);
    if (acq == VK_ERROR_OUT_OF_DATE_KHR) {
      const RebuildResult rb = rebuild_swapchain(viewport_width, viewport_height, want_hdr);
      if (!rb.status.ok()) {
        return rb.status;
      }
      if (rb.skipped_minimized) {
        return {};
      }
      acq = vkAcquireNextImageKHR(dev, swapchain, UINT64_MAX, sync.image_available, VK_NULL_HANDLE,
                                  &image_index);
    }
    if (acq != VK_SUCCESS && acq != VK_SUBOPTIMAL_KHR) {
      if (acq == VK_ERROR_OUT_OF_DATE_KHR) {
        VkSurfaceCapabilitiesKHR caps{};  // NOLINT(bugprone-invalid-enum-default-initialization)
        const VkResult caps_res =
            vkGetPhysicalDeviceSurfaceCapabilitiesKHR(ctx_impl->physical_device, surface, &caps);
        if (caps_res == VK_ERROR_SURFACE_LOST_KHR || caps_res == VK_ERROR_DEVICE_LOST) {
          return map_vk_error(caps_res);
        }
        if (caps_res == VK_SUCCESS &&
            (caps.currentExtent.width == 0 || caps.currentExtent.height == 0)) {
          return {};
        }
      }
      return map_vk_error(acq);
    }

    vkResetCommandBuffer(sync.cmd, 0);
    vkResetDescriptorPool(dev, sync.desc_pool, 0);

    const VkImageView odt_lut_view = sync_odt_lut_locked();
    const bool odt_lut_active =
        (pending_odt_lut != nullptr && pending_odt_lut->valid() &&
         odt_lut_view != VK_NULL_HANDLE && odt_lut_view != dummy_odt_lut.view);
    std::uint64_t sub_seq = 0;
    const VkImageView sub_view =
        resolve_subtitle_locked(subtitle_overlay, sub_seq, sync.held_subtitle);
    const bool sub_active =
        (subtitle_overlay != nullptr && sub_view != VK_NULL_HANDLE &&
         sub_view != dummy_sub_plane.view);

    auto make_set = [&](VkImageView view, VkImageView odt_view,
                        VkImageView s_view) -> VkDescriptorSet {
      VkDescriptorSetAllocateInfo ai{};
      ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
      ai.descriptorPool = sync.desc_pool;
      ai.descriptorSetCount = 1;
      ai.pSetLayouts = &set_layout;
      VkDescriptorSet set = VK_NULL_HANDLE;
      if (vkAllocateDescriptorSets(dev, &ai, &set) != VK_SUCCESS) {
        return VK_NULL_HANDLE;
      }
      VkDescriptorImageInfo ii0{};
      ii0.sampler = sampler;
      ii0.imageView = view;
      ii0.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      VkDescriptorImageInfo ii1{};
      ii1.sampler = sampler;
      ii1.imageView = lut_view;
      ii1.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      VkDescriptorImageInfo ii2{};
      ii2.sampler = sampler;
      ii2.imageView = odt_view;
      ii2.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      VkDescriptorImageInfo ii3{};
      ii3.sampler = sampler;
      ii3.imageView = s_view;
      ii3.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

      VkWriteDescriptorSet writes[4]{};
      writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      writes[0].dstSet = set;
      writes[0].dstBinding = 0;
      writes[0].descriptorCount = 1;
      writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      writes[0].pImageInfo = &ii0;

      writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      writes[1].dstSet = set;
      writes[1].dstBinding = 1;
      writes[1].descriptorCount = 1;
      writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      writes[1].pImageInfo = &ii1;

      writes[2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      writes[2].dstSet = set;
      writes[2].dstBinding = 2;
      writes[2].descriptorCount = 1;
      writes[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      writes[2].pImageInfo = &ii2;

      writes[3].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      writes[3].dstSet = set;
      writes[3].dstBinding = 3;
      writes[3].descriptorCount = 1;
      writes[3].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      writes[3].pImageInfo = &ii3;

      vkUpdateDescriptorSets(dev, 4, writes, 0, nullptr);
      return set;
    };

    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    const VkResult begin_res = vkBeginCommandBuffer(sync.cmd, &bi);
    if (begin_res != VK_SUCCESS) {
      return map_vk_error(begin_res);
    }

    VkClearValue clear_val{};
    clear_val.color = {{0.0F, 0.0F, 0.0F, 1.0F}};

    VkRenderPassBeginInfo rp_begin{};
    rp_begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rp_begin.renderPass = render_pass;
    rp_begin.framebuffer = framebuffers[image_index];
    rp_begin.renderArea.offset = {0, 0};
    rp_begin.renderArea.extent = extent;
    rp_begin.clearValueCount = 1;
    rp_begin.pClearValues = &clear_val;
    vkCmdBeginRenderPass(sync.cmd, &rp_begin, VK_SUBPASS_CONTENTS_INLINE);

    VkViewport vp{};
    vp.x = 0.0F;
    vp.y = 0.0F;
    vp.width = static_cast<float>(extent.width);
    vp.height = static_cast<float>(extent.height);
    vp.minDepth = 0.0F;
    vp.maxDepth = 1.0F;
    vkCmdSetViewport(sync.cmd, 0, 1, &vp);

    VkRect2D scissor{};
    scissor.offset = {0, 0};
    scissor.extent = extent;
    vkCmdSetScissor(sync.cmd, 0, 1, &scissor);

    if ((video_frame.valid() || sub_active) && rect_w > 0 && rect_h > 0) {
      const auto* storage =
          video_frame.valid() ? hal::texture_storage_cast<VulkanTextureStorage>(video_frame.payload())
                              : nullptr;
      const bool has_video =
          (storage != nullptr && storage->plane_count > 0 && storage->planes[0].view != VK_NULL_HANDLE);
      const VkImageView base_view = has_video ? storage->planes[0].view : dummy_black_plane.view;
      if (base_view != VK_NULL_HANDLE) {
        VkDescriptorSet vid_set =
            make_set(base_view, has_video ? odt_lut_view : dummy_odt_lut.view, sub_view);
        if (vid_set != VK_NULL_HANDLE) {
          vkCmdBindPipeline(sync.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_video);
          vkCmdBindDescriptorSets(sync.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout, 0, 1,
                                  &vid_set, 0, nullptr);
          PresentPushConstants pc{};
          const float inv_w = 1.0F / static_cast<float>(std::max<std::uint32_t>(1, viewport_width));
          const float inv_h =
              1.0F / static_cast<float>(std::max<std::uint32_t>(1, viewport_height));
          pc.rect_norm[0] = static_cast<float>(rect_x) * inv_w;
          pc.rect_norm[1] = static_cast<float>(rect_y) * inv_h;
          pc.rect_norm[2] = static_cast<float>(rect_x + rect_w) * inv_w;
          pc.rect_norm[3] = static_cast<float>(rect_y + rect_h) * inv_h;
          const bool src_is_linear =
              has_video && ((storage->format == hal::PixelFormat::rgba16f) ||
                            (storage->color.transfer == hal::TransferFunction::linear));
          pc.color_flags = core::pack_vulkan_present_color_flags(src_is_linear, active_mode);
          pc.is_overlay = 0U;

          if (has_video && odt_lut_active) {
            if (pending_odt_lut->shaper == core::ColorShaperMode::acescct) {
              pc.color_flags |= (1U << 3U);
            }
            for (int i = 0; i < 3; ++i) {
              pc.odt_domain_min[i] = pending_odt_lut->domain_min[static_cast<std::size_t>(i)];
              const float span = pending_odt_lut->domain_max[static_cast<std::size_t>(i)] -
                                 pending_odt_lut->domain_min[static_cast<std::size_t>(i)];
              pc.odt_domain_inv_span[i] = (span > 1e-6F) ? (1.0F / span) : 1.0F;
            }
            pc.odt_domain_min[3] = static_cast<float>(pending_odt_lut->edge_size);
            if (active_mode == core::HdrDisplayMode::sdr) {
              if (has_custom_lut && lut_size >= 2U) {
                pc.apply_gamut = 2U;
                pc.lut_size = static_cast<float>(lut_size);
              } else {
                pc.apply_gamut = display_color.enabled ? 1U : 0U;
                pc.lut_size = 0.0F;
                for (int i = 0; i < 4; ++i) {
                  pc.gamut_row0[i] = display_color.row0[static_cast<std::size_t>(i)];
                  pc.gamut_row1[i] = display_color.row1[static_cast<std::size_t>(i)];
                  pc.gamut_row2[i] = display_color.row2[static_cast<std::size_t>(i)];
                }
              }
            }
          } else {
            const hal::ColorPrimaries eff_src_prim =
                has_video ? core::color_math::effective_primaries(storage->color.primaries)
                          : hal::ColorPrimaries::bt709;
            if (active_mode == core::HdrDisplayMode::hdr10_pq) {
              if (eff_src_prim != hal::ColorPrimaries::bt2020) {
                set_gamut_matrix(
                    pc, core::color_math::gamut_matrix(eff_src_prim, hal::ColorPrimaries::bt2020));
              } else {
                pc.apply_gamut = 0U;
              }
            } else if (active_mode == core::HdrDisplayMode::extended_linear) {
              // scRGB 固定为 BT.709/sRGB 原色（允许负值表达 BT.2020 / Display P3 广色域）。
              if (eff_src_prim != hal::ColorPrimaries::bt709) {
                set_gamut_matrix(
                    pc, core::color_math::gamut_matrix(eff_src_prim, hal::ColorPrimaries::bt709));
              } else {
                pc.apply_gamut = 0U;
              }
            } else if (eff_src_prim != hal::ColorPrimaries::bt709) {
              // SDR SwapChain 接收广色域工作空间（BT.2020 / Display P3）时先转换至 BT.709。
              set_gamut_matrix(
                  pc, core::color_math::gamut_matrix(eff_src_prim, hal::ColorPrimaries::bt709));
            } else if (has_custom_lut && lut_size >= 2U) {
              pc.apply_gamut = 2U;
              pc.lut_size = static_cast<float>(lut_size);
            } else {
              pc.apply_gamut = display_color.enabled ? 1U : 0U;
              pc.lut_size = 0.0F;
              for (int i = 0; i < 4; ++i) {
                pc.gamut_row0[i] = display_color.row0[static_cast<std::size_t>(i)];
                pc.gamut_row1[i] = display_color.row1[static_cast<std::size_t>(i)];
                pc.gamut_row2[i] = display_color.row2[static_cast<std::size_t>(i)];
              }
            }
          }
          if (sub_active) {
            const float canvas_w = static_cast<float>(
                (has_video && storage->width > 0) ? storage->width : rect_w);
            const float canvas_h = static_cast<float>(
                (has_video && storage->height > 0) ? storage->height : rect_h);
            pc.color_flags |= (1U << 4U);
            pc.odt_domain_inv_span[3] = subtitle_overlay->reference_white_nits;
            pc.sub_rect_uv[0] = static_cast<float>(subtitle_overlay->dst_x) / canvas_w;
            pc.sub_rect_uv[1] = static_cast<float>(subtitle_overlay->dst_y) / canvas_h;
            pc.sub_rect_uv[2] =
                static_cast<float>(subtitle_overlay->effective_dst_width()) / canvas_w;
            pc.sub_rect_uv[3] =
                static_cast<float>(subtitle_overlay->effective_dst_height()) / canvas_h;
          }
          vkCmdPushConstants(sync.cmd, pipe_layout,
                             VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                             sizeof(pc), &pc);
          vkCmdDraw(sync.cmd, 4, 1, 0, 0);
          if (has_video) {
            sync.held_video = video_frame;
          }
        }
      }
    }

    if (has_overlay_uploaded && overlay_plane.view != VK_NULL_HANDLE) {
      VkDescriptorSet ov_set =
          make_set(overlay_plane.view, dummy_odt_lut.view, dummy_sub_plane.view);
      if (ov_set != VK_NULL_HANDLE) {
        vkCmdBindPipeline(sync.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_overlay);
        vkCmdBindDescriptorSets(sync.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout, 0, 1,
                                &ov_set, 0, nullptr);
        PresentPushConstants pc{};
        pc.rect_norm[0] = 0.0F;
        pc.rect_norm[1] = 0.0F;
        pc.rect_norm[2] = 1.0F;
        pc.rect_norm[3] = 1.0F;
        pc.apply_gamut = 0U;
        pc.is_overlay = 1U;
        pc.color_flags = core::pack_vulkan_present_color_flags(false, active_mode);
        vkCmdPushConstants(sync.cmd, pipe_layout,
                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc),
                           &pc);
        vkCmdDraw(sync.cmd, 4, 1, 0, 0);
      }
    }

    vkCmdEndRenderPass(sync.cmd);
    const VkResult end_res = vkEndCommandBuffer(sync.cmd);
    if (end_res != VK_SUCCESS) {
      return map_vk_error(end_res);
    }

    VkSemaphore wait_sems[2] = {sync.image_available, VK_NULL_HANDLE};
    VkPipelineStageFlags wait_stages[2] = {VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT};
    std::uint64_t wait_values[2] = {0, 0};
    std::uint32_t wait_count = 1;
    std::uint64_t signal_value = 0;

    VkTimelineSemaphoreSubmitInfo timeline_submit{};
    timeline_submit.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;

    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;

    // 零回读 GPU-to-GPU 同步：通过 timeline semaphore 让片元着色器在 GPU 侧等待上游合成完成，
    // 呈现线程无需调用 wait_cpu() 阻塞等待。先刷新尚未提交的渲染批次以防 timeline 死等。
    ctx_impl->flush_active_batch();
    const std::uint64_t video_seq =
        std::max(sync.held_video.valid() ? sync.held_video.sync().seq : std::uint64_t{0}, sub_seq);
    if (video_seq > 0 && ctx_impl->timeline_sem != VK_NULL_HANDLE) {
      wait_sems[1] = ctx_impl->timeline_sem;
      wait_values[1] = video_seq;
      wait_count = 2;
      timeline_submit.waitSemaphoreValueCount = wait_count;
      timeline_submit.pWaitSemaphoreValues = wait_values;
      timeline_submit.signalSemaphoreValueCount = 1;
      timeline_submit.pSignalSemaphoreValues = &signal_value;
      submit.pNext = &timeline_submit;
    }

    submit.waitSemaphoreCount = wait_count;
    submit.pWaitSemaphores = wait_sems;
    submit.pWaitDstStageMask = wait_stages;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &sync.cmd;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &sync.render_finished;

    VkPresentInfoKHR present_info{};
    present_info.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    present_info.waitSemaphoreCount = 1;
    present_info.pWaitSemaphores = &sync.render_finished;
    present_info.swapchainCount = 1;
    present_info.pSwapchains = &swapchain;
    present_info.pImageIndices = &image_index;

    VkResult submit_res = VK_SUCCESS;
    VkResult pres = VK_SUCCESS;
    {
      std::lock_guard<std::mutex> qlock(ctx_impl->queue_mutex);
      const VkResult reset_res = vkResetFences(dev, 1, &sync.in_flight);
      if (reset_res != VK_SUCCESS) {
        return map_vk_error(reset_res);
      }
      submit_res = vkQueueSubmit(ctx_impl->graphics_queue, 1, &submit, sync.in_flight);
      if (submit_res == VK_SUCCESS) {
        pres = vkQueuePresentKHR(ctx_impl->graphics_queue, &present_info);
      }
    }
    if (submit_res != VK_SUCCESS) {
      return map_vk_error(submit_res);
    }

    frame_cursor = (frame_cursor + 1U) % kFramesInFlight;
    if (pres == VK_ERROR_OUT_OF_DATE_KHR || pres == VK_SUBOPTIMAL_KHR) {
      const RebuildResult rb = rebuild_swapchain(viewport_width, viewport_height, want_hdr);
      if (!rb.status.ok()) {
        return rb.status;
      }
      return {};
    }
    if (pres == VK_SUCCESS) {
      return {};
    }
    return map_vk_error(pres);
  }

  VulkanGpuContext* owner_ctx = nullptr;
  VulkanGpuContext::Impl* ctx_impl = nullptr;
  VkSurfaceKHR surface = VK_NULL_HANDLE;
  bool ready = false;
  bool destroyed = false;

  std::mutex present_mutex;
  VkSampler sampler = VK_NULL_HANDLE;
  VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
  VkPipelineLayout pipe_layout = VK_NULL_HANDLE;
  VkCommandPool cmd_pool = VK_NULL_HANDLE;

  VkSwapchainKHR swapchain = VK_NULL_HANDLE;
  VkFormat swapchain_format = VK_FORMAT_B8G8R8A8_UNORM;
  core::HdrDisplayMode active_mode = core::HdrDisplayMode::sdr;
  bool prefer_hdr_output = false;
  bool requested_hdr_mode = false;
  std::optional<hal::HdrStaticMetadata> last_hdr_metadata;
  VkExtent2D extent{0, 0};
  VkRenderPass render_pass = VK_NULL_HANDLE;
  VkPipeline pipe_video = VK_NULL_HANDLE;
  VkPipeline pipe_overlay = VK_NULL_HANDLE;
  std::vector<VkImage> images;
  std::vector<VkImageView> image_views;
  std::vector<VkFramebuffer> framebuffers;
  std::array<PresentSync, kFramesInFlight> syncs{};
  std::size_t frame_cursor = 0;

  VulkanPlane overlay_plane{};
  std::uint64_t overlay_generation = 0;
  bool has_overlay_uploaded = false;
  VulkanPlane dummy_sub_plane{};
  VulkanPlane dummy_black_plane{};
  VulkanPlane sub_upload_plane{};
  std::uint64_t sub_upload_gen = 0;

  VkImage lut_image = VK_NULL_HANDLE;
  VkDeviceMemory lut_memory = VK_NULL_HANDLE;
  VkImageView lut_view = VK_NULL_HANDLE;
  std::uint32_t lut_size = 0;
  std::uint64_t lut_generation = 0;
  bool has_custom_lut = false;

  VulkanLut3DEntry dummy_odt_lut{};
  VulkanLut3DEntry active_odt_lut{};
  std::shared_ptr<const core::BakedColorLut3D> pending_odt_lut;

  core::FrameRef last_video_frame;
  bool has_last_subtitle = false;
  hal::SubtitleOverlayDesc last_subtitle{};
  std::uint32_t last_rect_x = 0;
  std::uint32_t last_rect_y = 0;
  std::uint32_t last_rect_w = 0;
  std::uint32_t last_rect_h = 0;
  std::uint32_t last_viewport_w = 0;
  std::uint32_t last_viewport_h = 0;
};

VulkanSwapchain::VulkanSwapchain(VulkanGpuContext& context, std::uint64_t vk_surface_handle,
                                 VulkanSwapchainOptions options)
    : impl_(std::make_unique<Impl>(context, vk_surface_handle, options)) {}

VulkanSwapchain::~VulkanSwapchain() = default;

bool VulkanSwapchain::valid() const noexcept { return impl_ != nullptr && impl_->ready; }

void VulkanSwapchain::set_prefer_hdr_output(bool enable) noexcept {
  try {
    if (!impl_) {
      return;
    }
    std::lock_guard<std::mutex> lock(impl_->present_mutex);
    impl_->prefer_hdr_output = enable;
  } catch (...) {
    return;
  }
}

void VulkanSwapchain::set_hdr_metadata(std::optional<hal::HdrStaticMetadata> metadata) noexcept {
  try {
    if (!impl_) {
      return;
    }
    std::lock_guard<std::mutex> lock(impl_->present_mutex);
    impl_->last_hdr_metadata = metadata;
    impl_->apply_hdr_metadata_locked(impl_->last_hdr_metadata);
  } catch (...) {
    return;
  }
}

void VulkanSwapchain::set_output_color_lut(
    std::shared_ptr<const core::BakedColorLut3D> lut) noexcept {
  try {
    if (!impl_) {
      return;
    }
    std::lock_guard<std::mutex> lock(impl_->present_mutex);
    impl_->pending_odt_lut = std::move(lut);
  } catch (...) {
    return;
  }
}

bool VulkanSwapchain::hdr_passthrough_active() const noexcept {
  try {
    if (!impl_) {
      return false;
    }
    std::lock_guard<std::mutex> lock(impl_->present_mutex);
    return impl_->active_mode != core::HdrDisplayMode::sdr;
  } catch (...) {
    return false;
  }
}

core::HdrDisplayMode VulkanSwapchain::active_display_mode() const noexcept {
  try {
    if (!impl_) {
      return core::HdrDisplayMode::sdr;
    }
    std::lock_guard<std::mutex> lock(impl_->present_mutex);
    return impl_->active_mode;
  } catch (...) {
    return core::HdrDisplayMode::sdr;
  }
}

core::Status VulkanSwapchain::present(const core::FrameRef& video_frame,
                                      std::uint32_t viewport_width, std::uint32_t viewport_height,
                                      std::uint32_t rect_x, std::uint32_t rect_y,
                                      std::uint32_t rect_w, std::uint32_t rect_h,
                                      const DisplayColorTransform& display_color,
                                      const OverlayBitmap* overlay,
                                      const hal::SubtitleOverlayDesc* subtitle_overlay) {
  std::lock_guard<std::mutex> lock(impl_->present_mutex);
  impl_->last_video_frame = video_frame;
  impl_->last_rect_x = rect_x;
  impl_->last_rect_y = rect_y;
  impl_->last_rect_w = rect_w;
  impl_->last_rect_h = rect_h;
  impl_->last_viewport_w = viewport_width;
  impl_->last_viewport_h = viewport_height;
  if (subtitle_overlay != nullptr && subtitle_overlay->valid()) {
    impl_->last_subtitle = *subtitle_overlay;
    // 不保存调用方临时 CPU 像素指针，represent_overlay 通过 generation 复用 GPU sub_upload_plane。
    impl_->last_subtitle.cpu_pixels = nullptr;
    impl_->has_last_subtitle = true;
  } else {
    impl_->has_last_subtitle = false;
    impl_->last_subtitle = {};
  }
  return impl_->present_locked(video_frame, viewport_width, viewport_height, rect_x, rect_y, rect_w,
                               rect_h, display_color, overlay, subtitle_overlay);
}

core::Status VulkanSwapchain::represent_overlay(std::uint32_t viewport_width,
                                                std::uint32_t viewport_height,
                                                const DisplayColorTransform& display_color,
                                                const OverlayBitmap* overlay,
                                                const hal::SubtitleOverlayDesc* subtitle_overlay,
                                                std::uint32_t reserved_bottom_px) {
  std::lock_guard<std::mutex> lock(impl_->present_mutex);
  const hal::SubtitleOverlayDesc* effective_sub =
      subtitle_overlay != nullptr ? subtitle_overlay
                                  : (impl_->has_last_subtitle ? &impl_->last_subtitle : nullptr);
  if (!impl_->last_video_frame.valid() && effective_sub == nullptr) {
    return {};
  }
  std::uint32_t rx = impl_->last_rect_x;
  std::uint32_t ry = impl_->last_rect_y;
  std::uint32_t rw = impl_->last_rect_w;
  std::uint32_t rh = impl_->last_rect_h;
  if ((viewport_width != impl_->last_viewport_w || viewport_height != impl_->last_viewport_h) &&
      viewport_width > 0U && viewport_height > 0U && impl_->last_video_frame.valid()) {
    const auto* storage =
        hal::texture_storage_cast<VulkanTextureStorage>(impl_->last_video_frame.payload());
    if (storage != nullptr && storage->width > 0U && storage->height > 0U) {
      const std::uint32_t content_h =
          (viewport_height > reserved_bottom_px) ? (viewport_height - reserved_bottom_px) : viewport_height;
      const core::PresentMapping mapping = core::compute_present_mapping(
          storage->width, storage->height, viewport_width, content_h, core::FillMode::aspect_fit);
      rx = mapping.dst.x;
      ry = mapping.dst.y;
      rw = mapping.dst.width;
      rh = mapping.dst.height;
      impl_->last_rect_x = rx;
      impl_->last_rect_y = ry;
      impl_->last_rect_w = rw;
      impl_->last_rect_h = rh;
      impl_->last_viewport_w = viewport_width;
      impl_->last_viewport_h = viewport_height;
    }
  }
  return impl_->present_locked(impl_->last_video_frame, viewport_width, viewport_height, rx, ry, rw,
                               rh, display_color, overlay, effective_sub);
}

void VulkanSwapchain::release_cached_frame() noexcept { impl_->release_cached_frame(); }

void VulkanSwapchain::destroy() noexcept { impl_->destroy(); }

std::uint64_t create_android_surface(VulkanGpuContext& context, void* native_window) noexcept {
#if defined(__ANDROID__)
  if (!context.valid() || !context.swapchain_supported() || native_window == nullptr) {
    return 0U;
  }
  auto instance = static_cast<VkInstance>(context.native_instance());
  if (instance == VK_NULL_HANDLE || vkCreateAndroidSurfaceKHR == nullptr) {
    return 0U;
  }
  VkAndroidSurfaceCreateInfoKHR info{};
  info.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
  info.window = static_cast<ANativeWindow*>(native_window);
  VkSurfaceKHR surface = VK_NULL_HANDLE;
  if (vkCreateAndroidSurfaceKHR(instance, &info, nullptr, &surface) != VK_SUCCESS ||
      surface == VK_NULL_HANDLE) {
    return 0U;
  }
  return handle_to_u64(surface);
#else
  (void)context;
  (void)native_window;
  return 0U;
#endif
}

std::uint64_t create_ohos_surface(VulkanGpuContext& context, void* native_window) noexcept {
#if defined(__OHOS__)
  if (!context.valid() || !context.swapchain_supported() || native_window == nullptr) {
    return 0U;
  }
  auto instance = static_cast<VkInstance>(context.native_instance());
  if (instance == VK_NULL_HANDLE || vkCreateSurfaceOHOS == nullptr) {
    return 0U;
  }
  VkSurfaceCreateInfoOHOS info{};
  info.sType = VK_STRUCTURE_TYPE_SURFACE_CREATE_INFO_OHOS;
  info.window = static_cast<OHNativeWindow*>(native_window);
  VkSurfaceKHR surface = VK_NULL_HANDLE;
  if (vkCreateSurfaceOHOS(instance, &info, nullptr, &surface) != VK_SUCCESS ||
      surface == VK_NULL_HANDLE) {
    return 0U;
  }
  return handle_to_u64(surface);
#else
  (void)context;
  (void)native_window;
  return 0U;
#endif
}

void destroy_surface(VulkanGpuContext& context, std::uint64_t vk_surface_handle) noexcept {
  if (vk_surface_handle == 0U) {
    return;
  }
  auto instance = static_cast<VkInstance>(context.native_instance());
  if (instance == VK_NULL_HANDLE || vkDestroySurfaceKHR == nullptr) {
    return;
  }
  VkSurfaceKHR surface = handle_from_u64<VkSurfaceKHR>(vk_surface_handle);
  if (surface != VK_NULL_HANDLE) {
    vkDestroySurfaceKHR(instance, surface, nullptr);
  }
}

}  // namespace yacut::platform::vulkan
