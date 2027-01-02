// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/macos/cocoa_surface.hpp"

#include <utility>

#include "yacut/platform/apple/metal_gpu_context.hpp"
#include "yacut/platform/common/present_blit.hpp"

namespace yacut::platform::macos {

DesktopVideoSurface::DesktopVideoSurface(DesktopSurfaceConfig config)
    : window_(DesktopWindowConfig{config.width, config.height, std::move(config.title),
                                  config.enable_hdr_edr, config.initially_visible}),
      presenter_(window_),
      fill_mode_(config.fill_mode),
      prefer_metal_(config.prefer_metal) {}

DesktopVideoSurface::~DesktopVideoSurface() { detach_renderer(); }

core::Status DesktopVideoSurface::create() { return window_.create(); }

void DesktopVideoSurface::show() { window_.show(); }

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

bool DesktopVideoSurface::using_metal() const noexcept {
  std::lock_guard<std::mutex> lock(renderer_mutex_);
  return use_metal_;
}

bool DesktopVideoSurface::hdr_edr_active() const noexcept { return window_.hdr_edr_active(); }

float DesktopVideoSurface::display_edr_headroom() const noexcept {
  return window_.display_edr_headroom();
}

void DesktopVideoSurface::refresh_display_parameters() noexcept {
  window_.refresh_display_parameters();
}

hal::SurfaceInfo DesktopVideoSurface::info() const {
  const auto [width, height] = window_.client_size();
  return hal::SurfaceInfo{width, height};
}

hal::ColorInfo DesktopVideoSurface::display_color_space() const noexcept {
  if (using_metal()) {
    return window_.metal_display_color_space();
  }
  return hal::VideoSurface::display_color_space();
}

void DesktopVideoSurface::set_output_color_lut(
    std::shared_ptr<const core::BakedColorLut3D> lut) noexcept {
  window_.set_metal_output_color_lut(std::move(lut));
}

bool DesktopVideoSurface::attach_renderer(std::shared_ptr<hal::IRenderer> renderer) {
  if (!prefer_metal_ || !renderer) {
    detach_renderer();
    return false;
  }
  auto* ctx = dynamic_cast<apple::MetalGpuContext*>(&renderer->context());
  if (ctx == nullptr || !ctx->valid() || ctx->native_command_queue() == nullptr) {
    detach_renderer();
    return false;
  }
  std::shared_ptr<hal::IRenderer> previous_renderer;
  {
    std::lock_guard<std::mutex> lock(renderer_mutex_);
    previous_renderer = std::move(attached_renderer_);
    attached_renderer_ = std::move(renderer);
    metal_ctx_ = ctx;
    use_metal_ = true;
  }
  return true;
}

void DesktopVideoSurface::detach_renderer() noexcept {
  window_.set_metal_output_color_lut(nullptr);
  std::shared_ptr<hal::IRenderer> released_renderer;
  {
    std::lock_guard<std::mutex> lock(renderer_mutex_);
    use_metal_ = false;
    metal_ctx_ = nullptr;
    released_renderer = std::move(attached_renderer_);
  }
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

  const auto [viewport_width, viewport_height] = window_.client_size();
  const std::uint32_t reserved_bottom = window_.reserved_bottom_height();
  const std::uint32_t video_area_height =
      (viewport_height > reserved_bottom) ? (viewport_height - reserved_bottom) : viewport_height;
  const core::PresentMapping mapping = core::compute_present_mapping(
      texture->width, texture->height, viewport_width, video_area_height, fill_mode_);
  const core::PresentRect& rect = mapping.dst;
  if (rect.width == 0 || rect.height == 0 || mapping.src.width == 0 || mapping.src.height == 0) {
    return core::ErrorCode::invalid_argument;
  }
  last_rect_ = rect;

  // Metal 零回读上屏快路径：锁内拷出局部 shared_ptr 保活 MetalGpuContext 与 MTLCommandQueue，
  // 锁外提交避免与并发 detach_renderer() 发生竞态或 UAF，同时零拷贝叠合 Post-ODT 字幕。
  if (texture->kind == hal::TextureKind::native_texture) {
    std::shared_ptr<hal::IRenderer> renderer_guard;
    apple::MetalGpuContext* metal_ctx = nullptr;
    {
      std::lock_guard<std::mutex> lock(renderer_mutex_);
      if (use_metal_ && metal_ctx_ != nullptr && attached_renderer_ != nullptr) {
        renderer_guard = attached_renderer_;
        metal_ctx = metal_ctx_;
      }
    }
    if (metal_ctx != nullptr) {
      metal_ctx->flush_active_batch();
      const core::Status submitted = window_.present_metal_texture(
          texture->native_texture, metal_ctx->native_command_queue(), frame, rect.x, rect.y,
          rect.width, rect.height, metal_ctx->track_command_completion(), texture->color,
          subtitle_overlay);
      if (submitted.ok()) {
        ++presented_;
      }
      return submitted;
    }
  }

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
    ++presented_;
  }
  return submitted;
}

}  // namespace yacut::platform::macos
