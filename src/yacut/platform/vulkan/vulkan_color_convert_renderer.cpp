// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// Color Convert Renderer：单轨色彩归一化 Pass。
//
// 输入 NV12 / YUV420P / BGRA8 / RGBA8，在片元着色器内一次性完成
//   Range(limited/full) + YUV→RGB Matrix + 线性光 Primaries 3×3 + 朝向/SAR 归一化，
// 输出 BGRA8 / RGBA8 native_texture 或 cpu_buffer。
// 这里的管线、命令槽与提交都来自 vulkan_renderer.cpp 建立的同一份 Impl。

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

#include "yacut/core/color_math.hpp"
#include "yacut/core/coroutine/callback_awaiter.hpp"
#include "yacut/core/executor/executor.hpp"

namespace yacut::platform::vulkan {
namespace {

bool is_10bit_input(hal::PixelFormat fmt) noexcept {
  return fmt == hal::PixelFormat::p010 || fmt == hal::PixelFormat::yuv420p10le ||
         fmt == hal::PixelFormat::yuv422p10le || fmt == hal::PixelFormat::yuv444p10le ||
         fmt == hal::PixelFormat::yuva420p10le || fmt == hal::PixelFormat::yuva422p10le ||
         fmt == hal::PixelFormat::yuva444p10le;
}

ColorConvertPushConstants make_color_push_constants(
    const hal::ColorInfo& src, const hal::ColorInfo& dst, hal::PixelFormat input_format,
    const std::optional<hal::HdrStaticMetadata>& hdr_metadata, int rotation_cw,
    bool flip_horizontal, bool dst_is_linear, bool preserve_hdr_linear,
    const core::BakedColorLut3D* color_lut) noexcept {
  ColorConvertPushConstants pc{};
  const bool is_10bit = is_10bit_input(input_format);
  const bool is_msb = (input_format == hal::PixelFormat::p010);
  const core::color_math::YuvToRgbCoeffs yuv =
      core::color_math::yuv_to_rgb_coeffs(src.matrix, src.range, is_10bit, is_msb);
  pc.y_offset = yuv.y_offset;
  pc.y_scale = yuv.y_scale;
  pc.r_v = yuv.r_v;
  pc.g_u = yuv.g_u;
  pc.g_v = yuv.g_v;
  pc.b_u = yuv.b_u;
  pc.chroma_scale = yuv.chroma_scale;
  pc.sample_scale = yuv.sample_scale;
  pc.chroma_zero = yuv.chroma_zero;
  pc.hdr_peak_nits = core::color_math::effective_hdr_peak_nits(src.transfer, hdr_metadata);

  const int norm_rot = ((rotation_cw % 360) + 360) % 360;
  std::uint32_t rot_bits = 0;
  if (norm_rot == 90) {
    rot_bits = 1U;
  } else if (norm_rot == 180) {
    rot_bits = 2U;
  } else if (norm_rot == 270) {
    rot_bits = 3U;
  }
  const std::uint32_t src_tf = core::color_math::transfer_code(src.transfer);
  const std::uint32_t dst_tf = dst_is_linear ? core::color_math::kTransferLinear
                                             : core::color_math::transfer_code(dst.transfer);
  pc.flags = rot_bits | (flip_horizontal ? 4U : 0U) | ((src_tf & 7U) << 4U) |
             ((dst_tf & 7U) << 7U) |
             ((src.alpha == hal::AlphaMode::premultiplied) ? 1024U : 0U) |
             ((dst.alpha == hal::AlphaMode::premultiplied) ? 2048U : 0U) |
             ((dst_is_linear && preserve_hdr_linear) ? 4096U : 0U);

  const hal::ColorPrimaries sp = core::color_math::effective_primaries(src.primaries);
  const hal::ColorPrimaries dp = core::color_math::effective_primaries(dst.primaries);
  if (sp != dp) {
    const core::color_math::Mat3 m = core::color_math::gamut_matrix(sp, dp);
    pc.flags |= 8U;
    for (int j = 0; j < 3; ++j) {
      pc.gamut_row0[j] = m.m[0][j];
      pc.gamut_row1[j] = m.m[1][j];
      pc.gamut_row2[j] = m.m[2][j];
    }
  }
  if (color_lut != nullptr && color_lut->valid()) {
    pc.flags |= 8192U;
    if (color_lut->shaper == core::ColorShaperMode::acescct) {
      pc.flags |= 16384U;
    }
    pc.lut_size = static_cast<float>(color_lut->edge_size);
  }
  return pc;
}

}  // namespace

bool VulkanRenderer::supports_input(hal::PixelFormat format) const noexcept {
  if (!valid()) {
    return false;
  }
  return format == hal::PixelFormat::nv12 || format == hal::PixelFormat::yuv420p ||
         format == hal::PixelFormat::yuv422p || format == hal::PixelFormat::yuv444p ||
         format == hal::PixelFormat::yuva420p || format == hal::PixelFormat::yuva422p ||
         format == hal::PixelFormat::yuva444p || format == hal::PixelFormat::p010 ||
         format == hal::PixelFormat::yuv420p10le || format == hal::PixelFormat::yuv422p10le ||
         format == hal::PixelFormat::yuv444p10le || format == hal::PixelFormat::yuva420p10le ||
         format == hal::PixelFormat::yuva422p10le || format == hal::PixelFormat::yuva444p10le ||
         format == hal::PixelFormat::bgra8 || format == hal::PixelFormat::rgba8;
}

core::Task<core::Expected<hal::RenderResult>> VulkanRenderer::render(
    const hal::ColorConvertRequest& request, const core::VideoToken& token) {
  co_await core::schedule_on(context_.executor());

  if (!valid()) {
    co_return core::ErrorCode::not_ready;
  }
  if (token.cancelled()) {
    co_return core::ErrorCode::cancelled;
  }
  if (!request.input.valid() || request.output_width == 0 || request.output_height == 0 ||
      request.output_width > kMaxTextureSize || request.output_height > kMaxTextureSize) {
    co_return core::ErrorCode::invalid_argument;
  }
  if (request.output_format != hal::PixelFormat::bgra8 &&
      request.output_format != hal::PixelFormat::rgba8 &&
      request.output_format != hal::PixelFormat::rgba16f) {
    co_return core::ErrorCode::unsupported_format;
  }

  const auto* in_storage = hal::texture_storage_cast<VulkanTextureStorage>(request.input.payload());
  if (in_storage == nullptr || !supports_input(in_storage->format)) {
    co_return core::ErrorCode::unsupported_format;
  }
  // 允许 HDR（PQ / HLG）输入经 BT.2390 色调映射至 SDR / 线性 BT.709 工作空间；
  // HDR 直通输出当前阶段仍显式拒绝。
  if (request.output_color.hdr()) {
    co_return core::ErrorCode::unsupported_format;
  }

  const auto started = std::chrono::steady_clock::now();
  const hal::TextureDescriptor out_desc{hal::TextureKind::native_texture, request.output_format,
                                        request.output_width, request.output_height};
  core::BufferHandle out_handle = context_.texture_pool(out_desc).acquire();
  if (!out_handle.valid()) {
    co_return core::ErrorCode::render_failed;
  }
  auto* out_storage = hal::texture_storage_cast<VulkanTextureStorage>(out_handle.data());
  out_storage->color = request.output_color;
  if (request.output_format == hal::PixelFormat::rgba16f) {
    out_storage->color.bit_depth = hal::BitDepth::float16;
    if (out_storage->color.transfer == hal::TransferFunction::unspecified) {
      out_storage->color.transfer = hal::TransferFunction::linear;
    }
  }
  out_storage->completion_fence = 0;

  const std::size_t fmt_idx = format_index(request.output_format);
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

  VkDescriptorSetLayout set_layout = impl_->set_layout_cc_1;
  VkPipelineLayout pipe_layout = impl_->layout_rgb;
  VkPipeline pipeline = impl_->pso_rgb[fmt_idx];
  std::size_t expected_planes = 1;
  if (in_storage->format == hal::PixelFormat::nv12 ||
      in_storage->format == hal::PixelFormat::p010) {
    set_layout = impl_->set_layout_cc_2;
    pipe_layout = impl_->layout_nv12;
    pipeline = impl_->pso_nv12[fmt_idx];
    expected_planes = 2;
  } else if (in_storage->format == hal::PixelFormat::yuv420p ||
             in_storage->format == hal::PixelFormat::yuv422p ||
             in_storage->format == hal::PixelFormat::yuv444p ||
             in_storage->format == hal::PixelFormat::yuv420p10le ||
             in_storage->format == hal::PixelFormat::yuv422p10le ||
             in_storage->format == hal::PixelFormat::yuv444p10le) {
    set_layout = impl_->set_layout_cc_3;
    pipe_layout = impl_->layout_yuv420p;
    pipeline = impl_->pso_yuv420p[fmt_idx];
    expected_planes = 3;
  } else if (in_storage->format == hal::PixelFormat::yuva420p ||
             in_storage->format == hal::PixelFormat::yuva422p ||
             in_storage->format == hal::PixelFormat::yuva444p ||
             in_storage->format == hal::PixelFormat::yuva420p10le ||
             in_storage->format == hal::PixelFormat::yuva422p10le ||
             in_storage->format == hal::PixelFormat::yuva444p10le) {
    set_layout = impl_->set_layout_cc_4;
    pipe_layout = impl_->layout_yuva;
    pipeline = impl_->pso_yuva[fmt_idx];
    expected_planes = 4;
  }

  if (in_storage->plane_count < expected_planes) {
    impl_->release_slot(slot);
    co_return core::ErrorCode::render_failed;
  }

  VkDescriptorSetAllocateInfo ds_alloc{};
  ds_alloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  ds_alloc.descriptorPool = slot->desc_pool;
  ds_alloc.descriptorSetCount = 1;
  ds_alloc.pSetLayouts = &set_layout;
  VkDescriptorSet desc_set = VK_NULL_HANDLE;
  if (vkAllocateDescriptorSets(dev, &ds_alloc, &desc_set) != VK_SUCCESS) {
    impl_->release_slot(slot);
    co_return core::ErrorCode::render_failed;
  }

  const core::BakedColorLut3D* active_lut =
      (request.color_lut != nullptr && request.color_lut->valid()) ? request.color_lut.get()
                                                                   : nullptr;
  VkImageView lut_view = impl_->ensure_color_lut_view(active_lut);
  const bool lut_bound = (active_lut != nullptr && lut_view != impl_->dummy_lut.view);

  std::array<VkDescriptorImageInfo, 5> img_infos{};
  std::array<VkWriteDescriptorSet, 5> writes{};
  for (std::size_t i = 0; i < expected_planes; ++i) {
    img_infos[i].sampler = impl_->linear_sampler;
    img_infos[i].imageView = in_storage->planes[i].view;
    img_infos[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[i].dstSet = desc_set;
    writes[i].dstBinding = static_cast<std::uint32_t>(i);
    writes[i].descriptorCount = 1;
    writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[i].pImageInfo = &img_infos[i];
  }
  img_infos[expected_planes].sampler = impl_->linear_sampler;
  img_infos[expected_planes].imageView = lut_view;
  img_infos[expected_planes].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  writes[expected_planes].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  writes[expected_planes].dstSet = desc_set;
  writes[expected_planes].dstBinding = 4U;
  writes[expected_planes].descriptorCount = 1;
  writes[expected_planes].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  writes[expected_planes].pImageInfo = &img_infos[expected_planes];
  vkUpdateDescriptorSets(dev, static_cast<std::uint32_t>(expected_planes + 1U), writes.data(), 0,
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
  rp_begin.renderArea.extent = {request.output_width, request.output_height};

  vkCmdBeginRenderPass(slot->cmd, &rp_begin, VK_SUBPASS_CONTENTS_INLINE);

  VkViewport vp{};
  vp.x = 0.0F;
  vp.y = 0.0F;
  vp.width = static_cast<float>(request.output_width);
  vp.height = static_cast<float>(request.output_height);
  vp.minDepth = 0.0F;
  vp.maxDepth = 1.0F;
  vkCmdSetViewport(slot->cmd, 0, 1, &vp);

  VkRect2D scissor{};
  scissor.offset = {0, 0};
  scissor.extent = {request.output_width, request.output_height};
  vkCmdSetScissor(slot->cmd, 0, 1, &scissor);

  vkCmdBindPipeline(slot->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
  vkCmdBindDescriptorSets(slot->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout, 0, 1, &desc_set,
                          0, nullptr);

  const bool dst_is_linear = (request.output_format == hal::PixelFormat::rgba16f &&
                              out_storage->color.transfer == hal::TransferFunction::linear);
  const ColorConvertPushConstants pc = make_color_push_constants(
      in_storage->color, out_storage->color, in_storage->format, request.hdr_metadata,
      request.rotation_cw, request.flip_horizontal, dst_is_linear, request.preserve_hdr_linear,
      lut_bound ? active_lut : nullptr);
  vkCmdPushConstants(slot->cmd, pipe_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
  vkCmdDraw(slot->cmd, 3, 1, 0, 0);
  vkCmdEndRenderPass(slot->cmd);

  out_storage->planes[0].layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

  if (vkEndCommandBuffer(slot->cmd) != VK_SUCCESS) {
    impl_->release_slot(slot);
    co_return core::ErrorCode::render_failed;
  }

  core::FrameRef out_frame(std::move(out_handle));

  const bool async = impl_->ctx_impl->timeline_available();
  std::shared_ptr<core::CallbackAwaiter> done;
  if (!async) {
    done = std::make_shared<core::CallbackAwaiter>(&context_.executor());
  }
  std::uint64_t seq = 0;
  {
    std::lock_guard<std::mutex> qlock(impl_->ctx_impl->queue_mutex);
    // 同队列提交只保证执行顺序，不保证内存可见性；等"上一次分配的序号"即把此前所有
    // 提交串成一条显式依赖链（单队列下不额外序列化，已达标的值驱动直接略过）。
    const std::uint64_t wait_seq =
        std::max(request.input.sync().seq, impl_->ctx_impl->last_timeline_seq_locked());
    seq = impl_->ctx_impl->next_timeline_seq_locked();
    vkResetFences(dev, 1, &slot->fence);
    if (!impl_->ctx_impl->submit_locked(slot->cmd, slot->fence, wait_seq, seq)) {
      impl_->release_slot(slot);
      co_return core::ErrorCode::render_failed;
    }
  }

  // 输入帧与输出帧都由本次提交持有到 GPU 完成：输出缓冲在 fence 前不会被池复用。
  auto keep_alive = std::make_shared<std::pair<core::FrameRef, core::FrameRef>>(request.input,
                                                                                 out_frame);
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
    // 无 timeline 能力的驱动退回同步语义，保持行为与引入异步前一致。
    co_await *done;
  }

  if (token.cancelled()) {
    co_return core::ErrorCode::cancelled;
  }
  const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - started);
  co_return hal::RenderResult{std::move(out_frame), async ? seq : 0, elapsed};
}

}  // namespace yacut::platform::vulkan
