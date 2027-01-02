// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 跨平台 Vulkan GPU 渲染器（Windows / Linux / Android / 鸿蒙共用）：
// - 实现 hal::ICompositorRenderer（多轨有序合成：4×4 transform / opacity / source_over / add / multiply）；
// - 实现 hal::IColorConvertRenderer（单轨 Pass：NV12 / YUV420P / BGRA8 / RGBA8，
//   硬件双线性色度上采样 + Range/Matrix + 线性光 Primaries 3×3 + 朝向/SAR 归一化）；
// - 暴露 hal::ICustomShaderRenderer（.yafx 自定义片段着色器全屏绘制与只读静态纹理上传）；
// - 同时支持 native_texture（预览零回读上屏）与 cpu_buffer（导出/抓帧/单测回读）输出；
// - 零 OS SDK 头文件、零 <vulkan/vulkan.h>。

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string_view>

#include "yacut/hal/renderer.hpp"
#include "yacut/platform/vulkan/vulkan_gpu_context.hpp"

namespace yacut::platform::vulkan {

inline constexpr std::string_view kVulkanRendererName = "vulkan";

// GPU 命令批处理统计（用于确定性单测与性能观测）。
struct VulkanBatchStats {
  std::uint64_t submit_count = 0;
  std::uint64_t batched_ops_count = 0;
  std::uint64_t idle_flush_count = 0;
  std::uint64_t forced_flush_count = 0;
};

class VulkanRenderer final : public hal::IRenderer,
                             public hal::ICompositorRenderer,
                             public hal::IColorConvertRenderer,
                             public hal::IColorGradeRenderer,
                             public hal::IClaheRenderer {
 public:
  explicit VulkanRenderer(VulkanContextOptions options = {});
  ~VulkanRenderer() override;

  VulkanRenderer(const VulkanRenderer&) = delete;
  VulkanRenderer& operator=(const VulkanRenderer&) = delete;

  bool valid() const noexcept;

  // ---- hal::ICompositorRenderer ----------------------------------------
  hal::RendererCapabilities query_capabilities() const noexcept override;
  core::Task<core::Expected<hal::RenderResult>> render(const hal::RenderRequest& request,
                                                       const core::VideoToken& token) override;
  std::chrono::nanoseconds latency() const noexcept override;

  // ---- hal::IRenderer --------------------------------------------------
  hal::IGpuContext& context() noexcept override;
  hal::ICompositorRenderer* compositor_renderer() noexcept override { return this; }
  hal::IColorConvertRenderer* color_convert_renderer() noexcept override { return this; }
  hal::IColorGradeRenderer* color_grade_renderer() noexcept override { return this; }
  hal::IClaheRenderer* clahe_renderer() noexcept override;
  hal::ICustomShaderRenderer* custom_shader_renderer() noexcept override;

  // ---- hal::IColorConvertRenderer --------------------------------------
  bool supports_input(hal::PixelFormat format) const noexcept override;
  core::Task<core::Expected<hal::RenderResult>> render(const hal::ColorConvertRequest& request,
                                                       const core::VideoToken& token) override;

  // ---- hal::IColorGradeRenderer ----------------------------------------
  core::Task<core::Expected<hal::RenderResult>> render(const hal::ColorGradeRequest& request,
                                                       const core::VideoToken& token) override;

  // ---- hal::IClaheRenderer ---------------------------------------------
  core::Task<core::Expected<hal::RenderResult>> render(const hal::ClaheRequest& request,
                                                       const core::VideoToken& token) override;

  // 停播排空后调用，等待 GPU 空闲并释放 Vulkan 纹理池与上游引用。
  void reset_pools() noexcept override;

  // 轻量内存裁剪：安全释放空闲纹理池与空闲 staging 缓冲（不破坏在途帧引用与已加载管线）。
  void trim_caches() noexcept override;

  VulkanGpuContext& vulkan_context() noexcept { return context_; }
  hal::IVectorRenderer* vector_renderer() noexcept override;

  hal::IMaskRenderer* mask_renderer() noexcept override;

  // 批处理统计读取与清零（线程安全）。
  VulkanBatchStats batch_stats() const noexcept;
  void reset_batch_stats() noexcept;

 private:
  struct Impl;
  VulkanGpuContext context_;
  std::unique_ptr<Impl> impl_;
  std::unique_ptr<hal::IMaskRenderer> create_mask_renderer();
  std::once_flag mask_once_;
  std::unique_ptr<hal::IMaskRenderer> mask_;
  std::unique_ptr<hal::IVectorRenderer> vector_renderer_;
};

}  // namespace yacut::platform::vulkan
