// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/windows/win32_surface.hpp"

#include <utility>

#include "yacut/platform/common/present_blit.hpp"

namespace yacut::platform::windows {
namespace {

#if defined(YACUT_HAS_VULKAN)
vulkan::VulkanContextOptions make_win32_vulkan_options() {
  vulkan::VulkanContextOptions opts;
  opts.required_instance_extensions = {"VK_KHR_surface", "VK_KHR_win32_surface"};
  opts.optional_instance_extensions = {"VK_EXT_swapchain_colorspace"};
  opts.enable_swapchain = true;
  return opts;
}
#endif

}  // namespace

DesktopVideoSurface::DesktopVideoSurface(DesktopSurfaceConfig config)
    :
#if defined(YACUT_HAS_VULKAN)
      vulkan_renderer_(config.prefer_vulkan
                           ? std::make_unique<vulkan::VulkanRenderer>(make_win32_vulkan_options())
                           : nullptr),
#endif
      window_(DesktopWindowConfig{config.width, config.height, std::move(config.title)}),
      presenter_(window_),
      fill_mode_(config.fill_mode) {
#if defined(YACUT_HAS_VULKAN)
  use_vulkan_ = vulkan_renderer_ != nullptr && vulkan_renderer_->valid() &&
                vulkan_renderer_->vulkan_context().swapchain_supported();
#endif
}

DesktopVideoSurface::~DesktopVideoSurface() {
#if defined(YACUT_HAS_VULKAN)
  window_.detach_vulkan();
#endif
}

core::Status DesktopVideoSurface::create() {
  const core::Status created = window_.create();
  if (!created.ok()) {
    return created;
  }
#if defined(YACUT_HAS_VULKAN)
  if (use_vulkan_ && vulkan_renderer_ != nullptr) {
    if (!window_.attach_vulkan(vulkan_renderer_->vulkan_context()).ok()) {
      // SwapChain 挂载失败时平滑降级回 CPU + GDI 渲染。
      use_vulkan_ = false;
    }
  }
#endif
  return {};
}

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

hal::IRenderer& DesktopVideoSurface::renderer() noexcept {
#if defined(YACUT_HAS_VULKAN)
  if (use_vulkan_ && vulkan_renderer_ != nullptr) {
    return *vulkan_renderer_;
  }
#endif
  return cpu_renderer_;
}

void DesktopVideoSurface::on_pipeline_destroy() noexcept {
#if defined(YACUT_HAS_VULKAN)
  window_.release_vulkan_cached_frame();
  if (vulkan_renderer_ != nullptr) {
    vulkan_renderer_->reset_pools();
  }
#endif
  cpu_renderer_.release_resources();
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

#if defined(YACUT_HAS_VULKAN)
  // Vulkan 零回读上屏快路径：通过 timeline semaphore 做 GPU-to-GPU 同步，呈现线程零 wait_cpu。
  if (texture->kind == hal::TextureKind::native_texture && use_vulkan_) {
    const core::Status submitted =
        window_.present_vulkan_frame(frame, rect.x, rect.y, rect.width, rect.height);
    if (submitted.ok()) {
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

  // 非零回读 CPU 路径：读取像素前须等待上游 GPU 工作落盘（纯 CPU 渲染 seq==0 时直接跳过）。
  const core::FrameSync sync = frame.sync();
  if (!sync.ready() && !renderer().context().wait_cpu(sync)) {
    return core::ErrorCode::render_failed;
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

}  // namespace yacut::platform::windows
