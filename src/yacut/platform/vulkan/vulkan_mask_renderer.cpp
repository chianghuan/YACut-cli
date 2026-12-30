// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// Vulkan 双图层画布空间遮罩合成渲染器（hal::IMaskRenderer）：
// - 严格亲和于 VulkanGpuContext::executor() 单线程串行执行器；
// - 顶点阶段复用 custom_fullscreen.vert（左上原点 v_uv ∈ [0, 1]），片元阶段使用 mask_apply.frag
//   （binding 1 = u_content，binding 2 = u_matte，PushConstants 传递两路逆矩阵、裁剪与模式）；
// - 支持 Alpha / InvAlpha / Luma / InvLuma 四种遮罩模式，并在 RGBA16F 线性工作空间下
//   无损保留 > 1.0 的 HDR 高光值（严禁对 content.rgb 施加 [0, 1] 截断）。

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
#include "yacut/platform/common/compositor_blend.hpp"

#include "custom_fullscreen_vert_spv.hpp"
#include "mask_apply_frag_spv.hpp"

namespace yacut::platform::vulkan {
namespace {

struct MaskApplyPushConstants {
  float content_inv_mat[4] = {1.0F, 0.0F, 0.0F, 1.0F};
  float content_crop[4] = {0.0F, 0.0F, 1.0F, 1.0F};
  float content_translate[2] = {0.0F, 0.0F};
  float content_size[2] = {1.0F, 1.0F};
  float matte_inv_mat[4] = {1.0F, 0.0F, 0.0F, 1.0F};
  float matte_crop[4] = {0.0F, 0.0F, 1.0F, 1.0F};
  float matte_translate[2] = {0.0F, 0.0F};
  float matte_size[2] = {1.0F, 1.0F};
  float dst_size[2] = {1.0F, 1.0F};
  float content_opacity = 0.0F;
  float matte_opacity = 0.0F;
  std::uint32_t mode = 0U;
  std::uint32_t flags = 0U;
  std::uint32_t pad[2] = {0U, 0U};
};
static_assert(sizeof(MaskApplyPushConstants) == 128);

void cmd_set_mask_viewport_scissor(VkCommandBuffer cmd, std::uint32_t width,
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

bool resolve_vulkan_mask_layer(const hal::RenderLayer& layer, VkImageView& out_view,
                               float out_inv_mat[4], float out_crop[4], float out_translate[2],
                               float out_size[2], float& out_opacity, bool& out_active,
                               bool& out_is_straight, core::ErrorCode& out_err) noexcept {
  out_view = VK_NULL_HANDLE;
  out_opacity = 0.0F;
  out_active = false;
  out_is_straight = false;
  out_err = core::ErrorCode::none;

  if (!layer.texture.valid()) {
    return true;
  }
  const auto* storage = hal::texture_storage_cast<VulkanTextureStorage>(layer.texture.payload());
  if (storage == nullptr || storage->width == 0 || storage->height == 0) {
    out_err = core::ErrorCode::invalid_argument;
    return false;
  }
  if (storage->plane_count == 0 || storage->planes[0].view == VK_NULL_HANDLE) {
    out_err = core::ErrorCode::unsupported_format;
    return false;
  }
  out_view = storage->planes[0].view;

  std::array<float, 4> crop{};
  const float opacity = std::clamp(layer.opacity, 0.0F, 1.0F);
  const float m00 = layer.transform[0];
  const float m10 = layer.transform[1];
  const float m01 = layer.transform[4];
  const float m11 = layer.transform[5];
  const float det = m00 * m11 - m01 * m10;
  if (opacity <= 0.0F || !common::try_clamp_crop_rect(layer.crop_rect, crop) ||
      std::abs(det) < 1e-8F) {
    return true;
  }

  const float inv_det = 1.0F / det;
  out_inv_mat[0] = m11 * inv_det;
  out_inv_mat[1] = -m01 * inv_det;
  out_inv_mat[2] = -m10 * inv_det;
  out_inv_mat[3] = m00 * inv_det;
  out_crop[0] = crop[0];
  out_crop[1] = crop[1];
  out_crop[2] = crop[2];
  out_crop[3] = crop[3];
  out_translate[0] = layer.transform[12];
  out_translate[1] = layer.transform[13];
  out_size[0] = static_cast<float>(storage->width);
  out_size[1] = static_cast<float>(storage->height);
  out_opacity = opacity;
  out_is_straight = (storage->color.alpha == hal::AlphaMode::straight);
  out_active = true;
  return true;
}

}  // namespace

std::unique_ptr<hal::IMaskRenderer> VulkanRenderer::create_mask_renderer() {
  class VulkanMaskRenderer final : public hal::IMaskRenderer {
   public:
    VulkanMaskRenderer(VulkanGpuContext& ctx, VulkanRenderer::Impl& impl)
        : ctx_(ctx), impl_(impl) {}

    ~VulkanMaskRenderer() override { destroy_all(); }

    bool init() noexcept {
      if (!ctx_.valid() || !impl_.ready || impl_.ctx_impl == nullptr ||
          impl_.ctx_impl->device == VK_NULL_HANDLE) {
        return false;
      }
      VkDevice dev = impl_.ctx_impl->device;

      std::array<VkDescriptorSetLayoutBinding, 2> bindings{};
      bindings[0].binding = 1U;
      bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      bindings[0].descriptorCount = 1U;
      bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
      bindings[1].binding = 2U;
      bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      bindings[1].descriptorCount = 1U;
      bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

      VkDescriptorSetLayoutCreateInfo dsl_info{};
      dsl_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
      dsl_info.bindingCount = static_cast<std::uint32_t>(bindings.size());
      dsl_info.pBindings = bindings.data();
      if (vkCreateDescriptorSetLayout(dev, &dsl_info, nullptr, &set_layout_) != VK_SUCCESS) {
        destroy_all();
        return false;
      }

      VkPushConstantRange pc_range{};
      pc_range.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
      pc_range.offset = 0U;
      pc_range.size = sizeof(MaskApplyPushConstants);

      VkPipelineLayoutCreateInfo pl_info{};
      pl_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
      pl_info.setLayoutCount = 1U;
      pl_info.pSetLayouts = &set_layout_;
      pl_info.pushConstantRangeCount = 1U;
      pl_info.pPushConstantRanges = &pc_range;
      if (vkCreatePipelineLayout(dev, &pl_info, nullptr, &pipe_layout_) != VK_SUCCESS) {
        destroy_all();
        return false;
      }

      VkShaderModule vs = vk_create_shader_module(
          dev, kSpvCustomFullscreenVert, sizeof(kSpvCustomFullscreenVert) / sizeof(std::uint32_t));
      VkShaderModule fs = vk_create_shader_module(
          dev, kSpvMaskApplyFrag, sizeof(kSpvMaskApplyFrag) / sizeof(std::uint32_t));
      bool ok = (vs != VK_NULL_HANDLE && fs != VK_NULL_HANDLE);
      for (std::size_t f = 0; ok && f < kFormatCount; ++f) {
        pso_mask_[f] = create_graphics_pipeline(
            dev, impl_.rp_convert[f], pipe_layout_, vs, fs, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
            false, hal::BlendMode::source_over);
        if (pso_mask_[f] == VK_NULL_HANDLE) {
          ok = false;
        }
      }
      if (vs != VK_NULL_HANDLE) vkDestroyShaderModule(dev, vs, nullptr);
      if (fs != VK_NULL_HANDLE) vkDestroyShaderModule(dev, fs, nullptr);
      if (!ok) {
        destroy_all();
        return false;
      }

      ready_ = true;
      return true;
    }

    core::Task<core::Expected<hal::RenderResult>> render(const hal::MaskApplyRequest& request,
                                                         const core::VideoToken& token) override {
      co_await core::schedule_on(ctx_.executor());

      if (!ready_ || !ctx_.valid() || !impl_.ready || impl_.ctx_impl == nullptr) {
        co_return core::ErrorCode::not_ready;
      }
      if (token.cancelled()) {
        co_return core::ErrorCode::cancelled;
      }

      const hal::TextureDescriptor out_desc = request.output;
      if (out_desc.width == 0 || out_desc.height == 0 || out_desc.width > kMaxTextureSize ||
          out_desc.height > kMaxTextureSize) {
        co_return core::ErrorCode::invalid_argument;
      }
      if (out_desc.format != hal::PixelFormat::bgra8 &&
          out_desc.format != hal::PixelFormat::rgba8 &&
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
      MaskApplyPushConstants pc{};
      pc.dst_size[0] = static_cast<float>(out_desc.width);
      pc.dst_size[1] = static_cast<float>(out_desc.height);
      pc.mode = static_cast<std::uint32_t>(request.mode);

      VkImageView content_view = VK_NULL_HANDLE;
      VkImageView matte_view = VK_NULL_HANDLE;
      bool content_active = false;
      bool content_straight = false;
      bool matte_active = false;
      bool matte_straight = false;
      core::ErrorCode layer_err = core::ErrorCode::none;

      if (!resolve_vulkan_mask_layer(request.content, content_view, pc.content_inv_mat,
                                     pc.content_crop, pc.content_translate, pc.content_size,
                                     pc.content_opacity, content_active, content_straight,
                                     layer_err)) {
        co_return layer_err;
      }
      if (!resolve_vulkan_mask_layer(request.matte, matte_view, pc.matte_inv_mat, pc.matte_crop,
                                     pc.matte_translate, pc.matte_size, pc.matte_opacity,
                                     matte_active, matte_straight, layer_err)) {
        co_return layer_err;
      }

      if (content_active) pc.flags |= 1U;
      if (content_straight) pc.flags |= 2U;
      if (matte_active) pc.flags |= 4U;
      if (matte_straight) pc.flags |= 8U;

      core::BufferHandle out_handle = ctx_.texture_pool(out_desc).acquire();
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
      const bool should_draw =
          content_active && (matte_active || request.mode == hal::MaskMode::inv_alpha ||
                             request.mode == hal::MaskMode::inv_luma);
      VkRenderPass target_rp = should_draw ? impl_.rp_convert[fmt_idx] : impl_.rp_compose[fmt_idx];
      VkFramebuffer fb = ensure_framebuffer(*out_storage, target_rp);
      if (fb == VK_NULL_HANDLE) {
        co_return core::ErrorCode::render_failed;
      }

      CommandSlot* slot = impl_.acquire_slot();
      if (slot == nullptr) {
        co_return core::ErrorCode::render_failed;
      }

      VkDevice dev = impl_.ctx_impl->device;
      vkResetCommandBuffer(slot->cmd, 0);
      vkResetDescriptorPool(dev, slot->desc_pool, 0);

      VkCommandBufferBeginInfo begin_info{};
      begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
      begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
      if (vkBeginCommandBuffer(slot->cmd, &begin_info) != VK_SUCCESS) {
        impl_.release_slot(slot);
        co_return core::ErrorCode::render_failed;
      }

      VkDescriptorSet desc_set = VK_NULL_HANDLE;
      if (should_draw) {
        VkDescriptorSetAllocateInfo ds_alloc{};
        ds_alloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        ds_alloc.descriptorPool = slot->desc_pool;
        ds_alloc.descriptorSetCount = 1U;
        ds_alloc.pSetLayouts = &set_layout_;
        if (vkAllocateDescriptorSets(dev, &ds_alloc, &desc_set) != VK_SUCCESS) {
          impl_.release_slot(slot);
          co_return core::ErrorCode::render_failed;
        }

        VkImageView bound_content = content_view != VK_NULL_HANDLE ? content_view : matte_view;
        VkImageView bound_matte = matte_view != VK_NULL_HANDLE ? matte_view : content_view;
        std::array<VkDescriptorImageInfo, 2> img_infos{};
        img_infos[0].sampler = impl_.linear_sampler;
        img_infos[0].imageView = bound_content;
        img_infos[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        img_infos[1].sampler = impl_.linear_sampler;
        img_infos[1].imageView = bound_matte;
        img_infos[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        std::array<VkWriteDescriptorSet, 2> writes{};
        writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[0].dstSet = desc_set;
        writes[0].dstBinding = 1U;
        writes[0].descriptorCount = 1U;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[0].pImageInfo = &img_infos[0];

        writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[1].dstSet = desc_set;
        writes[1].dstBinding = 2U;
        writes[1].descriptorCount = 1U;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[1].pImageInfo = &img_infos[1];
        vkUpdateDescriptorSets(dev, static_cast<std::uint32_t>(writes.size()), writes.data(), 0U,
                               nullptr);
      }

      VkClearValue clear_val{};
      clear_val.color = VkClearColorValue{{0.0F, 0.0F, 0.0F, 0.0F}};

      VkRenderPassBeginInfo rp_begin{};
      rp_begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
      rp_begin.renderPass = target_rp;
      rp_begin.framebuffer = fb;
      rp_begin.renderArea.offset = {0, 0};
      rp_begin.renderArea.extent = {out_desc.width, out_desc.height};
      if (!should_draw) {
        rp_begin.clearValueCount = 1U;
        rp_begin.pClearValues = &clear_val;
      }
      vkCmdBeginRenderPass(slot->cmd, &rp_begin, VK_SUBPASS_CONTENTS_INLINE);
      cmd_set_mask_viewport_scissor(slot->cmd, out_desc.width, out_desc.height);

      if (should_draw) {
        vkCmdBindPipeline(slot->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pso_mask_[fmt_idx]);
        vkCmdBindDescriptorSets(slot->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout_, 0U, 1U,
                                &desc_set, 0U, nullptr);
        vkCmdPushConstants(slot->cmd, pipe_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0U, sizeof(pc),
                           &pc);
        vkCmdDraw(slot->cmd, 3U, 1U, 0U, 0U);
      }
      vkCmdEndRenderPass(slot->cmd);

      if (out_desc.kind == hal::TextureKind::cpu_buffer) {
        if (out_storage->readback_buffer == VK_NULL_HANDLE ||
            out_storage->readback_mapped == nullptr) {
          impl_.release_slot(slot);
          co_return core::ErrorCode::render_failed;
        }
        vk_cmd_transition_image(
            slot->cmd, out_storage->planes[0].image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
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
        vkCmdCopyImageToBuffer(slot->cmd, out_storage->planes[0].image,
                               VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out_storage->readback_buffer,
                               1U, &region);

        VkMemoryBarrier mem_barrier{};
        mem_barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        mem_barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mem_barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(slot->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             0U, 1U, &mem_barrier, 0U, nullptr, 0U, nullptr);
        out_storage->planes[0].layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
      } else {
        out_storage->planes[0].layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      }

      if (vkEndCommandBuffer(slot->cmd) != VK_SUCCESS) {
        impl_.release_slot(slot);
        co_return core::ErrorCode::render_failed;
      }

      core::FrameRef out_frame(std::move(out_handle));
      auto held_frames = std::make_shared<std::vector<core::FrameRef>>();
      held_frames->reserve(3U);
      if (request.content.texture.valid()) {
        held_frames->push_back(request.content.texture);
      }
      if (request.matte.texture.valid()) {
        held_frames->push_back(request.matte.texture);
      }
      held_frames->push_back(out_frame);

      const bool async =
          impl_.ctx_impl->timeline_available() && out_desc.kind != hal::TextureKind::cpu_buffer;
      std::shared_ptr<core::CallbackAwaiter> done;
      if (!async) {
        done = std::make_shared<core::CallbackAwaiter>(&ctx_.executor());
      }

      std::uint64_t wait_seq = 0;
      if (request.content.texture.valid()) {
        wait_seq = std::max(wait_seq, request.content.texture.sync().seq);
      }
      if (request.matte.texture.valid()) {
        wait_seq = std::max(wait_seq, request.matte.texture.sync().seq);
      }

      std::uint64_t seq = 0;
      {
        std::lock_guard<std::mutex> qlock(impl_.ctx_impl->queue_mutex);
        wait_seq = std::max(wait_seq, impl_.ctx_impl->last_timeline_seq_locked());
        seq = impl_.ctx_impl->next_timeline_seq_locked();
        vkResetFences(dev, 1U, &slot->fence);
        if (!impl_.ctx_impl->submit_locked(slot->cmd, slot->fence, wait_seq, seq)) {
          impl_.release_slot(slot);
          co_return core::ErrorCode::render_failed;
        }
      }

      VulkanRenderer::Impl* renderer_impl = &impl_;
      impl_.ctx_impl->enqueue_fence(
          slot->fence, done, [renderer_impl, slot, held_frames]() mutable {
            held_frames.reset();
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
      impl_.latency_ns.store(elapsed.count(), std::memory_order_relaxed);
      co_return hal::RenderResult{std::move(out_frame), async ? seq : 0U, elapsed};
    }

   private:
    void destroy_all() noexcept {
      try {
        ready_ = false;
        if (impl_.ctx_impl == nullptr || impl_.ctx_impl->device == VK_NULL_HANDLE) {
          return;
        }
        impl_.ctx_impl->drain_fences();
        VkDevice dev = impl_.ctx_impl->device;
        {
          std::lock_guard<std::mutex> qlock(impl_.ctx_impl->queue_mutex);
          vkDeviceWaitIdle(dev);
        }
        for (std::size_t f = 0; f < kFormatCount; ++f) {
          if (pso_mask_[f] != VK_NULL_HANDLE) {
            vkDestroyPipeline(dev, pso_mask_[f], nullptr);
            pso_mask_[f] = VK_NULL_HANDLE;
          }
        }
        if (pipe_layout_ != VK_NULL_HANDLE) {
          vkDestroyPipelineLayout(dev, pipe_layout_, nullptr);
          pipe_layout_ = VK_NULL_HANDLE;
        }
        if (set_layout_ != VK_NULL_HANDLE) {
          vkDestroyDescriptorSetLayout(dev, set_layout_, nullptr);
          set_layout_ = VK_NULL_HANDLE;
        }
      } catch (...) {
        return;
      }
    }

    VulkanGpuContext& ctx_;
    VulkanRenderer::Impl& impl_;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout pipe_layout_ = VK_NULL_HANDLE;
    std::array<VkPipeline, kFormatCount> pso_mask_{VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    bool ready_ = false;
  };

  if (!valid() || impl_ == nullptr) {
    return nullptr;
  }
  auto renderer = std::make_unique<VulkanMaskRenderer>(context_, *impl_);
  if (!renderer->init()) {
    return nullptr;
  }
  return renderer;
}

}  // namespace yacut::platform::vulkan
