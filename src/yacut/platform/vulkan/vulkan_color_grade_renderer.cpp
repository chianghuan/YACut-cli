// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// Vulkan Color Grade Renderer：内置 builtin: "color_grade" 单 Pass 调色渲染器。
// 在单个片元着色器中融合：线性 WB Gain + ACEScct Log Levels + 预烘焙 3D Look LUT。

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

core::Task<core::Expected<hal::RenderResult>> VulkanRenderer::render(
    const hal::ColorGradeRequest& request, const core::VideoToken& token) {
  co_await core::schedule_on(context_.executor());

  if (!valid()) {
    co_return core::ErrorCode::not_ready;
  }
  if (token.cancelled()) {
    co_return core::ErrorCode::cancelled;
  }
  if (!request.input.valid() || request.output.width == 0 || request.output.height == 0 ||
      request.output.width > kMaxTextureSize || request.output.height > kMaxTextureSize) {
    co_return core::ErrorCode::invalid_argument;
  }
  if (request.output.format != hal::PixelFormat::bgra8 &&
      request.output.format != hal::PixelFormat::rgba8 &&
      request.output.format != hal::PixelFormat::rgba16f) {
    co_return core::ErrorCode::unsupported_format;
  }

  const auto* in_storage =
      hal::texture_storage_cast<VulkanTextureStorage>(request.input.payload());
  if (in_storage == nullptr || in_storage->plane_count < 1U ||
      in_storage->planes[0].view == VK_NULL_HANDLE) {
    co_return core::ErrorCode::invalid_argument;
  }

  const auto started = std::chrono::steady_clock::now();
  const hal::TextureDescriptor out_desc = request.output;
  core::BufferHandle out_handle = context_.texture_pool(out_desc).acquire();
  if (!out_handle.valid()) {
    co_return core::ErrorCode::render_failed;
  }
  auto* out_storage = hal::texture_storage_cast<VulkanTextureStorage>(out_handle.data());
  if (out_storage == nullptr) {
    co_return core::ErrorCode::render_failed;
  }
  out_storage->color = request.output_color;
  if (out_desc.format == hal::PixelFormat::rgba16f) {
    out_storage->color.bit_depth = hal::BitDepth::float16;
    if (out_storage->color.transfer == hal::TransferFunction::unspecified) {
      out_storage->color.transfer = hal::TransferFunction::linear;
    }
  }
  out_storage->completion_fence = 0;

  const std::size_t fmt_idx = format_index(out_desc.format);
  VkFramebuffer fb = ensure_framebuffer(*out_storage, impl_->rp_convert[fmt_idx]);
  if (fb == VK_NULL_HANDLE) {
    co_return core::ErrorCode::render_failed;
  }

  CommandSlot* slot = impl_->acquire_slot();
  if (slot == nullptr) {
    co_return core::ErrorCode::render_failed;
  }

  VkDevice dev = impl_->ctx_impl->device;
  vkResetCommandBuffer(slot->cmd, 0);
  vkResetDescriptorPool(dev, slot->desc_pool, 0);
  VkDescriptorSetAllocateInfo ds_alloc{};
  ds_alloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  ds_alloc.descriptorPool = slot->desc_pool;
  ds_alloc.descriptorSetCount = 1;
  ds_alloc.pSetLayouts = &impl_->set_layout_cc_1;
  VkDescriptorSet desc_set = VK_NULL_HANDLE;
  if (vkAllocateDescriptorSets(dev, &ds_alloc, &desc_set) != VK_SUCCESS) {
    impl_->release_slot(slot);
    co_return core::ErrorCode::render_failed;
  }

  const core::BakedColorLut3D* active_lut =
      (request.apply_lut && request.color_lut != nullptr && request.color_lut->valid())
          ? request.color_lut.get()
          : nullptr;
  VkImageView lut_view = impl_->ensure_color_lut_view(active_lut);
  const bool lut_bound = (active_lut != nullptr && lut_view != impl_->dummy_lut.view);

  std::array<VkDescriptorImageInfo, 2> img_infos{};
  std::array<VkWriteDescriptorSet, 2> writes{};
  img_infos[0].sampler = impl_->linear_sampler;
  img_infos[0].imageView = in_storage->planes[0].view;
  img_infos[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  writes[0].dstSet = desc_set;
  writes[0].dstBinding = 0U;
  writes[0].descriptorCount = 1;
  writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  writes[0].pImageInfo = &img_infos[0];

  img_infos[1].sampler = impl_->linear_sampler;
  img_infos[1].imageView = lut_view;
  img_infos[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  writes[1].dstSet = desc_set;
  writes[1].dstBinding = 4U;
  writes[1].descriptorCount = 1;
  writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  writes[1].pImageInfo = &img_infos[1];
  vkUpdateDescriptorSets(dev, static_cast<std::uint32_t>(writes.size()), writes.data(), 0,
                         nullptr);

  VkCommandBufferBeginInfo begin_info{};
  begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (vkBeginCommandBuffer(slot->cmd, &begin_info) != VK_SUCCESS) {
    impl_->release_slot(slot);
    co_return core::ErrorCode::render_failed;
  }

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

  vkCmdBindPipeline(slot->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, impl_->pso_color_grade[fmt_idx]);
  vkCmdBindDescriptorSets(slot->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, impl_->layout_color_grade, 0,
                          1, &desc_set, 0, nullptr);

  ColorGradePushConstants pc{};
  pc.wb_gain[0] = request.wb_gain[0];
  pc.wb_gain[1] = request.wb_gain[1];
  pc.wb_gain[2] = request.wb_gain[2];
  pc.in_black = request.in_black;
  pc.in_white = request.in_white;
  pc.gamma = request.gamma;
  pc.out_black = request.out_black;
  pc.out_white = request.out_white;
  pc.lut_intensity = request.lut_intensity;
  pc.intensity = request.intensity;
  pc.lut_space = static_cast<std::uint32_t>(request.lut_space);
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

  std::uint32_t flags = 0U;
  if (request.apply_wb) flags |= 1U;
  if (request.apply_levels) flags |= 2U;
  if (lut_bound) {
    flags |= 4U;
    pc.lut_size = static_cast<float>(active_lut->edge_size);
    pc.domain_min[0] = active_lut->domain_min[0];
    pc.domain_min[1] = active_lut->domain_min[1];
    pc.domain_min[2] = active_lut->domain_min[2];
    pc.domain_max[0] = active_lut->domain_max[0];
    pc.domain_max[1] = active_lut->domain_max[1];
    pc.domain_max[2] = active_lut->domain_max[2];
  }
  pc.flags = flags;

  vkCmdPushConstants(slot->cmd, impl_->layout_color_grade, VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                     sizeof(pc), &pc);
  vkCmdDraw(slot->cmd, 3, 1, 0, 0);
  vkCmdEndRenderPass(slot->cmd);

  out_storage->planes[0].layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

  if (vkEndCommandBuffer(slot->cmd) != VK_SUCCESS) {
    impl_->release_slot(slot);
    co_return core::ErrorCode::render_failed;
  }

  core::FrameRef out_frame(std::move(out_handle));

  const bool async =
      (out_desc.kind == hal::TextureKind::native_texture) && impl_->ctx_impl->timeline_available();
  std::shared_ptr<core::CallbackAwaiter> done;
  if (!async) {
    done = std::make_shared<core::CallbackAwaiter>(&context_.executor());
  }
  std::uint64_t seq = 0;
  {
    std::lock_guard<std::mutex> qlock(impl_->ctx_impl->queue_mutex);
    const std::uint64_t wait_seq =
        std::max(request.input.sync().seq, impl_->ctx_impl->last_timeline_seq_locked());
    seq = impl_->ctx_impl->next_timeline_seq_locked();
    vkResetFences(dev, 1, &slot->fence);
    if (!impl_->ctx_impl->submit_locked(slot->cmd, slot->fence, wait_seq, seq)) {
      impl_->release_slot(slot);
      co_return core::ErrorCode::render_failed;
    }
  }

  auto keep_alive =
      std::make_shared<std::pair<core::FrameRef, core::FrameRef>>(request.input, out_frame);
  Impl* renderer_impl = impl_.get();
  impl_->ctx_impl->enqueue_fence(slot->fence, done,
                                 [renderer_impl, slot, keep_alive]() mutable {
                                   keep_alive.reset();
                                   renderer_impl->release_slot(slot);
                                 });

  if (async) {
    out_frame.set_sync(core::FrameSync{seq});
    out_storage->completion_fence = seq;
  } else {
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
