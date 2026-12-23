// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// HarmonyOS (OHOS) 原生视频输出面（OHNativeWindow + Vulkan SwapChain 零回读上屏 / CPU 兜底）。
//
// 职责边界：
// - 持有 XComponent 提供的 OHNativeWindow*（内部经 OH_NativeWindow_NativeObjectReference /
//   Unreference 独立管理引用计数）；
// - 首选路径：经 attach_renderer() 共享编辑器 VulkanGpuContext + VulkanSwapchain（VK_OHOS_surface），
//   零回读上屏并支持 Post-ODT 字幕叠层；
// - 兜底路径：当设备不支持 Vulkan 或 SwapChain 创建失败时，自动回落
//   OH_NativeWindow_NativeWindowRequestBuffer / OH_NativeWindow_NativeWindowFlushBuffer
//   （BGRA8 -> RGBA8）；
// - 生命周期契约：set_native_window() / clear_native_window() 同步持有 submit_mutex，
//   确保 XComponent OnSurfaceDestroyed 返回前在途 GPU/CPU 提交已彻底排空；
//   set_backgrounded(true) 阻断后台提交；
// - 纯 C++20 头文件，零 <native_window/external_window.h> / <vulkan/vulkan.h> 泄漏。

#include <cstdint>
#include <memory>

#include "yacut/core/color_management.hpp"
#include "yacut/core/present_geometry.hpp"
#include "yacut/export.hpp"
#include "yacut/hal/surface.hpp"

struct NativeWindow;
using OHNativeWindow = struct NativeWindow;

namespace yacut::platform::ohos {

struct OhosSurfaceConfig {
  // 宿主 OHNativeWindow*（来自 XComponent OnSurfaceCreated；内部自动增加引用计数，
  // 构造返回后宿主可独立管理自身引用）；传 nullptr 表示无窗口挂起态。
  OHNativeWindow* native_window = nullptr;
  // 初始视口尺寸（像素；为 0 时自动向 OHNativeWindow 查询，兜底为 1）。
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  core::FillMode fill_mode = core::FillMode::aspect_fit;
  // 优先走 Vulkan SwapChain（VK_OHOS_surface）零回读上屏；不可用时自动回落 CPU 路径。
  bool prefer_vulkan = true;
  // 是否在支持的设备上协商 HDR10 / scRGB Vulkan SwapChain。
  bool enable_hdr = false;
};

class YACUT_API OhosVideoSurface final : public hal::VideoSurface {
 public:
  explicit OhosVideoSurface(OhosSurfaceConfig config = {});
  ~OhosVideoSurface() override;

  OhosVideoSurface(const OhosVideoSurface&) = delete;
  OhosVideoSurface& operator=(const OhosVideoSurface&) = delete;

  // 绑定或热替换底层 OHNativeWindow（同步持有 submit_mutex，保证 OnSurfaceDestroyed 返回时
  // 零在途提交）。内部对 window 增加引用计数；传 nullptr 等价于 clear_native_window()。
  void set_native_window(OHNativeWindow* window, std::uint32_t width_px = 0,
                         std::uint32_t height_px = 0) noexcept;
  void clear_native_window() noexcept;

  // 宿主 XComponent Surface 尺寸变化时更新像素尺寸（单位：像素）。
  void on_surface_resized(std::uint32_t width_px, std::uint32_t height_px) noexcept;

  // 显式通知前后台切换：进入后台后同步排空在途提交并阻断后续帧提交（返回 ok）。
  void set_backgrounded(bool backgrounded) noexcept;
  bool is_backgrounded() const noexcept;

  bool valid() const noexcept;
  bool using_vulkan() const noexcept;
  bool hdr_passthrough_active() const noexcept;
  core::PresentRect last_rect() const noexcept;
  std::uint64_t presented() const noexcept;

  core::Status present(const core::VideoToken& token, const core::FrameRef& frame) override;
  bool supports_direct_subtitle_overlay() const noexcept override { return using_vulkan(); }
  core::Status present_with_subtitle(const core::VideoToken& token, const core::FrameRef& frame,
                                     const hal::SubtitleOverlayDesc* subtitle_overlay) override;
  hal::SurfaceInfo info() const override;
  void set_fill_mode(core::FillMode mode) noexcept override;
  core::FillMode fill_mode() const noexcept override;
  hal::ColorInfo display_color_space() const noexcept override;
  void set_output_color_lut(std::shared_ptr<const core::BakedColorLut3D> lut) noexcept override;
  bool attach_renderer(std::shared_ptr<hal::IRenderer> renderer) override;
  void detach_renderer() noexcept override;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace yacut::platform::ohos
