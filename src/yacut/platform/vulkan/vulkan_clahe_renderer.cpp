// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// Vulkan CLAHE Renderer：内置 builtin: "clahe" 局部对比度增强 / 去雾 GPU 渲染器。
// 零 GPU->CPU 回读，单条 VkCommandBuffer 内顺序编排：
//   Compute 1 (clahe_hist.comp)  -> 分块 128-bin ACEScct Log 亮度直方图
//   Compute 2 (clahe_cdf.comp)   -> 全局直方图混合 + clip_limit 截断重分配 + 128xN R32F CDF 纹理
//   Fragment  (clahe_apply.frag) -> 四邻块中心双线性 CDF 查表 + 保色相亮度增益混合

#include "yacut/platform/vulkan/vulkan_renderer_internal.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>

#include "yacut/core/color_math.hpp"
#include "yacut/core/coroutine/callback_awaiter.hpp"
#include "yacut/core/executor/executor.hpp"

namespace yacut::platform::vulkan {
namespace {

constexpr std::uint32_t kMaxClaheTiles = 256U;
constexpr std::uint32_t kClaheBins = 128U;
constexpr VkDeviceSize kClaheHistBytes =
    static_cast<VkDeviceSize>(kMaxClaheTiles) * kClaheBins * sizeof(std::uint32_t);

bool ensure_slot_clahe_resources(VulkanGpuContext::Impl& ctx_impl, CommandSlot& slot) noexcept {
  if (slot.clahe_hist_buffer == VK_NULL_HANDLE) {
    if (!ctx_impl.create_buffer(kClaheHistBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, slot.clahe_hist_buffer,
                                slot.clahe_hist_memory)) {
      return false;
    }
  }
  if (slot.clahe_cdf_plane.image == VK_NULL_HANDLE) {
    if (!ctx_impl.create_image_plane(
            VK_FORMAT_R32_SFLOAT, kClaheBins, kMaxClaheTiles,
            VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, slot.clahe_cdf_plane)) {
      return false;
    }
  }
  return slot.clahe_hist_buffer != VK_NULL_HANDLE &&
         slot.clahe_cdf_plane.view != VK_NULL_HANDLE;
}

}  // namespace

core::Task<core::Expected<hal::RenderResult>> VulkanRenderer::render(
    const hal::ClaheRequest& request, const core::VideoToken& token) {
  co_await core::schedule_on(context_.executor());

  if (!valid() || !impl_->clahe_ready) {
    co_return core::ErrorCode::not_ready;
  }
  const auto started = std::chrono::steady_clock::now();
  const hal::TextureDescriptor out_desc = request.output;
  Impl::PreparedOffscreen prep{};
  if (const core::ErrorCode err = impl_->prepare_offscreen(
          context_, request.input, out_desc, request.output_color, token, prep);
      err != core::ErrorCode::none) {
    co_return err;
  }
  const VulkanTextureStorage* in_storage = prep.in_storage;
  VulkanTextureStorage* out_storage = prep.out_storage;
  const std::size_t fmt_idx = prep.fmt_idx;
  VkFramebuffer fb = prep.fb;

  const std::uint32_t tiles_x = std::clamp(request.tiles_x, 2U, 16U);
  const std::uint32_t tiles_y = std::clamp(request.tiles_y, 2U, 16U);
  const std::uint32_t num_tiles = tiles_x * tiles_y;

  ClahePushConstants pc{};
  pc.width = in_storage->width;
  pc.height = in_storage->height;
  pc.tiles_x = tiles_x;
  pc.tiles_y = tiles_y;
  pc.clip_limit = std::clamp(request.clip_limit, 1.0F, 10.0F);
  pc.strength = std::clamp(request.strength, 0.0F, 1.0F);
  pc.global_blend = std::clamp(request.global_blend, 0.0F, 1.0F);
  pc.src_transfer =
      (in_storage->format == hal::PixelFormat::rgba16f &&
       in_storage->color.transfer == hal::TransferFunction::linear)
          ? core::color_math::kTransferLinear
          : core::color_math::transfer_code(in_storage->color.transfer);
  pc.dst_transfer =
      (out_desc.format == hal::PixelFormat::rgba16f &&
       out_storage->color.transfer == hal::TransferFunction::linear)
          ? core::color_math::kTransferLinear
          : core::color_math::transfer_code(out_storage->color.transfer);

  core::FrameRef out_frame(std::move(prep.out_handle));
  const bool async =
      (out_desc.kind == hal::TextureKind::native_texture) && impl_->ctx_impl->timeline_available();
  std::uint64_t seq = 0;
  std::shared_ptr<core::CallbackAwaiter> done;

  {
    std::lock_guard<std::mutex> block(impl_->batch_mutex);
    CommandSlot* slot = nullptr;
    const std::uint64_t wait_seq = request.input.sync().seq;
    if (!impl_->begin_or_continue_batch_locked(wait_seq, /*require_fresh_clahe=*/true, slot)) {
      co_return core::ErrorCode::render_failed;
    }

    std::array<VkDescriptorSetLayout, 3> set_layouts{
        impl_->set_layout_clahe_hist,
        impl_->set_layout_clahe_cdf,
        impl_->set_layout_2,
    };
    std::array<VkDescriptorSet, 3> desc_sets{VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    if (!impl_->allocate_desc_sets_or_flush_locked(
            wait_seq, /*require_fresh_clahe=*/true, static_cast<std::uint32_t>(set_layouts.size()),
            set_layouts.data(), desc_sets.data(), slot)) {
      if (impl_->active_batch.op_count == 0) {
        impl_->abort_empty_batch_locked();
      }
      co_return core::ErrorCode::render_failed;
    }

    if (!ensure_slot_clahe_resources(*impl_->ctx_impl, *slot)) {
      if (impl_->active_batch.op_count == 0) {
        impl_->abort_empty_batch_locked();
      }
      co_return core::ErrorCode::render_failed;
    }

    VkDevice dev = impl_->ctx_impl->device;
    const VkDescriptorSet ds_hist = desc_sets[0];
    const VkDescriptorSet ds_cdf = desc_sets[1];
    const VkDescriptorSet ds_apply = desc_sets[2];

    VkDescriptorImageInfo src_img_info{};
    src_img_info.sampler = impl_->linear_sampler;
    src_img_info.imageView = in_storage->planes[0].view;
    src_img_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkDescriptorBufferInfo hist_buf_info{};
    hist_buf_info.buffer = slot->clahe_hist_buffer;
    hist_buf_info.offset = 0;
    hist_buf_info.range = kClaheHistBytes;

    VkDescriptorImageInfo cdf_storage_info{};
    cdf_storage_info.sampler = VK_NULL_HANDLE;
    cdf_storage_info.imageView = slot->clahe_cdf_plane.view;
    cdf_storage_info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

    VkDescriptorImageInfo cdf_sampled_info{};
    cdf_sampled_info.sampler = impl_->linear_sampler;
    cdf_sampled_info.imageView = slot->clahe_cdf_plane.view;
    cdf_sampled_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    std::array<VkWriteDescriptorSet, 6> writes{};
    // ds_hist: binding 0 = tex_src, binding 1 = hist_buf
    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].dstSet = ds_hist;
    writes[0].dstBinding = 0U;
    writes[0].descriptorCount = 1;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[0].pImageInfo = &src_img_info;

    writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[1].dstSet = ds_hist;
    writes[1].dstBinding = 1U;
    writes[1].descriptorCount = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[1].pBufferInfo = &hist_buf_info;

    // ds_cdf: binding 0 = hist_buf, binding 1 = cdf_img (storage image)
    writes[2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[2].dstSet = ds_cdf;
    writes[2].dstBinding = 0U;
    writes[2].descriptorCount = 1;
    writes[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[2].pBufferInfo = &hist_buf_info;

    writes[3].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[3].dstSet = ds_cdf;
    writes[3].dstBinding = 1U;
    writes[3].descriptorCount = 1;
    writes[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[3].pImageInfo = &cdf_storage_info;

    // ds_apply: binding 0 = tex_src, binding 1 = tex_cdf (sampled image)
    writes[4].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[4].dstSet = ds_apply;
    writes[4].dstBinding = 0U;
    writes[4].descriptorCount = 1;
    writes[4].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[4].pImageInfo = &src_img_info;

    writes[5].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[5].dstSet = ds_apply;
    writes[5].dstBinding = 1U;
    writes[5].descriptorCount = 1;
    writes[5].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[5].pImageInfo = &cdf_sampled_info;

    vkUpdateDescriptorSets(dev, static_cast<std::uint32_t>(writes.size()), writes.data(), 0,
                           nullptr);

    // 若上游同批 RenderPass 刚写入输入纹理，显式同步 COLOR_ATTACHMENT_OUTPUT -> COMPUTE_SHADER。
    if (auto* in_mut =
            hal::texture_storage_cast<VulkanTextureStorage>(request.input.mutable_payload());
        in_mut != nullptr) {
      vk_ensure_shader_read_layout(slot->cmd, *in_mut, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    }
    VkMemoryBarrier upstream_to_compute{};
    upstream_to_compute.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    upstream_to_compute.srcAccessMask =
        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    upstream_to_compute.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(
        slot->cmd,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &upstream_to_compute, 0, nullptr, 0, nullptr);

    // Transition CDF image UNDEFINED -> GENERAL for Compute 2 storage write.
    VkImageMemoryBarrier cdf_to_general{};
    cdf_to_general.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    cdf_to_general.srcAccessMask = 0;
    cdf_to_general.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    cdf_to_general.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    cdf_to_general.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    cdf_to_general.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    cdf_to_general.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    cdf_to_general.image = slot->clahe_cdf_plane.image;
    cdf_to_general.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    cdf_to_general.subresourceRange.baseMipLevel = 0;
    cdf_to_general.subresourceRange.levelCount = 1;
    cdf_to_general.subresourceRange.baseArrayLayer = 0;
    cdf_to_general.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(slot->cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                         &cdf_to_general);

    // Pass 1: Compute per-tile 128-bin histograms.
    vkCmdBindPipeline(slot->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, impl_->cps_clahe_hist);
    vkCmdBindDescriptorSets(slot->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, impl_->layout_clahe_hist, 0,
                            1, &ds_hist, 0, nullptr);
    vkCmdPushConstants(slot->cmd, impl_->layout_clahe_hist, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                       sizeof(pc), &pc);
    vkCmdDispatch(slot->cmd, tiles_x, tiles_y, 1U);

    // Barrier: hist_buf Compute write -> Compute read.
    VkBufferMemoryBarrier hist_barrier{};
    hist_barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    hist_barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    hist_barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    hist_barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    hist_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    hist_barrier.buffer = slot->clahe_hist_buffer;
    hist_barrier.offset = 0;
    hist_barrier.size = kClaheHistBytes;
    vkCmdPipelineBarrier(slot->cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 1, &hist_barrier, 0,
                         nullptr);

    // Pass 2: Compute global-blended clipped CDF into 128xN R32F image.
    vkCmdBindPipeline(slot->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, impl_->cps_clahe_cdf);
    vkCmdBindDescriptorSets(slot->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, impl_->layout_clahe_cdf, 0,
                            1, &ds_cdf, 0, nullptr);
    vkCmdPushConstants(slot->cmd, impl_->layout_clahe_cdf, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                       sizeof(pc), &pc);
    vkCmdDispatch(slot->cmd, num_tiles, 1U, 1U);

    // Barrier: cdf_img GENERAL (Compute write) -> SHADER_READ_ONLY_OPTIMAL (Fragment read).
    VkImageMemoryBarrier cdf_to_read{};
    cdf_to_read.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    cdf_to_read.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    cdf_to_read.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    cdf_to_read.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    cdf_to_read.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    cdf_to_read.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    cdf_to_read.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    cdf_to_read.image = slot->clahe_cdf_plane.image;
    cdf_to_read.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    cdf_to_read.subresourceRange.baseMipLevel = 0;
    cdf_to_read.subresourceRange.levelCount = 1;
    cdf_to_read.subresourceRange.baseArrayLayer = 0;
    cdf_to_read.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(slot->cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                         &cdf_to_read);
    slot->clahe_cdf_plane.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    // Pass 3: Fullscreen fragment bilinear CDF apply.
    VkRenderPassBeginInfo rp_begin{};
    rp_begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rp_begin.renderPass = impl_->rp_convert[fmt_idx];
    rp_begin.framebuffer = fb;
    rp_begin.renderArea.offset = {0, 0};
    rp_begin.renderArea.extent = {out_desc.width, out_desc.height};

    vkCmdBeginRenderPass(slot->cmd, &rp_begin, VK_SUBPASS_CONTENTS_INLINE);

    VkViewport vp{};
    vp.x = 0.0F;
    vp.y = 0.0F;
    vp.width = static_cast<float>(out_desc.width);
    vp.height = static_cast<float>(out_desc.height);
    vp.minDepth = 0.0F;
    vp.maxDepth = 1.0F;
    vkCmdSetViewport(slot->cmd, 0, 1, &vp);

    VkRect2D scissor{};
    scissor.offset = {0, 0};
    scissor.extent = {out_desc.width, out_desc.height};
    vkCmdSetScissor(slot->cmd, 0, 1, &scissor);

    vkCmdBindPipeline(slot->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, impl_->pso_clahe_apply[fmt_idx]);
    vkCmdBindDescriptorSets(slot->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, impl_->layout_clahe_apply, 0,
                            1, &ds_apply, 0, nullptr);
    vkCmdPushConstants(slot->cmd, impl_->layout_clahe_apply, VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                       sizeof(pc), &pc);
    vkCmdDraw(slot->cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(slot->cmd);

    out_storage->planes[0].layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    impl_->active_batch.used_clahe = true;
    impl_->active_batch.held_frames.push_back(request.input);
    impl_->active_batch.held_frames.push_back(out_frame);

    if (!impl_->finish_batched_op_locked(/*force_sync_flush=*/!async, done, seq)) {
      co_return core::ErrorCode::render_failed;
    }
    if (async) {
      out_frame.set_sync(core::FrameSync{seq});
      out_storage->completion_fence = seq;
    }
  }
  if (!async) {
    co_await *done;
  }

  if (token.cancelled()) {
    co_return core::ErrorCode::cancelled;
  }
  const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - started);
  impl_->latency_ns.store(elapsed.count(), std::memory_order_relaxed);
  co_return hal::RenderResult{std::move(out_frame), async ? seq : 0, elapsed};
}

}  // namespace yacut::platform::vulkan
