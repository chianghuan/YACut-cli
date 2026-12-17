// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// Vulkan GPU 纹理异步/跨线程回读与色彩编码输出（BGRA8 / RGBA8 / NV12 / P010）。

#include "yacut/core/color_math.hpp"
#include "yacut/platform/vulkan/vulkan_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace yacut::platform::vulkan {
namespace {

float decode_f16_scalar(std::uint16_t h) noexcept {
  const std::uint32_t sign = static_cast<std::uint32_t>(h & 0x8000U) << 16U;
  const std::uint32_t exp = (h >> 10U) & 0x1FU;
  const std::uint32_t mant = h & 0x03FFU;
  std::uint32_t bits = 0;
  if (exp == 0) {
    if (mant != 0) {
      const float v = static_cast<float>(mant) / 1024.0F * (1.0F / 16384.0F);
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
}

inline std::uint8_t round_clamped_u8(float v) noexcept {
  const float c = std::clamp(v, 0.0F, 1.0F);
  return static_cast<std::uint8_t>(c * 255.0F + 0.5F);
}

// 精确 65536 项 IEEE 754 binary16 → 线性编码表（零近似误差，消除 1080p 回读每帧 600 万次 powf/lround）。
struct F16LinearReadbackLuts {
  std::array<float, 65536> srgb_f32{};
  std::array<float, 65536> bt709_f32{};
  std::array<std::uint8_t, 65536> srgb_u8{};
  std::array<std::uint8_t, 65536> bt709_u8{};
  std::array<std::uint8_t, 65536> alpha_u8{};

  F16LinearReadbackLuts() noexcept {
    for (std::uint32_t i = 0; i < 65536U; ++i) {
      const float f = decode_f16_scalar(static_cast<std::uint16_t>(i));
      const float pos = (std::isfinite(f) && f > 0.0F) ? f : 0.0F;
      const float s = core::color_math::linear_to_srgb(pos);
      const float b = core::color_math::linear_to_bt709(pos);
      srgb_f32[i] = s;
      bt709_f32[i] = b;
      srgb_u8[i] = round_clamped_u8(s);
      bt709_u8[i] = round_clamped_u8(b);
      alpha_u8[i] = round_clamped_u8(std::isfinite(f) ? f : 0.0F);
    }
  }
};

const F16LinearReadbackLuts& f16_luts() noexcept {
  static const F16LinearReadbackLuts kLuts;
  return kLuts;
}

}  // namespace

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
  // GPU→CPU 回读缓冲优先分配 HOST_CACHED 内存，避免 CPU 逐像素读取非缓存 WC 显存触发几十倍总线停顿。
  slot.needs_invalidate = false;
  bool allocated = create_buffer(
      alloc_size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
          VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
      slot.buffer, slot.memory);
  if (!allocated) {
    allocated = create_buffer(
        alloc_size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, slot.buffer,
        slot.memory);
    if (allocated) {
      slot.needs_invalidate = true;
    }
  }
  if (!allocated) {
    allocated = create_buffer(
        alloc_size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, slot.buffer,
        slot.memory);
  }
  if (!allocated) {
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
  if (slot.needs_invalidate) {
    VkMappedMemoryRange range{};
    range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
    range.memory = slot.memory;
    range.offset = 0;
    range.size = VK_WHOLE_SIZE;
    vkInvalidateMappedMemoryRanges(device, 1, &range);
  }

  const auto* src = static_cast<const std::uint8_t*>(slot.mapped);
  const auto f16_to_f32 = [](std::uint16_t h) noexcept -> float { return decode_f16_scalar(h); };

  const bool unpremultiply_to_straight =
      target.unpremultiply_alpha && (storage->color.alpha == hal::AlphaMode::premultiplied);
  const core::BakedColorLut3D* active_lut =
      (target.color_lut != nullptr && target.color_lut->valid()) ? target.color_lut.get() : nullptr;
  if (storage->format == hal::PixelFormat::rgba16f || target.format == hal::PixelFormat::nv12 ||
      target.format == hal::PixelFormat::p010 || unpremultiply_to_straight ||
      active_lut != nullptr) {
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

    // 极速无损路径：线性 RGBA16F → SDR (sRGB / BT.709) BGRA8/RGBA8 或 NV12（无跨色域/3D LUT/反预乘）。
    // 使用 65536 项精确 binary16 查找表，完全等价于标量 OETF 且免去每帧数百万次 powf/lround。
    const bool fast_f16_sdr = src_is_f16 && src_tf == core::color_math::kTransferLinear &&
                              !apply_gamut && !unpremultiply_to_straight &&
                              active_lut == nullptr &&
                              (dst_tf == core::color_math::kTransferSrgb ||
                               dst_tf == core::color_math::kTransferBt709);
    if (fast_f16_sdr &&
        (target.format == hal::PixelFormat::bgra8 || target.format == hal::PixelFormat::rgba8)) {
      const auto& luts = f16_luts();
      const auto& c_lut =
          (dst_tf == core::color_math::kTransferSrgb) ? luts.srgb_u8 : luts.bt709_u8;
      const auto& a_lut = luts.alpha_u8;
      const bool dst_is_bgra = (target.format == hal::PixelFormat::bgra8);
      for (std::uint32_t y = 0; y < target.height; ++y) {
        const auto* src_row = reinterpret_cast<const std::uint16_t*>(
            src + static_cast<std::size_t>(y) * src_row_bytes);
        std::uint8_t* dst_row = target.data + static_cast<std::size_t>(y) * dst_stride;
        if (dst_is_bgra) {
          for (std::uint32_t x = 0; x < target.width; ++x) {
            const std::uint16_t* px = src_row + static_cast<std::size_t>(x) * 4U;
            dst_row[x * 4U + 0] = c_lut[px[2]];
            dst_row[x * 4U + 1] = c_lut[px[1]];
            dst_row[x * 4U + 2] = c_lut[px[0]];
            dst_row[x * 4U + 3] = a_lut[px[3]];
          }
        } else {
          for (std::uint32_t x = 0; x < target.width; ++x) {
            const std::uint16_t* px = src_row + static_cast<std::size_t>(x) * 4U;
            dst_row[x * 4U + 0] = c_lut[px[0]];
            dst_row[x * 4U + 1] = c_lut[px[1]];
            dst_row[x * 4U + 2] = c_lut[px[2]];
            dst_row[x * 4U + 3] = a_lut[px[3]];
          }
        }
      }
      return {};
    }
    if (fast_f16_sdr && target.format == hal::PixelFormat::nv12) {
      const std::uint32_t cw = (target.width + 1U) / 2U;
      const std::uint32_t ch = (target.height + 1U) / 2U;
      const std::size_t uv_row_bytes = static_cast<std::size_t>(cw) * 2U;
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
          core::color_math::rgb_to_yuv_coeffs(out_mat, out_range, false);
      const float y_off = r2y.y_offset * 255.0F + 0.5F;
      const float y_r = r2y.y_scale * r2y.kr * 255.0F;
      const float y_g = r2y.y_scale * r2y.kg * 255.0F;
      const float y_b = r2y.y_scale * r2y.kb * 255.0F;
      const float uv_off = r2y.uv_offset * 255.0F + 0.5F;
      const float cb_scale = r2y.uv_scale / (2.0F * (1.0F - r2y.kb)) * 255.0F;
      const float cr_scale = r2y.uv_scale / (2.0F * (1.0F - r2y.kr)) * 255.0F;
      const auto& luts = f16_luts();
      const auto& f_lut =
          (dst_tf == core::color_math::kTransferSrgb) ? luts.srgb_f32 : luts.bt709_f32;
      for (std::uint32_t cy = 0; cy < ch; ++cy) {
        const std::uint32_t y0 = cy * 2U;
        const std::uint32_t y1 = std::min(y0 + 1U, target.height - 1U);
        const auto* s0 = reinterpret_cast<const std::uint16_t*>(
            src + static_cast<std::size_t>(y0) * src_row_bytes);
        const auto* s1 = reinterpret_cast<const std::uint16_t*>(
            src + static_cast<std::size_t>(y1) * src_row_bytes);
        std::uint8_t* dy0 = target.data + static_cast<std::size_t>(y0) * dst_stride;
        std::uint8_t* dy1 =
            (y0 + 1U < target.height) ? (target.data + static_cast<std::size_t>(y0 + 1U) * dst_stride)
                                      : nullptr;
        std::uint8_t* uv_row = target.uv_data + static_cast<std::size_t>(cy) * uv_dst_stride;
        for (std::uint32_t cx = 0; cx < cw; ++cx) {
          const std::uint32_t x0 = cx * 2U;
          const std::uint32_t x1 = std::min(x0 + 1U, target.width - 1U);
          const std::uint16_t* p00 = s0 + static_cast<std::size_t>(x0) * 4U;
          const std::uint16_t* p10 = s0 + static_cast<std::size_t>(x1) * 4U;
          const std::uint16_t* p01 = s1 + static_cast<std::size_t>(x0) * 4U;
          const std::uint16_t* p11 = s1 + static_cast<std::size_t>(x1) * 4U;
          const float r00 = f_lut[p00[0]], g00 = f_lut[p00[1]], b00 = f_lut[p00[2]];
          const float r10 = f_lut[p10[0]], g10 = f_lut[p10[1]], b10 = f_lut[p10[2]];
          const float r01 = f_lut[p01[0]], g01 = f_lut[p01[1]], b01 = f_lut[p01[2]];
          const float r11 = f_lut[p11[0]], g11 = f_lut[p11[1]], b11 = f_lut[p11[2]];
          dy0[x0] = static_cast<std::uint8_t>(std::clamp(y_off + y_r * r00 + y_g * g00 + y_b * b00,
                                                         0.0F, 255.0F));
          if (x0 + 1U < target.width) {
            dy0[x0 + 1U] = static_cast<std::uint8_t>(
                std::clamp(y_off + y_r * r10 + y_g * g10 + y_b * b10, 0.0F, 255.0F));
          }
          if (dy1 != nullptr) {
            dy1[x0] = static_cast<std::uint8_t>(
                std::clamp(y_off + y_r * r01 + y_g * g01 + y_b * b01, 0.0F, 255.0F));
            if (x0 + 1U < target.width) {
              dy1[x0 + 1U] = static_cast<std::uint8_t>(
                  std::clamp(y_off + y_r * r11 + y_g * g11 + y_b * b11, 0.0F, 255.0F));
            }
          }
          const float ar = 0.25F * (r00 + r10 + r01 + r11);
          const float ag = 0.25F * (g00 + g10 + g01 + g11);
          const float ab = 0.25F * (b00 + b10 + b01 + b11);
          const float luma = r2y.kr * ar + r2y.kg * ag + r2y.kb * ab;
          uv_row[cx * 2U + 0] = static_cast<std::uint8_t>(
              std::clamp(uv_off + cb_scale * (ab - luma), 0.0F, 255.0F));
          uv_row[cx * 2U + 1] = static_cast<std::uint8_t>(
              std::clamp(uv_off + cr_scale * (ar - luma), 0.0F, 255.0F));
        }
      }
      return {};
    }

    const auto fetch_encoded_rgb = [&](std::uint32_t x, std::uint32_t y, float& r, float& g,
                                       float& b, float& a) noexcept {
      if (src_is_f16) {
        const auto* px = reinterpret_cast<const std::uint16_t*>(
            src + (static_cast<std::size_t>(y) * target.width + x) * 8U);
        r = f16_to_f32(px[0]);
        g = f16_to_f32(px[1]);
        b = f16_to_f32(px[2]);
        if (active_lut == nullptr) {
          r = std::max(r, 0.0F);
          g = std::max(g, 0.0F);
          b = std::max(b, 0.0F);
        }
        a = std::clamp(f16_to_f32(px[3]), 0.0F, 1.0F);
      } else {
        const std::uint8_t* px = src + (static_cast<std::size_t>(y) * target.width + x) * 4U;
        r = static_cast<float>(src_is_bgra ? px[2] : px[0]) / 255.0F;
        g = static_cast<float>(px[1]) / 255.0F;
        b = static_cast<float>(src_is_bgra ? px[0] : px[2]) / 255.0F;
        a = static_cast<float>(px[3]) / 255.0F;
      }
      if (unpremultiply_to_straight) {
        if (a > 1e-5F) {
          const float inv_a = 1.0F / a;
          r *= inv_a;
          g *= inv_a;
          b *= inv_a;
        } else {
          r = 0.0F;
          g = 0.0F;
          b = 0.0F;
        }
      }
      if (active_lut != nullptr) {
        if (src_tf != core::color_math::kTransferLinear &&
            active_lut->shaper == core::ColorShaperMode::acescct) {
          r = core::color_math::to_linear(r, src_tf);
          g = core::color_math::to_linear(g, src_tf);
          b = core::color_math::to_linear(b, src_tf);
        }
        const auto mapped = active_lut->evaluate(r, g, b);
        r = std::clamp(mapped[0], 0.0F, 1.0F);
        g = std::clamp(mapped[1], 0.0F, 1.0F);
        b = std::clamp(mapped[2], 0.0F, 1.0F);
        return;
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

}  // namespace yacut::platform::vulkan
