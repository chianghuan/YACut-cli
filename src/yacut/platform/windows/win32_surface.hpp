// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Windows 桌面输出面：纯呈现壳（Win32 窗口 + Vulkan SwapChain 直通 / GDI CPU 兜底）。
//
// 渲染器由 YACutEditor 统一拥有；本输出面通过 attach_renderer() 共享 VulkanGpuContext 做零回读上屏，
// 未绑定 GPU 或 SwapChain 不可用时平滑退回 GDI 呈现。
// 头文件仅平台层引用，编辑器层只看到 hal::VideoSurface。

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "yacut/core/present_geometry.hpp"
#include "yacut/hal/surface.hpp"
#include "yacut/platform/windows/win32_window.hpp"

namespace yacut::platform::windows {

struct DesktopSurfaceConfig {
  std::uint32_t width = 640;
  std::uint32_t height = 360;
  std::wstring title{};
  bool prefer_vulkan = true;
  core::FillMode fill_mode = core::FillMode::aspect_fit;
  bool initially_visible = true;
};

class DesktopVideoSurface final : public hal::VideoSurface {
 public:
  explicit DesktopVideoSurface(DesktopSurfaceConfig config);
  ~DesktopVideoSurface() override;

  DesktopVideoSurface(const DesktopVideoSurface&) = delete;
  DesktopVideoSurface& operator=(const DesktopVideoSurface&) = delete;

  core::Status create();
  void show() noexcept;
  int run_message_loop();
  void close() noexcept;
  bool is_open() const noexcept;
  bool using_vulkan() const noexcept {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return use_vulkan_;
  }
  // 键盘按下回调（虚拟键码，见 VK_*），透传给窗口。
  void set_key_callback(DesktopWindow::KeyCallback callback);
  // 左上角文本叠层，透传给窗口。
  void set_overlay_provider(DesktopWindow::OverlayProvider provider);
  // 底部进度条状态提供器，透传给窗口。
  void set_progress_provider(DesktopWindow::ProgressProvider provider);
  // 底部进度条拖拽回调，透传给窗口。
  void set_scrub_callback(DesktopWindow::ScrubCallback callback);

  core::Status present(const core::VideoToken& token, const core::FrameRef& frame) override;
  bool supports_direct_subtitle_overlay() const noexcept override { return using_vulkan(); }
  core::Status present_with_subtitle(const core::VideoToken& token, const core::FrameRef& frame,
                                     const hal::SubtitleOverlayDesc* subtitle_overlay) override;
  hal::SurfaceInfo info() const override;
  void set_fill_mode(core::FillMode mode) noexcept override {
    std::lock_guard<std::mutex> lock(state_mutex_);
    fill_mode_ = mode;
  }
  core::FillMode fill_mode() const noexcept override {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return fill_mode_;
  }
  hal::ColorInfo display_color_space() const noexcept override;
  void set_output_color_lut(std::shared_ptr<const core::BakedColorLut3D> lut) noexcept override;
  bool attach_renderer(std::shared_ptr<hal::IRenderer> renderer) override;
  void detach_renderer() noexcept override;

  // 诊断：最近一次呈现的缩放落点与视口缓冲尺寸。
  core::PresentRect last_rect() const noexcept {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return last_rect_;
  }
  std::uint64_t presented() const noexcept {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return presented_;
  }
  const std::vector<std::uint8_t>& last_buffer() const noexcept { return scaled_; }

 private:
  DesktopWindow window_;
  DesktopPresenter presenter_;
  bool prefer_vulkan_ = true;
  std::vector<std::uint8_t> scaled_;

  mutable std::mutex state_mutex_;
  core::FillMode fill_mode_ = core::FillMode::aspect_fit;
  bool use_vulkan_ = false;
  core::PresentRect last_rect_{};
  std::uint64_t presented_ = 0;
};

}  // namespace yacut::platform::windows
