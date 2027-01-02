// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Apple Metal GPU 渲染器（macOS / iOS 共享）：
// - 实现 hal::ICompositorRenderer（多轨有序合成：4×4 transform / opacity / source_over / add / multiply）
// - 实现 hal::IColorConvertRenderer（单轨 Pass：NV12 / YUV420P / BGRA8 / RGBA8，
//   硬件双线性色度采样 + Range/Matrix + 线性光 Primaries 3×3 + 朝向/SAR 归一化）
// - 同时支持 native_texture（预览零回读上屏）与 cpu_buffer（导出/抓帧/单测回读）输出。
//
// 本头文件不含任何 Objective-C / Metal SDK 头文件。

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string_view>

#include "yacut/hal/renderer.hpp"
#include "yacut/platform/apple/metal_gpu_context.hpp"

namespace yacut::platform::apple {

inline constexpr std::string_view kAppleMetalRendererName = "apple_metal";

struct MetalBatchStats {
  std::uint64_t submit_count = 0;
  std::uint64_t batched_ops_count = 0;
  std::uint64_t idle_flush_count = 0;
  std::uint64_t forced_flush_count = 0;
};

class MetalRenderer final : public hal::IRenderer,
                            public hal::ICompositorRenderer,
                            public hal::IColorConvertRenderer,
                            public hal::IColorGradeRenderer,
                            public hal::IClaheRenderer {
 public:
  MetalRenderer();
  ~MetalRenderer() override;

  MetalRenderer(const MetalRenderer&) = delete;
  MetalRenderer& operator=(const MetalRenderer&) = delete;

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
  hal::IClaheRenderer* clahe_renderer() noexcept override { return this; }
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

  // 停播排空后调用，释放 Metal 纹理池与上游引用。
  void reset_pools() noexcept override;

  // 轻挂起或内存告警时调用，刷新 CVMetalTextureCache 并裁剪空闲纹理池与临时 LUT 缓存。
  void trim_caches() noexcept override;

  MetalGpuContext& metal_context() noexcept { return context_; }
  MetalBatchStats batch_stats() const noexcept;
  void reset_batch_stats() noexcept;
  hal::IVectorRenderer* vector_renderer() noexcept override;

  hal::IMaskRenderer* mask_renderer() noexcept override;

 private:
  struct Impl;
  MetalGpuContext context_;
  std::unique_ptr<Impl> impl_;
  std::unique_ptr<hal::IMaskRenderer> create_mask_renderer();
  std::once_flag mask_once_;
  std::unique_ptr<hal::IMaskRenderer> mask_;
  std::unique_ptr<hal::IVectorRenderer> vector_renderer_;
};

}  // namespace yacut::platform::apple
