// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/windows/win32_surface.hpp"

#include <utility>

#include "yacut/config.hpp"
#include "yacut/platform/common/present_blit.hpp"
#if YACUT_HAS_VULKAN
#include "yacut/platform/vulkan/vulkan_gpu_context.hpp"
#endif

namespace yacut::platform::windows {

DesktopVideoSurface::DesktopVideoSurface(DesktopSurfaceConfig config)
    : window_(DesktopWindowConfig{config.width, config.height, std::move(config.title),
                                  config.initially_visible}),
      presenter_(window_),
      prefer_vulkan_(config.prefer_vulkan),
      fill_mode_(config.fill_mode) {}

DesktopVideoSurface::~DesktopVideoSurface() { detach_renderer(); }

core::Status DesktopVideoSurface::create() { return window_.create(); }

void DesktopVideoSurface::show() noexcept { window_.show(); }

int DesktopVideoSurface::run_message_loop() { return window_.run_message_loop(); }

void DesktopVideoSurface::close() noexcept { window_.close(); }

void DesktopVideoSurface::set_key_callback(DesktopWindow::KeyCallback callback) {
  window_.set_key_callback(std::move(callback));
}

void DesktopVideoSurface::set_overlay_provider(DesktopWindow::OverlayProvider provider) {
  window_.set_overlay_provider(std::move(provider));
}

void DesktopVideoSurface::set_progress_provider(DesktopWindow::ProgressProvider provider) {
  window_.set_progress_provider(std::move(provider));
}

void DesktopVideoSurface::set_scrub_callback(DesktopWindow::ScrubCallback callback) {
  window_.set_scrub_callback(std::move(callback));
}

bool DesktopVideoSurface::is_open() const noexcept { return window_.is_open(); }

hal::SurfaceInfo DesktopVideoSurface::info() const {
  const auto [width, height] = window_.client_size();
  return hal::SurfaceInfo{width, height};
}

hal::ColorInfo DesktopVideoSurface::display_color_space() const noexcept {
#if YACUT_HAS_VULKAN
  if (using_vulkan()) {
    return window_.vulkan_display_color_space();
  }
#endif
  return hal::VideoSurface::display_color_space();
}

void DesktopVideoSurface::set_output_color_lut(
    std::shared_ptr<const core::BakedColorLut3D> lut) noexcept {
#if YACUT_HAS_VULKAN
  window_.set_vulkan_output_color_lut(std::move(lut));
#else
  (void)lut;
#endif
}

bool DesktopVideoSurface::attach_renderer(std::shared_ptr<hal::IRenderer> renderer) {
#if YACUT_HAS_VULKAN
  if (!prefer_vulkan_ || !renderer) {
    detach_renderer();
    return false;
  }
  auto* vk_ctx = dynamic_cast<vulkan::VulkanGpuContext*>(&renderer->context());
  if (vk_ctx == nullptr || !vk_ctx->valid() || !vk_ctx->swapchain_supported()) {
    detach_renderer();
    return false;
  }
  if (!window_.attach_vulkan(std::move(renderer), *vk_ctx).ok()) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    use_vulkan_ = false;
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    use_vulkan_ = true;
  }
  return true;
#else
  (void)renderer;
  return false;
#endif
}

void DesktopVideoSurface::detach_renderer() noexcept {
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    use_vulkan_ = false;
  }
#if YACUT_HAS_VULKAN
  window_.detach_vulkan();
#endif
}

core::Status DesktopVideoSurface::present(const core::VideoToken& token,
                                          const core::FrameRef& frame) {
  return present_with_subtitle(token, frame, nullptr);
}

core::Status DesktopVideoSurface::present_with_subtitle(
    const core::VideoToken& /*token*/, const core::FrameRef& frame,
    const hal::SubtitleOverlayDesc* subtitle_overlay) {
  const auto* texture = frame.as<hal::GpuTexture>();
  if (texture == nullptr || texture->native_texture == nullptr || texture->width == 0 ||
      texture->height == 0) {
    return core::ErrorCode::invalid_argument;
  }
  if (!window_.is_open()) {
    return core::ErrorCode::shutting_down;
  }

  core::FillMode mode = core::FillMode::aspect_fit;
  bool use_vulkan = false;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    mode = fill_mode_;
    use_vulkan = use_vulkan_;
  }

  const auto [viewport_width, viewport_height] = window_.client_size();
  const std::uint32_t reserved_bottom = window_.reserved_bottom_height();
  const std::uint32_t video_area_height =
      (viewport_height > reserved_bottom) ? (viewport_height - reserved_bottom) : viewport_height;
  const core::PresentMapping mapping = core::compute_present_mapping(
      texture->width, texture->height, viewport_width, video_area_height, mode);
  const core::PresentRect& rect = mapping.dst;
  if (rect.width == 0 || rect.height == 0 || mapping.src.width == 0 || mapping.src.height == 0) {
    return core::ErrorCode::invalid_argument;
  }
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    last_rect_ = rect;
  }

#if YACUT_HAS_VULKAN
  // Vulkan 零回读上屏快路径：通过 timeline semaphore 做 GPU-to-GPU 同步，同步传入 Post-ODT 字幕叠层。
  if (texture->kind == hal::TextureKind::native_texture && use_vulkan) {
    const core::Status submitted = window_.present_vulkan_frame(
        frame, rect.x, rect.y, rect.width, rect.height, subtitle_overlay,
        viewport_width, viewport_height);
    if (submitted.ok()) {
      std::lock_guard<std::mutex> lock(state_mutex_);
      ++presented_;
    }
    return submitted;
  }
#endif

  if (texture->kind != hal::TextureKind::cpu_buffer ||
      (texture->format != hal::PixelFormat::bgra8 &&
       texture->format != hal::PixelFormat::rgba8)) {
    return core::ErrorCode::unsupported_format;
  }

  const auto* source = static_cast<const std::uint8_t*>(texture->native_texture);
  const bool swap_red_blue = texture->format == hal::PixelFormat::rgba8;
  const bool used_scaled = common::blit_present_bgra(
      source, texture->width, texture->height, swap_red_blue, viewport_width, viewport_height,
      mapping, scaled_);
  const std::uint8_t* pixels = used_scaled ? scaled_.data() : source;
  const core::Status submitted =
      presenter_.present_bgra(pixels, viewport_width, viewport_height);
  if (submitted.ok()) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    ++presented_;
  }
  return submitted;
}

}  // namespace yacut::platform::windows
