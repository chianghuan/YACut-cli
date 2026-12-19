// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// Compositor Renderer：多轨图层合成 Pass。
//
// 按 request.layers 的顺序在同一个 RenderPass 内逐层绘制（4×4 transform / opacity /
// source_over·add·multiply），一次提交完成整帧合成；native_texture 输出异步返回，
// cpu_buffer 输出（导出 / 抓帧 / 单测）在返回前强制等到主机可见像素。
// 管线、命令槽与提交都来自 vulkan_renderer.cpp 建立的同一份 Impl。

#include "yacut/platform/vulkan/vulkan_renderer_internal.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "yacut/core/coroutine/callback_awaiter.hpp"
#include "yacut/core/executor/executor.hpp"

namespace yacut::platform::vulkan {
namespace {

bool is_programmable_blend(hal::BlendMode mode) noexcept {
  return mode == hal::BlendMode::overlay || mode == hal::BlendMode::soft_light;
}

std::size_t fixed_blend_index(hal::BlendMode mode) noexcept {
  switch (mode) {
    case hal::BlendMode::add:
      return 1U;
    case hal::BlendMode::multiply:
      return 2U;
    case hal::BlendMode::screen:
      return 3U;
    case hal::BlendMode::source_over:
    default:
      return 0U;
  }
}

void cmd_set_viewport_scissor(VkCommandBuffer cmd, std::uint32_t width,
                              std::uint32_t height) noexcept {
  VkViewport vp{};
  vp.x = 0.0F;
  vp.y = 0.0F;
  vp.width = static_cast<float>(width);
  vp.height = static_cast<float>(height);
  vp.minDepth = 0.0F;
  vp.maxDepth = 1.0F;
  vkCmdSetViewport(cmd, 0, 1, &vp);

  VkRect2D scissor{};
  scissor.offset = {0, 0};
  scissor.extent = {width, height};
  vkCmdSetScissor(cmd, 0, 1, &scissor);
}

}  // namespace

core::Task<core::Expected<hal::RenderResult>> VulkanRenderer::render(
    const hal::RenderRequest& request, const core::VideoToken& token) {
  co_await core::schedule_on(context_.executor());

  if (!valid()) {
    co_return core::ErrorCode::not_ready;
  }
  if (token.cancelled()) {
    co_return core::ErrorCode::cancelled;
  }
  if (request.layers.size() > kMaxLayerCount) {
    co_return core::ErrorCode::invalid_argument;
  }
  // 输出形态完全由请求决定，本次校验取代此前的会话级 configure。
  const hal::TextureDescriptor out_desc = request.output;
  if (out_desc.width == 0 || out_desc.height == 0 || out_desc.width > kMaxTextureSize ||
      out_desc.height > kMaxTextureSize) {
    co_return core::ErrorCode::invalid_argument;
  }
  if (out_desc.format != hal::PixelFormat::bgra8 && out_desc.format != hal::PixelFormat::rgba8 &&
      out_desc.format != hal::PixelFormat::rgba16f) {
    co_return core::ErrorCode::unsupported_format;
  }
  if (out_desc.kind != hal::TextureKind::native_texture &&
      out_desc.kind != hal::TextureKind::cpu_buffer) {
    co_return core::ErrorCode::unsupported_format;
  }
  if (request.output_color.hdr()) {
    co_return core::ErrorCode::unsupported_format;
  }

  const auto started = std::chrono::steady_clock::now();
  core::BufferHandle out_handle = context_.texture_pool(out_desc).acquire();
  if (!out_handle.valid()) {
    co_return core::ErrorCode::render_failed;
  }
  auto* out_storage = hal::texture_storage_cast<VulkanTextureStorage>(out_handle.data());
  out_storage->color = request.output_color;
  out_storage->color.alpha = hal::AlphaMode::premultiplied;
  if (out_desc.format == hal::PixelFormat::rgba16f) {
    out_storage->color.bit_depth = hal::BitDepth::float16;
  }
  out_storage->completion_fence = 0;

  const std::size_t fmt_idx = format_index(out_desc.format);
  VkFramebuffer fb = ensure_framebuffer(*out_storage, impl_->rp_compose[fmt_idx]);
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

  VkCommandBufferBeginInfo begin_info{};
  begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (vkBeginCommandBuffer(slot->cmd, &begin_info) != VK_SUCCESS) {
    impl_->release_slot(slot);
    co_return core::ErrorCode::render_failed;
  }

  VkClearValue clear_val{};
  clear_val.color =
      request.clear_transparent ? VkClearColorValue{{0.0F, 0.0F, 0.0F, 0.0F}}
                                : VkClearColorValue{{0.0F, 0.0F, 0.0F, 1.0F}};

  auto begin_pass = [&](VkRenderPass rp, VkFramebuffer target_fb, bool with_clear) noexcept {
    VkRenderPassBeginInfo rp_begin{};
    rp_begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rp_begin.renderPass = rp;
    rp_begin.framebuffer = target_fb;
    rp_begin.renderArea.offset = {0, 0};
    rp_begin.renderArea.extent = {out_desc.width, out_desc.height};
    if (with_clear) {
      rp_begin.clearValueCount = 1;
      rp_begin.pClearValues = &clear_val;
    }
    vkCmdBeginRenderPass(slot->cmd, &rp_begin, VK_SUBPASS_CONTENTS_INLINE);
    cmd_set_viewport_scissor(slot->cmd, out_desc.width, out_desc.height);
  };

  const bool is_linear_working =
      (request.output_color.transfer == hal::TransferFunction::linear) ||
      (out_desc.format == hal::PixelFormat::rgba16f &&
       request.output_color.transfer == hal::TransferFunction::unspecified);

  VulkanTextureStorage* cur_storage = out_storage;
  VkFramebuffer cur_fb = fb;
  core::BufferHandle ping_pong_handle;
  VulkanTextureStorage* other_storage = nullptr;
  VkFramebuffer other_fb = VK_NULL_HANDLE;

  begin_pass(impl_->rp_compose[fmt_idx], cur_fb, /*with_clear=*/true);
  bool pass_active = true;

  auto held_frames = std::make_shared<std::vector<core::FrameRef>>();
  held_frames->reserve(request.layers.size() + 2U);

  for (const hal::RenderLayer& layer : request.layers) {
    if (!layer.texture.valid() || layer.opacity <= 0.0F) {
      continue;
    }
    const auto* src_storage = hal::texture_storage_cast<VulkanTextureStorage>(layer.texture.payload());
    if (src_storage == nullptr || src_storage->width == 0 ||
        src_storage->height == 0) {
      continue;
    }
    if (src_storage->plane_count == 0 || src_storage->planes[0].view == VK_NULL_HANDLE) {
      if (pass_active) {
        vkCmdEndRenderPass(slot->cmd);
      }
      impl_->release_slot(slot);
      co_return core::ErrorCode::unsupported_format;
    }

    const float crop_u0 = std::clamp(layer.crop_rect[0], 0.0F, 1.0F);
    const float crop_v0 = std::clamp(layer.crop_rect[1], 0.0F, 1.0F);
    const float crop_u1 = std::clamp(layer.crop_rect[2], 0.0F, 1.0F);
    const float crop_v1 = std::clamp(layer.crop_rect[3], 0.0F, 1.0F);
    if (crop_u1 <= crop_u0 || crop_v1 <= crop_v0) {
      continue;
    }

    if (!is_programmable_blend(layer.blend)) {
      if (!pass_active) {
        begin_pass(impl_->rp_compose_load[fmt_idx], cur_fb, /*with_clear=*/false);
        pass_active = true;
      }

      VkDescriptorSetAllocateInfo ds_alloc{};
      ds_alloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
      ds_alloc.descriptorPool = slot->desc_pool;
      ds_alloc.descriptorSetCount = 1;
      ds_alloc.pSetLayouts = &impl_->set_layout_1;
      VkDescriptorSet desc_set = VK_NULL_HANDLE;
      if (vkAllocateDescriptorSets(dev, &ds_alloc, &desc_set) != VK_SUCCESS) {
        vkCmdEndRenderPass(slot->cmd);
        impl_->release_slot(slot);
        co_return core::ErrorCode::render_failed;
      }

      VkDescriptorImageInfo img_info{};
      img_info.sampler = impl_->linear_sampler;
      img_info.imageView = src_storage->planes[0].view;
      img_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

      VkWriteDescriptorSet write{};
      write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      write.dstSet = desc_set;
      write.dstBinding = 0;
      write.descriptorCount = 1;
      write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      write.pImageInfo = &img_info;
      vkUpdateDescriptorSets(dev, 1, &write, 0, nullptr);

      const std::size_t blend_idx = fixed_blend_index(layer.blend);
      vkCmdBindPipeline(slot->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                        impl_->pso_compose[fmt_idx][blend_idx]);
      vkCmdBindDescriptorSets(slot->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, impl_->layout_compose, 0,
                              1, &desc_set, 0, nullptr);

      ComposePushConstants pc{};
      for (int i = 0; i < 4; ++i) {
        pc.col0[i] = layer.transform[static_cast<std::size_t>(0 + i)];
        pc.col1[i] = layer.transform[static_cast<std::size_t>(4 + i)];
        pc.col2[i] = layer.transform[static_cast<std::size_t>(8 + i)];
        pc.col3[i] = layer.transform[static_cast<std::size_t>(12 + i)];
      }
      pc.src_size[0] = static_cast<float>(src_storage->width);
      pc.src_size[1] = static_cast<float>(src_storage->height);
      pc.dst_size[0] = static_cast<float>(out_desc.width);
      pc.dst_size[1] = static_cast<float>(out_desc.height);
      pc.opacity = std::clamp(layer.opacity, 0.0F, 1.0F);
      pc.multiply_mode = layer.blend == hal::BlendMode::multiply ? 1U : 0U;
      pc.src_is_straight = (src_storage->color.alpha == hal::AlphaMode::straight) ? 1U : 0U;
      pc.pad1 = 0U;
      pc.crop_rect[0] = crop_u0;
      pc.crop_rect[1] = crop_v0;
      pc.crop_rect[2] = crop_u1;
      pc.crop_rect[3] = crop_v1;

      vkCmdPushConstants(slot->cmd, impl_->layout_compose,
                         VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc),
                         &pc);
      vkCmdDraw(slot->cmd, 4, 1, 0, 0);
      held_frames->push_back(layer.texture);
      continue;
    }

    // 可编程 ping-pong 混合路径（overlay / soft_light）：仅在遇到该类图层时按需懒分配第二 RT。
    const float m00 = layer.transform[0];
    const float m10 = layer.transform[1];
    const float m01 = layer.transform[4];
    const float m11 = layer.transform[5];
    const float tx = layer.transform[12];
    const float ty = layer.transform[13];
    const float det = m00 * m11 - m01 * m10;
    if (std::abs(det) < 1e-8F) {
      continue;
    }
    const float inv_det = 1.0F / det;

    if (pass_active) {
      vkCmdEndRenderPass(slot->cmd);
      pass_active = false;
    }

    if (!ping_pong_handle.valid()) {
      hal::TextureDescriptor ping_desc = out_desc;
      ping_desc.kind = hal::TextureKind::native_texture;
      ping_pong_handle = context_.texture_pool(ping_desc).acquire();
      if (!ping_pong_handle.valid()) {
        impl_->release_slot(slot);
        co_return core::ErrorCode::render_failed;
      }
      other_storage = hal::texture_storage_cast<VulkanTextureStorage>(ping_pong_handle.data());
      other_fb = ensure_framebuffer(*other_storage, impl_->rp_compose[fmt_idx]);
      if (other_fb == VK_NULL_HANDLE) {
        impl_->release_slot(slot);
        co_return core::ErrorCode::render_failed;
      }
    }

    VkDescriptorSetAllocateInfo ds_alloc{};
    ds_alloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ds_alloc.descriptorPool = slot->desc_pool;
    ds_alloc.descriptorSetCount = 1;
    ds_alloc.pSetLayouts = &impl_->set_layout_2;
    VkDescriptorSet desc_set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(dev, &ds_alloc, &desc_set) != VK_SUCCESS) {
      impl_->release_slot(slot);
      co_return core::ErrorCode::render_failed;
    }

    std::array<VkDescriptorImageInfo, 2> img_infos{};
    img_infos[0].sampler = impl_->linear_sampler;
    img_infos[0].imageView = src_storage->planes[0].view;
    img_infos[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    img_infos[1].sampler = impl_->linear_sampler;
    img_infos[1].imageView = cur_storage->planes[0].view;
    img_infos[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    std::array<VkWriteDescriptorSet, 2> writes{};
    for (std::uint32_t b = 0; b < 2U; ++b) {
      writes[b].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      writes[b].dstSet = desc_set;
      writes[b].dstBinding = b;
      writes[b].descriptorCount = 1;
      writes[b].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      writes[b].pImageInfo = &img_infos[b];
    }
    vkUpdateDescriptorSets(dev, static_cast<std::uint32_t>(writes.size()), writes.data(), 0,
                           nullptr);

    begin_pass(impl_->rp_convert[fmt_idx], other_fb, /*with_clear=*/false);
    vkCmdBindPipeline(slot->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                      impl_->pso_compose_blend[fmt_idx]);
    vkCmdBindDescriptorSets(slot->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            impl_->layout_compose_blend, 0, 1, &desc_set, 0, nullptr);

    ComposeBlendPushConstants bpc{};
    bpc.inv_mat[0] = m11 * inv_det;
    bpc.inv_mat[1] = -m01 * inv_det;
    bpc.inv_mat[2] = -m10 * inv_det;
    bpc.inv_mat[3] = m00 * inv_det;
    bpc.translate[0] = tx;
    bpc.translate[1] = ty;
    bpc.src_size[0] = static_cast<float>(src_storage->width);
    bpc.src_size[1] = static_cast<float>(src_storage->height);
    bpc.dst_size[0] = static_cast<float>(out_desc.width);
    bpc.dst_size[1] = static_cast<float>(out_desc.height);
    bpc.opacity = std::clamp(layer.opacity, 0.0F, 1.0F);
    bpc.blend_mode = (layer.blend == hal::BlendMode::overlay) ? 0U : 1U;
    bpc.src_is_straight = (src_storage->color.alpha == hal::AlphaMode::straight) ? 1U : 0U;
    bpc.is_linear = is_linear_working ? 1U : 0U;
    bpc.pad0[0] = 0.0F;
    bpc.pad0[1] = 0.0F;
    bpc.crop_rect[0] = crop_u0;
    bpc.crop_rect[1] = crop_v0;
    bpc.crop_rect[2] = crop_u1;
    bpc.crop_rect[3] = crop_v1;

    vkCmdPushConstants(slot->cmd, impl_->layout_compose_blend, VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                       sizeof(bpc), &bpc);
    vkCmdDraw(slot->cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(slot->cmd);

    std::swap(cur_storage, other_storage);
    std::swap(cur_fb, other_fb);
    held_frames->push_back(layer.texture);
  }

  if (pass_active) {
    vkCmdEndRenderPass(slot->cmd);
  }

  if (out_desc.kind == hal::TextureKind::cpu_buffer) {
    if (out_storage->readback_buffer == VK_NULL_HANDLE || out_storage->readback_mapped == nullptr) {
      impl_->release_slot(slot);
      co_return core::ErrorCode::render_failed;
    }
    vk_cmd_transition_image(slot->cmd, cur_storage->planes[0].image,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                            VK_ACCESS_TRANSFER_READ_BIT);

    VkBufferImageCopy region{};
    region.bufferOffset = 0;
    region.bufferRowLength = 0;
    region.bufferImageHeight = 0;
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = 0;
    region.imageSubresource.baseArrayLayer = 0;
    region.imageSubresource.layerCount = 1;
    region.imageExtent = {out_desc.width, out_desc.height, 1};
    vkCmdCopyImageToBuffer(slot->cmd, cur_storage->planes[0].image,
                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out_storage->readback_buffer, 1,
                           &region);

    VkMemoryBarrier mem_barrier{};
    mem_barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mem_barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mem_barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(slot->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                         1, &mem_barrier, 0, nullptr, 0, nullptr);
    cur_storage->planes[0].layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    if (other_storage != nullptr) {
      other_storage->planes[0].layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
  } else {
    cur_storage->planes[0].layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    if (other_storage != nullptr) {
      other_storage->planes[0].layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
  }

  if (vkEndCommandBuffer(slot->cmd) != VK_SUCCESS) {
    impl_->release_slot(slot);
    co_return core::ErrorCode::render_failed;
  }

  core::FrameRef out_frame(std::move(out_handle));
  held_frames->push_back(out_frame);
  VulkanTextureStorage* result_storage = out_storage;
  core::FrameRef result_frame = out_frame;
  if (ping_pong_handle.valid()) {
    core::FrameRef ping_frame(std::move(ping_pong_handle));
    held_frames->push_back(ping_frame);
    if (out_desc.kind == hal::TextureKind::native_texture && cur_storage != out_storage) {
      cur_storage->color = out_storage->color;
      cur_storage->completion_fence = 0;
      result_storage = cur_storage;
      result_frame = std::move(ping_frame);
    }
  }

  // 回读输出（导出 / 抓帧）必须在返回前拿到主机可见像素，其余路径异步返回。
  const bool async =
      impl_->ctx_impl->timeline_available() && out_desc.kind != hal::TextureKind::cpu_buffer;
  std::shared_ptr<core::CallbackAwaiter> done;
  if (!async) {
    done = std::make_shared<core::CallbackAwaiter>(&context_.executor());
  }

  std::uint64_t wait_seq = 0;
  for (const hal::RenderLayer& layer : request.layers) {
    if (layer.texture.valid()) {
      wait_seq = std::max(wait_seq, layer.texture.sync().seq);
    }
  }

  std::uint64_t seq = 0;
  {
    std::lock_guard<std::mutex> qlock(impl_->ctx_impl->queue_mutex);
    // 除图层真实依赖外，再等上一次分配的序号：把同队列的提交串成显式内存依赖链。
    wait_seq = std::max(wait_seq, impl_->ctx_impl->last_timeline_seq_locked());
    seq = impl_->ctx_impl->next_timeline_seq_locked();
    vkResetFences(dev, 1, &slot->fence);
    if (!impl_->ctx_impl->submit_locked(slot->cmd, slot->fence, wait_seq, seq)) {
      impl_->release_slot(slot);
      co_return core::ErrorCode::render_failed;
    }
  }

  Impl* renderer_impl = impl_.get();
  impl_->ctx_impl->enqueue_fence(slot->fence, done, [renderer_impl, slot, held_frames]() mutable {
    held_frames.reset();
    renderer_impl->release_slot(slot);
  });

  if (async) {
    result_frame.set_sync(core::FrameSync{seq});
    result_storage->completion_fence = seq;
  } else {
    co_await *done;
  }

  if (token.cancelled()) {
    co_return core::ErrorCode::cancelled;
  }

  const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - started);
  impl_->latency_ns.store(elapsed.count(), std::memory_order_relaxed);
  co_return hal::RenderResult{std::move(result_frame), async ? seq : 0, elapsed};
}

}  // namespace yacut::platform::vulkan
