// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "yacut/config.hpp"
#include "yacut/core/color_management.hpp"
#include "yacut/core/runtime/frame_output.hpp"
#include "yacut/hal/media_info.hpp"

#if YACUT_HAS_VULKAN
namespace yacut::hal {
class IRenderer;
struct SubtitleOverlayDesc;
}  // namespace yacut::hal
namespace yacut::platform::vulkan {
class VulkanGpuContext;
}  // namespace yacut::platform::vulkan
#endif

namespace yacut::platform::windows {

struct DesktopWindowConfig {
  std::uint32_t width = 640;
  std::uint32_t height = 360;
  std::wstring title{};
  bool initially_visible = true;
};

enum class ScrubPhase : std::uint8_t { begin, move, end };

struct ProgressOverlay {
  double fraction = 0.0;  // [0.0, 1.0]
  std::wstring label;     // 进度条右侧/上方文本（如当前/总时长与 seek 耗时）
};

class DesktopPresenter;

class DesktopWindow {
 public:
  explicit DesktopWindow(DesktopWindowConfig config);
  ~DesktopWindow();

  DesktopWindow(const DesktopWindow&) = delete;
  DesktopWindow& operator=(const DesktopWindow&) = delete;

  core::Status create();
  void show() noexcept;
  int run_message_loop();
  void close() noexcept;
  bool is_open() const noexcept;
  std::pair<std::uint32_t, std::uint32_t> client_size() const noexcept;
  // 底部进度条独占保留高度（未注册 progress_provider 时为 0）。
  std::uint32_t reserved_bottom_height() const noexcept;

  // 键盘按下回调（虚拟键码，见 VK_*）。在消息循环线程触发。
  using KeyCallback = std::function<void(std::uint32_t virtual_key)>;
  void set_key_callback(KeyCallback callback);

  // 左上角文本叠层（如毫秒读秒器）。在消息线程中同步调用，返回的文本为空时不绘制。
  using OverlayProvider = std::function<std::wstring()>;
  void set_overlay_provider(OverlayProvider provider);

  // 底部进度条状态提供器（仅在注册后绘制底部进度条）。
  using ProgressProvider = std::function<ProgressOverlay()>;
  void set_progress_provider(ProgressProvider provider);

  // 底部进度条点击/拖拽回调（在消息循环线程触发，宿主应避免同步长阻塞）。
  using ScrubCallback = std::function<void(ScrubPhase phase, double fraction)>;
  void set_scrub_callback(ScrubCallback callback);

#if YACUT_HAS_VULKAN
  // 挂载 Vulkan SwapChain 呈现通道（窗口 create() 后调用）；强持有 renderer_owner 直至 detach_vulkan()，
  // 保证 VkDevice / VkInstance 晚于 SwapChain 与 VkSurfaceKHR 析构。
  core::Status attach_vulkan(std::shared_ptr<hal::IRenderer> renderer_owner,
                             vulkan::VulkanGpuContext& context);
  void release_vulkan_cached_frame() noexcept;
  void detach_vulkan() noexcept;
  core::Status present_vulkan_frame(const core::FrameRef& frame, std::uint32_t rect_x,
                                    std::uint32_t rect_y, std::uint32_t rect_w,
                                    std::uint32_t rect_h,
                                    const hal::SubtitleOverlayDesc* subtitle_overlay = nullptr,
                                    std::uint32_t viewport_w = 0, std::uint32_t viewport_h = 0);
  void set_vulkan_output_color_lut(std::shared_ptr<const core::BakedColorLut3D> lut) noexcept;
  hal::ColorInfo vulkan_display_color_space() const noexcept;
#endif

 private:
  struct Impl;
  std::shared_ptr<Impl> impl_;

  friend class DesktopPresenter;
};

class DesktopPresenter final : public core::IFramePresenter {
 public:
  struct Snapshot {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint64_t sequence = 0;
    std::vector<std::uint8_t> bgra;
  };

  explicit DesktopPresenter(DesktopWindow& window) : window_(window) {}

  core::Status present(const core::VideoToken& token, const core::FrameRef& frame) override;
  // 直接提交视口尺寸的 BGRA 缓冲（输出面缩放后使用），不改变窗口尺寸语义。
  core::Status present_bgra(const std::uint8_t* pixels, std::uint32_t width,
                            std::uint32_t height);
  Snapshot snapshot() const;

 private:
  core::Status submit_pixels(const std::uint8_t* source, std::uint32_t width,
                             std::uint32_t height, bool swap_red_blue);

  DesktopWindow& window_;
};

}  // namespace yacut::platform::windows
