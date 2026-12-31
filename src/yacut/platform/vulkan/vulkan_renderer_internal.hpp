// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// VulkanRenderer 内部拆分头，不属于公开 API，仅供本目录 *.cpp 包含。
//
// 同一个渲染器实现按职责拆成四个翻译单元：
//   vulkan_renderer.cpp               —— 公共入口 / 管线与 RenderPass 工厂 / 命令槽池
//   vulkan_color_convert_renderer.cpp —— 单轨色彩归一化（supports_input + convert）
//   vulkan_compositor_renderer.cpp    —— 多轨图层合成（render）
//   vulkan_custom_shader_renderer.cpp —— 自定义片段着色器管线与全屏绘制（ICustomShaderRenderer）
//
// 三者必须共享同一份 Impl：device、提交队列、timeline 序号、命令槽池与纹理池都只有
// 一份，因此对外仍然是单个 VulkanRenderer 实例（同时实现 hal::IRenderer 与
// hal::IColorConvertRenderer），不存在两个可独立构造的 renderer。
//
// 未来加入 Effect 等跨节点融合时，命令缓冲的归属需要上移到节点，故 acquire_slot /
// release_slot 仍留在 Impl 上，而不是下放到各实现单元内部。

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "yacut/core/platform_profile.hpp"
#include "yacut/platform/vulkan/vulkan_internal.hpp"
#include "yacut/platform/vulkan/vulkan_renderer.hpp"

namespace yacut::platform::vulkan {

inline constexpr std::array<hal::PixelFormat, 3> kOutputFormats{
    hal::PixelFormat::bgra8, hal::PixelFormat::rgba8, hal::PixelFormat::rgba16f};
inline constexpr std::array<hal::TransferFunction, 3> kTransferFunctions{
    hal::TransferFunction::sdr, hal::TransferFunction::srgb, hal::TransferFunction::linear};
inline constexpr std::uint32_t kMaxTextureSize = 8192;
inline constexpr std::uint32_t kMaxLayerCount =
    core::memory_profile() == core::MemoryProfile::desktop ? 1024U : 64U;

inline constexpr std::size_t kFormatCount = 3;

inline constexpr std::size_t format_index(hal::PixelFormat fmt) noexcept {
  if (fmt == hal::PixelFormat::rgba8) return 1U;
  if (fmt == hal::PixelFormat::rgba16f) return 2U;
  return 0U;
}

// convert 片元的 push constant，须与 shaders/color_convert*.frag 的 layout 逐字节一致。
struct ColorConvertPushConstants {
  float y_offset = 16.0F / 255.0F;
  float y_scale = 255.0F / 219.0F;
  float r_v = 1.5748F;
  float g_u = -0.187324F;
  float g_v = -0.468124F;
  float b_u = 1.8556F;
  float chroma_scale = 255.0F / 224.0F;
  std::uint32_t flags = 0;
  float gamut_row0[4] = {1.0F, 0.0F, 0.0F, 0.0F};
  float gamut_row1[4] = {0.0F, 1.0F, 0.0F, 0.0F};
  float gamut_row2[4] = {0.0F, 0.0F, 1.0F, 0.0F};
  float sample_scale = 1.0F;
  float chroma_zero = 128.0F / 255.0F;
  float hdr_peak_nits = 1000.0F;
  float lut_size = 0.0F;
};
static_assert(sizeof(ColorConvertPushConstants) == 96);

// compose 片元的 push constant，须与 shaders/compose.* 的 layout 逐字节一致。
struct ComposePushConstants {
  float col0[4];
  float col1[4];
  float col2[4];
  float col3[4];
  float src_size[2];
  float dst_size[2];
  float opacity;
  std::uint32_t multiply_mode;
  std::uint32_t src_is_straight;
  std::uint32_t pad1;
  float crop_rect[4];
};
static_assert(sizeof(ComposePushConstants) == 112);

// 可编程 ping-pong 混合片元（overlay / soft_light）的 push constant，须与 compose_blend.frag 逐字节一致。
struct ComposeBlendPushConstants {
  float inv_mat[4];
  float translate[2];
  float src_size[2];
  float dst_size[2];
  float opacity;
  std::uint32_t blend_mode;
  std::uint32_t src_is_straight;
  std::uint32_t is_linear;
  float pad0[2];
  float crop_rect[4];
};
static_assert(sizeof(ComposeBlendPushConstants) == 80);

// color_grade 片元的 push constant，须与 shaders/color_grade.frag 的 layout 逐字节一致。
struct ColorGradePushConstants {
  float wb_gain[4] = {1.0F, 1.0F, 1.0F, 0.0F};
  float domain_min[4] = {0.0F, 0.0F, 0.0F, 0.0F};
  float domain_max[4] = {1.0F, 1.0F, 1.0F, 0.0F};
  float in_black = 0.0F;
  float in_white = 1.0F;
  float gamma = 1.0F;
  float out_black = 0.0F;
  float out_white = 1.0F;
  float lut_intensity = 1.0F;
  float intensity = 1.0F;
  float lut_size = 0.0F;
  std::uint32_t flags = 0;
  std::uint32_t lut_space = 0;
  std::uint32_t src_transfer = 0;
  std::uint32_t dst_transfer = 0;
};
static_assert(sizeof(ColorGradePushConstants) == 96);

// clahe 计算与片元的 push constant，须与 shaders/clahe_*.{comp,frag} 的 layout 逐字节一致。
struct ClahePushConstants {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint32_t tiles_x = 8;
  std::uint32_t tiles_y = 8;
  float clip_limit = 2.0F;
  float strength = 0.5F;
  float global_blend = 0.25F;
  std::uint32_t src_transfer = 0;
  std::uint32_t dst_transfer = 0;
  std::uint32_t pad0 = 0;
  std::uint32_t pad1 = 0;
  std::uint32_t pad2 = 0;
};
static_assert(sizeof(ClahePushConstants) == 48);

// 一次提交所需的 Vulkan 对象组；由 Impl 池化复用，GPU 完成后才归还空闲表。
struct CommandSlot {
  VkDevice device = VK_NULL_HANDLE;
  VkCommandPool cmd_pool = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkDescriptorPool desc_pool = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;

  // 自定义着色器按需懒创建的持久映射 UBO 缓冲（HOST_VISIBLE | HOST_COHERENT）。
  VkBuffer ubo_buffer = VK_NULL_HANDLE;
  VkDeviceMemory ubo_memory = VK_NULL_HANDLE;
  void* ubo_mapped = nullptr;
  VkDeviceSize ubo_capacity = 0;

  // CLAHE 按需懒创建的设备侧直方图 SSBO（256*128*4 字节）与 128x256 R32F CDF 纹理。
  VkBuffer clahe_hist_buffer = VK_NULL_HANDLE;
  VkDeviceMemory clahe_hist_memory = VK_NULL_HANDLE;
  VulkanPlane clahe_cdf_plane{};

  ~CommandSlot();
};

// 输出纹理单平面 framebuffer：首次使用时按 RenderPass 创建并缓存。
VkFramebuffer ensure_framebuffer(VulkanTextureStorage& storage, VkRenderPass rp) noexcept;

// 通用无顶点缓冲全屏/图元图形管线工厂（color_convert / compositor / custom_shader 共用）。
VkPipeline create_graphics_pipeline(VkDevice device, VkRenderPass render_pass,
                                    VkPipelineLayout layout, VkShaderModule vs, VkShaderModule fs,
                                    VkPrimitiveTopology topology, bool enable_blend,
                                    hal::BlendMode blend_mode) noexcept;

using Lut3DEntry = VulkanLut3DEntry;

struct VulkanRenderer::Impl {
  explicit Impl(VulkanGpuContext& ctx);
  ~Impl();

  // 空闲表为空时新建一个槽位（不阻塞等待 GPU，异步路径需要无限槽位）。
  CommandSlot* acquire_slot();
  void release_slot(CommandSlot* slot) noexcept;
  // 按 hash 获取或上传 3D LUT 纹理视图；入参为空或非法时返回 1×1×1 dummy_lut 视图。
  VkImageView ensure_color_lut_view(const core::BakedColorLut3D* lut) noexcept;

  VulkanGpuContext::Impl* ctx_impl = nullptr;
  bool ready = false;
  std::atomic<std::int64_t> latency_ns{0};

  VkSampler linear_sampler = VK_NULL_HANDLE;
  VkDescriptorSetLayout set_layout_1 = VK_NULL_HANDLE;
  VkDescriptorSetLayout set_layout_2 = VK_NULL_HANDLE;
  VkDescriptorSetLayout set_layout_cc_1 = VK_NULL_HANDLE;
  VkDescriptorSetLayout set_layout_cc_2 = VK_NULL_HANDLE;
  VkDescriptorSetLayout set_layout_cc_3 = VK_NULL_HANDLE;
  VkDescriptorSetLayout set_layout_cc_4 = VK_NULL_HANDLE;
  VkDescriptorSetLayout set_layout_clahe_hist = VK_NULL_HANDLE;
  VkDescriptorSetLayout set_layout_clahe_cdf = VK_NULL_HANDLE;

  VkPipelineLayout layout_nv12 = VK_NULL_HANDLE;
  VkPipelineLayout layout_yuv420p = VK_NULL_HANDLE;
  VkPipelineLayout layout_yuva = VK_NULL_HANDLE;
  VkPipelineLayout layout_rgb = VK_NULL_HANDLE;
  VkPipelineLayout layout_compose = VK_NULL_HANDLE;
  VkPipelineLayout layout_compose_blend = VK_NULL_HANDLE;
  VkPipelineLayout layout_color_grade = VK_NULL_HANDLE;
  VkPipelineLayout layout_clahe_hist = VK_NULL_HANDLE;
  VkPipelineLayout layout_clahe_cdf = VK_NULL_HANDLE;
  VkPipelineLayout layout_clahe_apply = VK_NULL_HANDLE;

  std::array<VkRenderPass, kFormatCount> rp_convert{VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
  std::array<VkRenderPass, kFormatCount> rp_compose{VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
  std::array<VkRenderPass, kFormatCount> rp_compose_load{VK_NULL_HANDLE, VK_NULL_HANDLE,
                                                         VK_NULL_HANDLE};

  std::array<VkPipeline, kFormatCount> pso_nv12{VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
  std::array<VkPipeline, kFormatCount> pso_yuv420p{VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
  std::array<VkPipeline, kFormatCount> pso_yuva{VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
  std::array<VkPipeline, kFormatCount> pso_rgb{VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
  std::array<std::array<VkPipeline, 4>, kFormatCount> pso_compose{};
  std::array<VkPipeline, kFormatCount> pso_compose_blend{VK_NULL_HANDLE, VK_NULL_HANDLE,
                                                         VK_NULL_HANDLE};
  std::array<VkPipeline, kFormatCount> pso_color_grade{VK_NULL_HANDLE, VK_NULL_HANDLE,
                                                       VK_NULL_HANDLE};
  VkPipeline cps_clahe_hist = VK_NULL_HANDLE;
  VkPipeline cps_clahe_cdf = VK_NULL_HANDLE;
  std::array<VkPipeline, kFormatCount> pso_clahe_apply{VK_NULL_HANDLE, VK_NULL_HANDLE,
                                                       VK_NULL_HANDLE};
  bool clahe_ready = false;

  std::mutex lut_mutex;
  Lut3DEntry dummy_lut{};
  std::vector<Lut3DEntry> lut3d_cache;

  std::mutex slot_mutex;
  std::vector<std::unique_ptr<CommandSlot>> all_slots;
  std::vector<CommandSlot*> free_slots;

  // .yafx 自定义片段着色器子渲染器；早于 rp_convert 与 VkDevice 析构。
  class CustomShaderRenderer;
  static std::unique_ptr<hal::ICustomShaderRenderer> create_custom_shader_renderer(
      VulkanGpuContext& ctx, Impl& impl);

  std::unique_ptr<hal::ICustomShaderRenderer> custom_shader;

  // 单输入离屏 Pass 公共准备与提交（color_grade / clahe 共用）。
  struct PreparedOffscreen {
    const VulkanTextureStorage* in_storage = nullptr;
    core::BufferHandle out_handle;
    VulkanTextureStorage* out_storage = nullptr;
    std::size_t fmt_idx = 0;
    VkFramebuffer fb = VK_NULL_HANDLE;
    CommandSlot* slot = nullptr;
  };

  core::ErrorCode prepare_offscreen(VulkanGpuContext& context, const core::FrameRef& input,
                                    const hal::TextureDescriptor& out_desc,
                                    const hal::ColorInfo& output_color,
                                    const core::VideoToken& token, PreparedOffscreen& out);

  bool submit_offscreen(VulkanGpuContext& context, CommandSlot* slot, const core::FrameRef& input,
                        core::FrameRef& out_frame, VulkanTextureStorage& out_storage,
                        const hal::TextureDescriptor& out_desc, bool& out_async,
                        std::uint64_t& out_seq,
                        std::shared_ptr<core::CallbackAwaiter>& out_done);
};

inline core::ErrorCode VulkanRenderer::Impl::prepare_offscreen(
    VulkanGpuContext& context, const core::FrameRef& input, const hal::TextureDescriptor& out_desc,
    const hal::ColorInfo& output_color, const core::VideoToken& token, PreparedOffscreen& out) {
  if (token.cancelled()) {
    return core::ErrorCode::cancelled;
  }
  if (!input.valid() || out_desc.width == 0 || out_desc.height == 0 ||
      out_desc.width > kMaxTextureSize || out_desc.height > kMaxTextureSize) {
    return core::ErrorCode::invalid_argument;
  }
  if (out_desc.format != hal::PixelFormat::bgra8 &&
      out_desc.format != hal::PixelFormat::rgba8 &&
      out_desc.format != hal::PixelFormat::rgba16f) {
    return core::ErrorCode::unsupported_format;
  }

  out.in_storage = hal::texture_storage_cast<VulkanTextureStorage>(input.payload());
  if (out.in_storage == nullptr || out.in_storage->plane_count < 1U ||
      out.in_storage->planes[0].view == VK_NULL_HANDLE) {
    return core::ErrorCode::invalid_argument;
  }

  out.out_handle = context.texture_pool(out_desc).acquire();
  if (!out.out_handle.valid()) {
    return core::ErrorCode::render_failed;
  }
  out.out_storage = hal::texture_storage_cast<VulkanTextureStorage>(out.out_handle.data());
  if (out.out_storage == nullptr) {
    return core::ErrorCode::render_failed;
  }
  out.out_storage->color = output_color;
  if (out_desc.format == hal::PixelFormat::rgba16f) {
    out.out_storage->color.bit_depth = hal::BitDepth::float16;
    if (out.out_storage->color.transfer == hal::TransferFunction::unspecified) {
      out.out_storage->color.transfer = hal::TransferFunction::linear;
    }
  }
  out.out_storage->completion_fence = 0;

  out.fmt_idx = format_index(out_desc.format);
  out.fb = ensure_framebuffer(*out.out_storage, rp_convert[out.fmt_idx]);
  if (out.fb == VK_NULL_HANDLE) {
    return core::ErrorCode::render_failed;
  }

  out.slot = acquire_slot();
  if (out.slot == nullptr) {
    return core::ErrorCode::render_failed;
  }

  VkDevice dev = ctx_impl->device;
  vkResetCommandBuffer(out.slot->cmd, 0);
  vkResetDescriptorPool(dev, out.slot->desc_pool, 0);
  return core::ErrorCode::none;
}

inline bool VulkanRenderer::Impl::submit_offscreen(
    VulkanGpuContext& context, CommandSlot* slot, const core::FrameRef& input,
    core::FrameRef& out_frame, VulkanTextureStorage& out_storage,
    const hal::TextureDescriptor& out_desc, bool& out_async, std::uint64_t& out_seq,
    std::shared_ptr<core::CallbackAwaiter>& out_done) {
  out_storage.planes[0].layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  if (vkEndCommandBuffer(slot->cmd) != VK_SUCCESS) {
    release_slot(slot);
    return false;
  }

  out_async = (out_desc.kind == hal::TextureKind::native_texture) && ctx_impl->timeline_available();
  if (!out_async) {
    out_done = std::make_shared<core::CallbackAwaiter>(&context.executor());
  }
  out_seq = 0;
  {
    std::lock_guard<std::mutex> qlock(ctx_impl->queue_mutex);
    const std::uint64_t wait_seq =
        std::max(input.sync().seq, ctx_impl->last_timeline_seq_locked());
    out_seq = ctx_impl->next_timeline_seq_locked();
    vkResetFences(ctx_impl->device, 1, &slot->fence);
    if (!ctx_impl->submit_locked(slot->cmd, slot->fence, wait_seq, out_seq)) {
      release_slot(slot);
      return false;
    }
  }

  auto keep_alive =
      std::make_shared<std::pair<core::FrameRef, core::FrameRef>>(input, out_frame);
  Impl* renderer_impl = this;
  ctx_impl->enqueue_fence(slot->fence, out_done,
                          [renderer_impl, slot, keep_alive]() mutable {
                            keep_alive.reset();
                            renderer_impl->release_slot(slot);
                          });
  if (out_async) {
    out_frame.set_sync(core::FrameSync{out_seq});
    out_storage.completion_fence = out_seq;
  }
  return true;
}

}  // namespace yacut::platform::vulkan
