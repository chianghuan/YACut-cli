// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 平台无关 Vulkan SwapChain 呈现器：
// - 接收平台窗口壳创建的不透明 VkSurfaceKHR（uint64_t 编码）；
// - 支持 HDR10（A2B10G10R10_UNORM + VK_COLOR_SPACE_HDR10_ST2084_EXT + VK_EXT_hdr_metadata）、
//   scRGB 线性直通（R16G16B16A16_SFLOAT + VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT）与
//   标准 SDR（VK_COLOR_SPACE_SRGB_NONLINEAR_KHR）自动协商与热切换；
// - 视口等比缩放（黑边）、可选显示器色域 3×3 / 3D LUT 修正以及透明 UI 叠层（进度条/读秒）混合；
// - 零 OS SDK 头文件、零 <vulkan/vulkan.h>。

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "yacut/core/color_management.hpp"
#include "yacut/core/error.hpp"
#include "yacut/export.hpp"
#include "yacut/core/hdr_display_policy.hpp"
#include "yacut/core/runtime/frame_ref.hpp"
#include "yacut/hal/media_info.hpp"
#include "yacut/platform/vulkan/vulkan_gpu_context.hpp"

namespace yacut::platform::vulkan {

// 工作空间（BT.709 / sRGB）→ 目标显示器色彩变换：
// - 优先使用完整 ICC / EDID 烘焙的 3D LUT（lut_size >= 2 且 lut_rgba16 有效，覆盖矩阵 + TRC 曲线 + 校色表）；
// - 其次回退到线性光 3×3 色域矩阵（enabled == true）；
// - 当系统已由 DWM/ACM/HDR 接管色彩管理，或显示器本身为标准 sRGB 时，两者均关闭直通。
struct DisplayColorTransform {
  bool enabled = false;
  // Windows Advanced Color / HDR（或 Linux HDR 输出）激活时置 true，用于按需自动协商 HDR10 SwapChain。
  bool advanced_color_active = false;
  std::array<float, 4> row0{1.0F, 0.0F, 0.0F, 0.0F};
  std::array<float, 4> row1{0.0F, 1.0F, 0.0F, 0.0F};
  std::array<float, 4> row2{0.0F, 0.0F, 1.0F, 0.0F};

  std::uint32_t lut_size = 0;
  std::uint64_t lut_generation = 0;
  std::shared_ptr<const std::vector<std::uint16_t>> lut_rgba16;

  bool has_lut() const noexcept {
    return lut_size >= 2U && lut_rgba16 != nullptr &&
           lut_rgba16->size() ==
               static_cast<std::size_t>(lut_size) * lut_size * lut_size * 4U;
  }
};

// 可选 UI 叠层位图（BGRA8 直通 Alpha），仅在 generation 变化时重新上传 GPU。
struct OverlayBitmap {
  const std::uint8_t* bgra = nullptr;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint64_t generation = 0;
};

struct VulkanSwapchainOptions {
  // 为 true 时强制优先协商 HDR10 ST.2084 / scRGB SwapChain（若表面不支持自动回落 SDR）。
  bool prefer_hdr_output = false;
};

class YACUT_API VulkanSwapchain {
 public:
  VulkanSwapchain(VulkanGpuContext& context, std::uint64_t vk_surface_handle,
                  VulkanSwapchainOptions options = {});
  ~VulkanSwapchain();

  VulkanSwapchain(const VulkanSwapchain&) = delete;
  VulkanSwapchain& operator=(const VulkanSwapchain&) = delete;

  bool valid() const noexcept;
  void set_prefer_hdr_output(bool enable) noexcept;
  void set_hdr_metadata(std::optional<hal::HdrStaticMetadata> metadata) noexcept;
  // 设置/清除实时预览 ODT 3D LUT（如 ACES 2.0 / .cube，级联于显示器 ICC LUT 之前，仅作用于视频帧）。
  void set_output_color_lut(std::shared_ptr<const core::BakedColorLut3D> lut) noexcept;
  bool hdr_passthrough_active() const noexcept;
  core::HdrDisplayMode active_display_mode() const noexcept;

  // 提交一帧工作空间原生纹理上屏；video_frame 允许为空（仅刷新叠层、字幕空帧或清黑）。
  core::Status present(const core::FrameRef& video_frame, std::uint32_t viewport_width,
                       std::uint32_t viewport_height, std::uint32_t rect_x, std::uint32_t rect_y,
                       std::uint32_t rect_w, std::uint32_t rect_h,
                       const DisplayColorTransform& display_color,
                       const OverlayBitmap* overlay = nullptr,
                       const hal::SubtitleOverlayDesc* subtitle_overlay = nullptr);

  // 仅使用上一帧已提交的视频纹理重绘（用于暂停时更新叠层/拖拽进度条）。
  core::Status represent_overlay(std::uint32_t viewport_width, std::uint32_t viewport_height,
                                 const DisplayColorTransform& display_color,
                                 const OverlayBitmap* overlay,
                                 const hal::SubtitleOverlayDesc* subtitle_overlay = nullptr,
                                 std::uint32_t reserved_bottom_px = 0);

  // 释放缓存的视频帧引用（在停播拆图前调用，避免钉住渲染器纹理池）。
  void release_cached_frame() noexcept;

  // 销毁 SwapChain 及关联渲染资源（不销毁外部传入的 VkSurfaceKHR，由平台窗口壳负责销毁）。
  void destroy() noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Android 平台辅助：通过动态加载的 vkCreateAndroidSurfaceKHR 从 ANativeWindow* 创建 VkSurfaceKHR
// （返回 uint64_t 编码句柄，失败或非 Android 平台返回 0），以及对应的 VkSurfaceKHR 销毁辅助。
// 保持本头文件零 <vulkan/vulkan.h> 与零 Android NDK 头文件依赖。
YACUT_API std::uint64_t create_android_surface(VulkanGpuContext& context,
                                               void* native_window) noexcept;
// OHOS 平台辅助：通过动态加载的 vkCreateSurfaceOHOS 从 OHNativeWindow* 创建 VkSurfaceKHR
// （返回 uint64_t 编码句柄，失败或非 OHOS 平台返回 0）。
// 保持本头文件零 <vulkan/vulkan.h> 与零 OHOS NDK 头文件依赖。
YACUT_API std::uint64_t create_ohos_surface(VulkanGpuContext& context,
                                            void* native_window) noexcept;
YACUT_API void destroy_surface(VulkanGpuContext& context,
                               std::uint64_t vk_surface_handle) noexcept;

}  // namespace yacut::platform::vulkan
