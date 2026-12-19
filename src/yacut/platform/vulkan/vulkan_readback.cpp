// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// Vulkan GPU 纹理异步/跨线程回读与色彩编码输出（BGRA8 / RGBA8 / NV12 / P010）。

#include "yacut/core/color_math.hpp"
#include "yacut/platform/vulkan/vulkan_internal.hpp"

#include "readback_nv12_comp_spv.hpp"
#include "readback_p010_comp_spv.hpp"
#include "readback_u8_comp_spv.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace yacut::platform::vulkan {
namespace {

struct alignas(16) ReadbackUniforms {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint32_t src_transfer = 0;
  std::uint32_t dst_transfer = 0;
  std::uint32_t dst_bgra = 0;
  std::uint32_t apply_gamut = 0;
  std::uint32_t unpremultiply = 0;
  std::uint32_t lut_shaper = 0;
  std::uint32_t y_stride_u32 = 0;
  std::uint32_t uv_stride_u32 = 0;
  std::uint32_t dither_enabled = 0;
  std::uint32_t pad0 = 0;
  float y_offset = 0.0F;
  float y_scale = 1.0F;
  float uv_offset = 0.5F;
  float uv_scale = 1.0F;
  float kr = 0.2126F;
  float kg = 0.7152F;
  float kb = 0.0722F;
  float lut_size = 0.0F;
  float gamut_row0[4]{1.0F, 0.0F, 0.0F, 0.0F};
  float gamut_row1[4]{0.0F, 1.0F, 0.0F, 0.0F};
  float gamut_row2[4]{0.0F, 0.0F, 1.0F, 0.0F};
  float lut_domain_min[4]{0.0F, 0.0F, 0.0F, 0.0F};
  float lut_domain_inv_span[4]{1.0F, 1.0F, 1.0F, 1.0F};
};
static_assert(sizeof(ReadbackUniforms) == 160);

VkPipeline create_compute_pipeline(VkDevice device, VkPipelineLayout layout,
                                   const std::uint32_t* spv, std::size_t word_count) noexcept {
  VkShaderModule mod = vk_create_shader_module(device, spv, word_count);
  if (mod == VK_NULL_HANDLE) {
    return VK_NULL_HANDLE;
  }
  VkComputePipelineCreateInfo ci{};
  ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
  ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
  ci.stage.module = mod;
  ci.stage.pName = "main";
  ci.layout = layout;
  VkPipeline pipe = VK_NULL_HANDLE;
  const VkResult res = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipe);
  vkDestroyShaderModule(device, mod, nullptr);
  return (res == VK_SUCCESS) ? pipe : VK_NULL_HANDLE;
}

struct ReadbackColorSpec {
  std::uint32_t src_tf = 0;
  std::uint32_t dst_tf = 0;
  bool apply_gamut = false;
  core::color_math::Mat3 gm{};
  core::color_math::RgbToYuvCoeffs r2y{};
};

ReadbackColorSpec resolve_readback_color(const VulkanTextureStorage& storage,
                                         const hal::ReadbackTarget& target) noexcept {
  ReadbackColorSpec spec;
  spec.src_tf = (storage.format == hal::PixelFormat::rgba16f &&
                 (storage.color.transfer == hal::TransferFunction::linear ||
                  storage.color.transfer == hal::TransferFunction::unspecified))
                    ? core::color_math::kTransferLinear
                    : core::color_math::transfer_code(storage.color.transfer);
  spec.dst_tf = core::color_math::transfer_code(
      target.output_color.transfer == hal::TransferFunction::unspecified
          ? hal::TransferFunction::sdr
          : target.output_color.transfer);
  const hal::ColorPrimaries sp = core::color_math::effective_primaries(storage.color.primaries);
  const hal::ColorPrimaries dp =
      core::color_math::effective_primaries(target.output_color.primaries);
  spec.apply_gamut = (sp != dp);
  if (spec.apply_gamut) {
    spec.gm = core::color_math::gamut_matrix(sp, dp);
  }
  if (target.format == hal::PixelFormat::nv12 || target.format == hal::PixelFormat::p010) {
    const hal::MatrixCoefficients out_mat =
        (target.output_color.matrix == hal::MatrixCoefficients::identity ||
         target.output_color.matrix == hal::MatrixCoefficients::unspecified)
            ? (dp == hal::ColorPrimaries::bt2020 ? hal::MatrixCoefficients::bt2020_ncl
                                                 : hal::MatrixCoefficients::bt709)
            : target.output_color.matrix;
    const hal::ColorRange out_range =
        target.output_color.range == hal::ColorRange::unspecified ? hal::ColorRange::limited
                                                                  : target.output_color.range;
    spec.r2y = core::color_math::rgb_to_yuv_coeffs(out_mat, out_range,
                                                   target.format == hal::PixelFormat::p010);
  }
  return spec;
}

void copy_plane_2d(std::uint8_t* dst, std::size_t dst_stride, const std::uint8_t* src,
                   std::size_t src_stride, std::size_t row_bytes, std::uint32_t rows) noexcept {
  if (dst_stride == row_bytes && src_stride == row_bytes) {
    std::memcpy(dst, src, row_bytes * rows);
    return;
  }
  for (std::uint32_t y = 0; y < rows; ++y) {
    std::memcpy(dst + static_cast<std::size_t>(y) * dst_stride,
                src + static_cast<std::size_t>(y) * src_stride, row_bytes);
  }
}

bool submit_and_wait_readback(VulkanGpuContext::Impl& ctx,
                              VulkanGpuContext::Impl::ReadbackSlot& slot,
                              std::uint64_t wait_seq,
                              VkPipelineStageFlags wait_stage) noexcept {
  VkTimelineSemaphoreSubmitInfo timeline_submit{};
  timeline_submit.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
  VkSubmitInfo submit{};
  submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  submit.commandBufferCount = 1;
  submit.pCommandBuffers = &slot.cmd;
  if (ctx.timeline_sem != VK_NULL_HANDLE && wait_seq > 0) {
    timeline_submit.waitSemaphoreValueCount = 1;
    timeline_submit.pWaitSemaphoreValues = &wait_seq;
    submit.pNext = &timeline_submit;
    submit.waitSemaphoreCount = 1;
    submit.pWaitSemaphores = &ctx.timeline_sem;
    submit.pWaitDstStageMask = &wait_stage;
  }

  VkResult submit_res = VK_SUCCESS;
  {
    std::lock_guard<std::mutex> qlock(ctx.queue_mutex);
    submit_res = vkQueueSubmit(ctx.graphics_queue, 1, &submit, slot.fence);
  }
  if (submit_res != VK_SUCCESS) {
    return false;
  }

  constexpr std::uint64_t kReadbackTimeoutNs = 2'000'000'000ULL;
  if (vkWaitForFences(ctx.device, 1, &slot.fence, VK_TRUE, kReadbackTimeoutNs) != VK_SUCCESS) {
    return false;
  }
  if (slot.needs_invalidate) {
    VkMappedMemoryRange range{};
    range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
    range.memory = slot.memory;
    range.offset = 0;
    range.size = VK_WHOLE_SIZE;
    vkInvalidateMappedMemoryRanges(ctx.device, 1, &range);
  }
  return true;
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

void VulkanGpuContext::Impl::destroy_readback_compute_resources() noexcept {
  if (device == VK_NULL_HANDLE) {
    return;
  }
  auto& rc = readback_compute;
  for (VulkanLut3DEntry& e : rc.lut_cache) {
    vk_destroy_lut3d_entry(device, e);
  }
  rc.lut_cache.clear();
  vk_destroy_lut3d_entry(device, rc.dummy_lut);
  if (rc.pipe_p010 != VK_NULL_HANDLE) vkDestroyPipeline(device, rc.pipe_p010, nullptr);
  if (rc.pipe_nv12 != VK_NULL_HANDLE) vkDestroyPipeline(device, rc.pipe_nv12, nullptr);
  if (rc.pipe_u8 != VK_NULL_HANDLE) vkDestroyPipeline(device, rc.pipe_u8, nullptr);
  if (rc.pipeline_layout != VK_NULL_HANDLE) {
    vkDestroyPipelineLayout(device, rc.pipeline_layout, nullptr);
  }
  if (rc.desc_layout != VK_NULL_HANDLE) {
    vkDestroyDescriptorSetLayout(device, rc.desc_layout, nullptr);
  }
  if (rc.linear_sampler != VK_NULL_HANDLE) {
    vkDestroySampler(device, rc.linear_sampler, nullptr);
  }
  rc = {};
}

bool VulkanGpuContext::Impl::ensure_readback_compute_pipeline() noexcept {
  auto& rc = readback_compute;
  if (rc.initialized) {
    return true;
  }
  if (rc.failed || !has_compute || device == VK_NULL_HANDLE) {
    return false;
  }

  VkSamplerCreateInfo si{};
  si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
  si.magFilter = VK_FILTER_LINEAR;
  si.minFilter = VK_FILTER_LINEAR;
  si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
  si.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  if (vkCreateSampler(device, &si, nullptr, &rc.linear_sampler) != VK_SUCCESS) {
    destroy_readback_compute_resources();
    rc.failed = true;
    return false;
  }

  std::array<VkDescriptorSetLayoutBinding, 5> bindings{};
  bindings[0].binding = 0;
  bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  bindings[0].descriptorCount = 1;
  bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

  bindings[1].binding = 1;
  bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  bindings[1].descriptorCount = 1;
  bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

  bindings[2].binding = 2;
  bindings[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  bindings[2].descriptorCount = 1;
  bindings[2].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

  bindings[3].binding = 3;
  bindings[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  bindings[3].descriptorCount = 1;
  bindings[3].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

  bindings[4].binding = 4;
  bindings[4].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
  bindings[4].descriptorCount = 1;
  bindings[4].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

  VkDescriptorSetLayoutCreateInfo dlci{};
  dlci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  dlci.bindingCount = static_cast<std::uint32_t>(bindings.size());
  dlci.pBindings = bindings.data();
  if (vkCreateDescriptorSetLayout(device, &dlci, nullptr, &rc.desc_layout) != VK_SUCCESS) {
    destroy_readback_compute_resources();
    rc.failed = true;
    return false;
  }

  VkPipelineLayoutCreateInfo plci{};
  plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  plci.setLayoutCount = 1;
  plci.pSetLayouts = &rc.desc_layout;
  if (vkCreatePipelineLayout(device, &plci, nullptr, &rc.pipeline_layout) != VK_SUCCESS) {
    destroy_readback_compute_resources();
    rc.failed = true;
    return false;
  }

  rc.pipe_u8 = create_compute_pipeline(device, rc.pipeline_layout, kSpvReadbackU8Comp,
                                       sizeof(kSpvReadbackU8Comp) / sizeof(std::uint32_t));
  rc.pipe_nv12 = create_compute_pipeline(device, rc.pipeline_layout, kSpvReadbackNv12Comp,
                                         sizeof(kSpvReadbackNv12Comp) / sizeof(std::uint32_t));
  rc.pipe_p010 = create_compute_pipeline(device, rc.pipeline_layout, kSpvReadbackP010Comp,
                                         sizeof(kSpvReadbackP010Comp) / sizeof(std::uint32_t));
  const float dummy_rgba[4] = {0.0F, 0.0F, 0.0F, 1.0F};
  if (rc.pipe_u8 == VK_NULL_HANDLE || rc.pipe_nv12 == VK_NULL_HANDLE ||
      rc.pipe_p010 == VK_NULL_HANDLE ||
      !vk_upload_lut3d_entry(*this, 1U, dummy_rgba, 0U, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             rc.dummy_lut)) {
    destroy_readback_compute_resources();
    rc.failed = true;
    return false;
  }

  rc.initialized = true;
  return true;
}

bool VulkanGpuContext::Impl::ensure_readback_slot_gpu(ReadbackSlot& slot,
                                                      VkDeviceSize device_bytes) noexcept {
  if (slot.desc_pool == VK_NULL_HANDLE) {
    std::array<VkDescriptorPoolSize, 3> pool_sizes{};
    pool_sizes[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    pool_sizes[0].descriptorCount = 2;
    pool_sizes[1].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    pool_sizes[1].descriptorCount = 2;
    pool_sizes[2].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    pool_sizes[2].descriptorCount = 1;

    VkDescriptorPoolCreateInfo dpci{};
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.maxSets = 1;
    dpci.poolSizeCount = static_cast<std::uint32_t>(pool_sizes.size());
    dpci.pPoolSizes = pool_sizes.data();
    if (vkCreateDescriptorPool(device, &dpci, nullptr, &slot.desc_pool) != VK_SUCCESS) {
      return false;
    }

    VkDescriptorSetAllocateInfo dsai{};
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = slot.desc_pool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &readback_compute.desc_layout;
    if (vkAllocateDescriptorSets(device, &dsai, &slot.desc_set) != VK_SUCCESS) {
      return false;
    }
  }

  if (slot.ubo_buffer == VK_NULL_HANDLE) {
    constexpr VkDeviceSize kUboBytes = 256U;
    if (!create_buffer(kUboBytes, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                       slot.ubo_buffer, slot.ubo_memory)) {
      return false;
    }
    if (vkMapMemory(device, slot.ubo_memory, 0, kUboBytes, 0, &slot.ubo_mapped) != VK_SUCCESS ||
        slot.ubo_mapped == nullptr) {
      vkDestroyBuffer(device, slot.ubo_buffer, nullptr);
      vkFreeMemory(device, slot.ubo_memory, nullptr);
      slot.ubo_buffer = VK_NULL_HANDLE;
      slot.ubo_memory = VK_NULL_HANDLE;
      return false;
    }
  }

  if (slot.device_buffer != VK_NULL_HANDLE && slot.device_capacity >= device_bytes) {
    return true;
  }
  if (slot.device_buffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(device, slot.device_buffer, nullptr);
    slot.device_buffer = VK_NULL_HANDLE;
  }
  if (slot.device_memory != VK_NULL_HANDLE) {
    vkFreeMemory(device, slot.device_memory, nullptr);
    slot.device_memory = VK_NULL_HANDLE;
  }
  slot.device_capacity = 0;

  const VkDeviceSize alloc_size = std::max<VkDeviceSize>(device_bytes, 4U * 1024U * 1024U);
  if (!create_buffer(alloc_size,
                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, slot.device_buffer, slot.device_memory)) {
    return false;
  }
  slot.device_capacity = alloc_size;
  return true;
}

VkImageView VulkanGpuContext::Impl::ensure_readback_lut_view(
    const core::BakedColorLut3D* lut) noexcept {
  auto& rc = readback_compute;
  if (lut == nullptr || !lut->valid()) {
    return rc.dummy_lut.view;
  }
  for (const VulkanLut3DEntry& e : rc.lut_cache) {
    if (e.hash == lut->hash && e.edge_size == lut->edge_size && e.view != VK_NULL_HANDLE) {
      return e.view;
    }
  }
  VulkanLut3DEntry uploaded{};
  if (!vk_upload_lut3d_entry(*this, lut->edge_size, lut->rgba.data(), lut->hash,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, uploaded)) {
    return rc.dummy_lut.view;
  }
  constexpr std::size_t kMaxCachedLuts = 8U;
  if (rc.lut_cache.size() >= kMaxCachedLuts) {
    {
      std::lock_guard<std::mutex> qlock(queue_mutex);
      vkDeviceWaitIdle(device);
    }
    vk_destroy_lut3d_entry(device, rc.lut_cache.front());
    rc.lut_cache.erase(rc.lut_cache.begin());
  }
  rc.lut_cache.push_back(uploaded);
  return uploaded.view;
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

  const bool unpremultiply_to_straight =
      target.unpremultiply_alpha && (storage->color.alpha == hal::AlphaMode::premultiplied);
  const core::BakedColorLut3D* active_lut =
      (target.color_lut != nullptr && target.color_lut->valid()) ? target.color_lut.get() : nullptr;

  const bool needs_processing =
      (storage->format == hal::PixelFormat::rgba16f || target.format == hal::PixelFormat::nv12 ||
       target.format == hal::PixelFormat::p010 || unpremultiply_to_straight ||
       active_lut != nullptr || storage->format != target.format);

  std::lock_guard<std::mutex> rlock(readback_mutex);
  if (readback_slots.empty()) {
    readback_slots.resize(2);
  }
  ReadbackSlot& slot = readback_slots[readback_cursor];
  readback_cursor = (readback_cursor + 1U) % readback_slots.size();

  // GPU Compute 回读路径：在 GPU 侧用硬件 sampler3D 执行 ODT 3D LUT、色域/OETF、TPDF 抖动与
  // BGRA8/RGBA8/NV12/P010 紧凑打包，仅回读目标格式字节流（1080p NV12 仅 3 MB）。
  if (needs_processing) {
    if (!has_compute || storage->planes[0].view == VK_NULL_HANDLE ||
        !ensure_readback_compute_pipeline()) {
      return core::ErrorCode::render_failed;
    }
    const bool is_nv12 = (target.format == hal::PixelFormat::nv12);
    const bool is_p010 = (target.format == hal::PixelFormat::p010);
    const bool is_yuv = (is_nv12 || is_p010);
    const std::uint32_t cw = (target.width + 1U) / 2U;
    const std::uint32_t ch = (target.height + 1U) / 2U;
    const std::size_t uv_row_bytes =
        is_yuv ? static_cast<std::size_t>(cw) * (is_p010 ? 4U : 2U) : 0U;
    const std::size_t uv_dst_stride =
        is_yuv ? (target.uv_stride == 0 ? uv_row_bytes : target.uv_stride) : 0U;
    if (is_yuv && uv_dst_stride < uv_row_bytes) {
      return core::ErrorCode::invalid_argument;
    }

    const std::uint32_t y_stride_u32 =
        is_nv12 ? ((target.width + 3U) / 4U) : (is_p010 ? cw : target.width);
    const std::uint32_t uv_stride_u32 = is_nv12 ? y_stride_u32 : (is_p010 ? cw : 0U);
    const VkDeviceSize gpu_y_row_bytes = static_cast<VkDeviceSize>(y_stride_u32) * 4U;
    const VkDeviceSize gpu_y_bytes = gpu_y_row_bytes * target.height;
    const VkDeviceSize align = std::max<VkDeviceSize>(min_ssbo_align, 16U);
    const VkDeviceSize gpu_uv_offset =
        is_yuv ? (((gpu_y_bytes + align - 1U) / align) * align) : 0U;
    const VkDeviceSize gpu_uv_row_bytes =
        is_yuv ? static_cast<VkDeviceSize>(uv_stride_u32) * 4U : 0U;
    const VkDeviceSize gpu_uv_bytes = is_yuv ? (gpu_uv_row_bytes * ch) : 0U;
    const VkDeviceSize gpu_total_bytes = is_yuv ? (gpu_uv_offset + gpu_uv_bytes) : gpu_y_bytes;

    if (ensure_readback_slot(slot, gpu_total_bytes) &&
        ensure_readback_slot_gpu(slot, gpu_total_bytes)) {
      const ReadbackColorSpec cspec = resolve_readback_color(*storage, target);

      ReadbackUniforms ubo{};
      ubo.width = target.width;
      ubo.height = target.height;
      ubo.src_transfer = cspec.src_tf;
      ubo.dst_transfer = cspec.dst_tf;
      ubo.dst_bgra = (target.format == hal::PixelFormat::bgra8) ? 1U : 0U;
      ubo.apply_gamut = cspec.apply_gamut ? 1U : 0U;
      ubo.unpremultiply = unpremultiply_to_straight ? 1U : 0U;
      ubo.y_stride_u32 = y_stride_u32;
      ubo.uv_stride_u32 = uv_stride_u32;
      ubo.dither_enabled = (storage->format == hal::PixelFormat::rgba16f || active_lut != nullptr ||
                            cspec.apply_gamut || cspec.src_tf != cspec.dst_tf)
                               ? 1U
                               : 0U;
      if (is_yuv) {
        ubo.y_offset = cspec.r2y.y_offset;
        ubo.y_scale = cspec.r2y.y_scale;
        ubo.uv_offset = cspec.r2y.uv_offset;
        ubo.uv_scale = cspec.r2y.uv_scale;
        ubo.kr = cspec.r2y.kr;
        ubo.kg = cspec.r2y.kg;
        ubo.kb = cspec.r2y.kb;
      }
      if (cspec.apply_gamut) {
        for (int i = 0; i < 3; ++i) {
          ubo.gamut_row0[i] = cspec.gm.m[0][i];
          ubo.gamut_row1[i] = cspec.gm.m[1][i];
          ubo.gamut_row2[i] = cspec.gm.m[2][i];
        }
      }

      VkImageView lut_view = readback_compute.dummy_lut.view;
      if (active_lut != nullptr) {
        lut_view = ensure_readback_lut_view(active_lut);
        if (lut_view != readback_compute.dummy_lut.view) {
          ubo.lut_size = static_cast<float>(active_lut->edge_size);
          ubo.lut_shaper = (active_lut->shaper == core::ColorShaperMode::acescct) ? 1U : 0U;
          for (int i = 0; i < 3; ++i) {
            ubo.lut_domain_min[i] = active_lut->domain_min[static_cast<std::size_t>(i)];
            const float span = active_lut->domain_max[static_cast<std::size_t>(i)] -
                               active_lut->domain_min[static_cast<std::size_t>(i)];
            ubo.lut_domain_inv_span[i] = (span > 1e-6F) ? (1.0F / span) : 1.0F;
          }
        }
      }
      std::memcpy(slot.ubo_mapped, &ubo, sizeof(ubo));

      VkDescriptorImageInfo src_info{};
      src_info.sampler = readback_compute.linear_sampler;
      src_info.imageView = storage->planes[0].view;
      src_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

      VkDescriptorImageInfo lut_info{};
      lut_info.sampler = readback_compute.linear_sampler;
      lut_info.imageView = lut_view;
      lut_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

      VkDescriptorBufferInfo y_buf_info{};
      y_buf_info.buffer = slot.device_buffer;
      y_buf_info.offset = 0;
      y_buf_info.range = gpu_y_bytes;

      VkDescriptorBufferInfo uv_buf_info{};
      uv_buf_info.buffer = slot.device_buffer;
      uv_buf_info.offset = is_yuv ? gpu_uv_offset : 0;
      uv_buf_info.range = is_yuv ? gpu_uv_bytes : gpu_y_bytes;

      VkDescriptorBufferInfo ubo_info{};
      ubo_info.buffer = slot.ubo_buffer;
      ubo_info.offset = 0;
      ubo_info.range = sizeof(ReadbackUniforms);

      std::array<VkWriteDescriptorSet, 5> writes{};
      writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      writes[0].dstSet = slot.desc_set;
      writes[0].dstBinding = 0;
      writes[0].descriptorCount = 1;
      writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      writes[0].pImageInfo = &src_info;

      writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      writes[1].dstSet = slot.desc_set;
      writes[1].dstBinding = 1;
      writes[1].descriptorCount = 1;
      writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      writes[1].pImageInfo = &lut_info;

      writes[2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      writes[2].dstSet = slot.desc_set;
      writes[2].dstBinding = 2;
      writes[2].descriptorCount = 1;
      writes[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      writes[2].pBufferInfo = &y_buf_info;

      writes[3].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      writes[3].dstSet = slot.desc_set;
      writes[3].dstBinding = 3;
      writes[3].descriptorCount = 1;
      writes[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      writes[3].pBufferInfo = &uv_buf_info;

      writes[4].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      writes[4].dstSet = slot.desc_set;
      writes[4].dstBinding = 4;
      writes[4].descriptorCount = 1;
      writes[4].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
      writes[4].pBufferInfo = &ubo_info;
      vkUpdateDescriptorSets(device, static_cast<std::uint32_t>(writes.size()), writes.data(), 0,
                             nullptr);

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

      // 确保前序渲染写入对 Compute Shader 可见，同时源纹理保持 SHADER_READ_ONLY_OPTIMAL 不改 layout。
      vk_cmd_transition_image(slot.cmd, storage->planes[0].image,
                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                  VK_PIPELINE_STAGE_TRANSFER_BIT,
                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                              VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                              VK_ACCESS_SHADER_READ_BIT);

      VkPipeline pipe =
          is_nv12 ? readback_compute.pipe_nv12
                  : (is_p010 ? readback_compute.pipe_p010 : readback_compute.pipe_u8);
      vkCmdBindPipeline(slot.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
      vkCmdBindDescriptorSets(slot.cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                              readback_compute.pipeline_layout, 0, 1, &slot.desc_set, 0, nullptr);

      const std::uint32_t dispatch_w = is_nv12 ? y_stride_u32 : (is_p010 ? cw : target.width);
      const std::uint32_t dispatch_h = is_yuv ? ch : target.height;
      vkCmdDispatch(slot.cmd, (dispatch_w + 15U) / 16U, (dispatch_h + 15U) / 16U, 1U);

      VkBufferMemoryBarrier buf_barrier{};
      buf_barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
      buf_barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      buf_barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
      buf_barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      buf_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      buf_barrier.buffer = slot.device_buffer;
      buf_barrier.offset = 0;
      buf_barrier.size = gpu_total_bytes;
      vkCmdPipelineBarrier(slot.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &buf_barrier, 0,
                           nullptr);

      VkBufferCopy copy_region{};
      copy_region.srcOffset = 0;
      copy_region.dstOffset = 0;
      copy_region.size = gpu_total_bytes;
      vkCmdCopyBuffer(slot.cmd, slot.device_buffer, slot.buffer, 1, &copy_region);

      if (vkEndCommandBuffer(slot.cmd) != VK_SUCCESS) {
        return core::ErrorCode::render_failed;
      }
      if (!submit_and_wait_readback(*this, slot, frame.sync().seq,
                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT)) {
        return core::ErrorCode::render_failed;
      }

      const auto* src_bytes = static_cast<const std::uint8_t*>(slot.mapped);
      copy_plane_2d(target.data, dst_stride, src_bytes, static_cast<std::size_t>(gpu_y_row_bytes),
                    dst_row_bytes, target.height);
      if (is_yuv) {
        copy_plane_2d(target.uv_data, uv_dst_stride, src_bytes + gpu_uv_offset,
                      static_cast<std::size_t>(gpu_uv_row_bytes), uv_row_bytes, ch);
      }
      return {};
    }
    return core::ErrorCode::render_failed;
  }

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
  if (!submit_and_wait_readback(*this, slot, frame.sync().seq, VK_PIPELINE_STAGE_TRANSFER_BIT)) {
    return core::ErrorCode::render_failed;
  }

  // 同格式 8-bit 直通回读（BGRA8→BGRA8 / RGBA8→RGBA8，无色彩转换/LUT/反预乘）。
  copy_plane_2d(target.data, dst_stride, static_cast<const std::uint8_t*>(slot.mapped),
                src_row_bytes, dst_row_bytes, target.height);
  return {};
}

}  // namespace yacut::platform::vulkan
