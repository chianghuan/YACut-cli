// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Android 原生视频输出面（ANativeWindow + Vulkan SwapChain 零回读上屏 / CPU lock 自动兜底）。
//
// 职责边界：
// - 持有宿主 Surface 转换得到的 ANativeWindow*（内部 ANativeWindow_acquire / release 独立管理引用计数）；
// - 首选路径：经 attach_renderer() 共享编辑器 VulkanGpuContext + VulkanSwapchain（VK_KHR_android_surface），
//   零回读上屏并支持 Post-ODT 字幕叠层；
// - 兜底路径：当设备不支持 Vulkan 或 SwapChain 创建失败时，自动回落 ANativeWindow_lock / unlockAndPost
//   （BGRA8 -> RGBA8 WINDOW_FORMAT_RGBA_8888）；
// - 生命周期契约：replace_window() / detach_window() 同步持有 submit_mutex，确保 SurfaceHolder.surfaceDestroyed
//   返回前在途 GPU/CPU 提交已彻底排空；set_backgrounded(true) 阻断后台提交；
// - 纯 C++20 头文件，零 <android/native_window.h> / <vulkan/vulkan.h> 泄漏。

#include <cstdint>
#include <memory>

#include "yacut/core/color_management.hpp"
#include "yacut/core/present_geometry.hpp"
#include "yacut/export.hpp"
#include "yacut/hal/surface.hpp"

struct ANativeWindow;

namespace yacut::platform::android {

struct AndroidSurfaceConfig {
  // 宿主 ANativeWindow*（由 ANativeWindow_fromSurface 获取；内部自动 ANativeWindow_acquire，
  // 构造返回后宿主可立即 release 自身引用）；传 nullptr 表示无窗口挂起态。
  ANativeWindow* native_window = nullptr;
  // 初始视口尺寸（像素；为 0 时自动向 ANativeWindow 查询，兜底为 1）。
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  core::FillMode fill_mode = core::FillMode::aspect_fit;
  // 优先走 Vulkan SwapChain（VK_KHR_android_surface）零回读上屏；不可用时自动回落 CPU 路径。
  bool prefer_vulkan = true;
  // 是否在支持的设备上协商 HDR10 / scRGB Vulkan SwapChain。
  bool enable_hdr = false;
};

class YACUT_API AndroidVideoSurface final : public hal::VideoSurface {
 public:
  explicit AndroidVideoSurface(AndroidSurfaceConfig config = {});
  ~AndroidVideoSurface() override;

  AndroidVideoSurface(const AndroidVideoSurface&) = delete;
  AndroidVideoSurface& operator=(const AndroidVideoSurface&) = delete;

  // 宿主 Surface 尺寸变化时更新像素尺寸（单位：像素）。
  void set_drawable_size(std::uint32_t width_px, std::uint32_t height_px) noexcept;

  // 显式通知前后台切换：进入后台后同步排空在途提交并阻断后续帧提交（返回 ok）。
  void set_backgrounded(bool backgrounded) noexcept;
  bool is_backgrounded() const noexcept;

  // 热替换或摘除底层 ANativeWindow（同步持有 submit_mutex，保证 surfaceDestroyed 返回时零在途提交）。
  // 内部对 new_window 执行 ANativeWindow_acquire；传 nullptr 等价于 detach_window()。
  void replace_window(ANativeWindow* new_window, std::uint32_t width_px = 0,
                      std::uint32_t height_px = 0) noexcept;
  void detach_window() noexcept;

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

}  // namespace yacut::platform::android
