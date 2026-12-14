// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/macos/cocoa_surface.hpp"

#include <utility>

#include "yacut/platform/apple/metal_gpu_context.hpp"
#include "yacut/platform/common/present_blit.hpp"

namespace yacut::platform::macos {

DesktopVideoSurface::DesktopVideoSurface(DesktopSurfaceConfig config)
    : window_(DesktopWindowConfig{config.width, config.height, std::move(config.title)}),
      presenter_(window_),
      fill_mode_(config.fill_mode),
      prefer_metal_(config.prefer_metal) {}

DesktopVideoSurface::~DesktopVideoSurface() { detach_renderer(); }

core::Status DesktopVideoSurface::create() { return window_.create(); }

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
  attached_renderer_ = std::move(renderer);
  metal_ctx_ = ctx;
  use_metal_ = true;
  return true;
}

void DesktopVideoSurface::detach_renderer() noexcept {
  use_metal_ = false;
  metal_ctx_ = nullptr;
  attached_renderer_.reset();
}

core::Status DesktopVideoSurface::present(const core::VideoToken& /*token*/,
                                          const core::FrameRef& frame) {
  const auto* texture = frame.as<hal::GpuTexture>();
  if (texture == nullptr || texture->native_texture == nullptr || texture->width == 0 ||
      texture->height == 0) {
    return core::ErrorCode::invalid_argument;
  }
  if (!window_.is_open()) {
    return core::ErrorCode::shutting_down;
  }

  const auto [viewport_width, viewport_height] = window_.client_size();
  const core::PresentMapping mapping = core::compute_present_mapping(
      texture->width, texture->height, viewport_width, viewport_height, fill_mode_);
  const core::PresentRect& rect = mapping.dst;
  if (rect.width == 0 || rect.height == 0 || mapping.src.width == 0 || mapping.src.height == 0) {
    return core::ErrorCode::invalid_argument;
  }
  last_rect_ = rect;

  // Metal 零回读上屏快路径：直接把合成输出的 MTLTexture 交给 CAMetalLayer（sRGB）。
  // 与上游合成共用同一条 MTLCommandQueue，Metal GPU 天然保证写后读顺序，无需 wait_cpu 阻塞。
  if (texture->kind == hal::TextureKind::native_texture && use_metal_ && metal_ctx_ != nullptr) {
    const core::Status submitted = window_.present_metal_texture(
        texture->native_texture, metal_ctx_->native_command_queue(), frame, rect.x, rect.y,
        rect.width, rect.height);
    if (submitted.ok()) {
      ++presented_;
    }
    return submitted;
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
