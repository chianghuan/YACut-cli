// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// macOS 窗口壳与 apple::MetalLayerPresenter 的薄胶水层（仅负责 NSScreen EDR headroom 查询与
// 主线程 CAMetalLayer 可见性激活，零回读上屏与色彩管理逻辑统一收口在 platform/apple/metal_layer_presenter.mm）。

#include "yacut/platform/macos/cocoa_window_internal.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>

namespace yacut::platform::macos {

bool DesktopWindow::hdr_edr_active() const noexcept {
  std::shared_ptr<apple::MetalLayerPresenter> presenter;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    presenter = impl_->metal_presenter;
  }
  return presenter != nullptr && presenter->hdr_edr_active();
}

float DesktopWindow::display_edr_headroom() const noexcept {
  if (![NSThread isMainThread]) {
    return impl_->cached_edr_headroom.load(std::memory_order_acquire);
  }
  @autoreleasepool {
    NSWindow* win = nil;
    {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      win = impl_->window;
    }
    NSScreen* screen = (win != nil && [win screen] != nil) ? [win screen] : [NSScreen mainScreen];
    if (screen == nil) {
      impl_->cached_edr_headroom.store(1.0F, std::memory_order_release);
      return 1.0F;
    }
    CGFloat headroom = 1.0;
    if (@available(macOS 10.15, *)) {
      headroom = std::max(headroom, [screen maximumExtendedDynamicRangeColorComponentValue]);
      headroom =
          std::max(headroom, [screen maximumPotentialExtendedDynamicRangeColorComponentValue]);
    }
    const float result = static_cast<float>(std::max<CGFloat>(1.0, headroom));
    impl_->cached_edr_headroom.store(result, std::memory_order_release);
    return result;
  }
}

void DesktopWindow::set_metal_output_color_lut(
    std::shared_ptr<const core::BakedColorLut3D> lut) noexcept {
  std::shared_ptr<apple::MetalLayerPresenter> presenter;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->metal_pending_odt_lut = lut;
    presenter = impl_->metal_presenter;
  }
  if (presenter != nullptr) {
    presenter->set_output_color_lut(std::move(lut));
  }
}

hal::ColorInfo DesktopWindow::metal_display_color_space() const noexcept {
  std::shared_ptr<apple::MetalLayerPresenter> presenter;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    presenter = impl_->metal_presenter;
  }
  if (presenter != nullptr) {
    return presenter->display_color_space();
  }
  return hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                        hal::MatrixCoefficients::identity, hal::ColorRange::full,
                        hal::BitDepth::bit8};
}

core::Status DesktopWindow::present_metal_texture(
    const void* mtl_texture, const void* mtl_command_queue, core::FrameRef frame,
    std::uint32_t rect_x, std::uint32_t rect_y, std::uint32_t rect_w, std::uint32_t rect_h,
    std::shared_ptr<void> completion_guard, const hal::ColorInfo& src_color,
    const hal::SubtitleOverlayDesc* subtitle_overlay) {
  std::shared_ptr<apple::MetalLayerPresenter> presenter;
  std::uint32_t vp_w = 1;
  std::uint32_t vp_h = 1;
  bool enable_hdr_edr = true;
  bool need_activate = false;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->open || impl_->metal_presenter == nullptr) {
      return core::ErrorCode::shutting_down;
    }
    presenter = impl_->metal_presenter;
    vp_w = std::max<std::uint32_t>(1U, impl_->client_width);
    vp_h = std::max<std::uint32_t>(1U, impl_->client_height);
    enable_hdr_edr = impl_->config.enable_hdr_edr;
    if (!impl_->metal_active) {
      impl_->metal_active = true;
      need_activate = true;
    }
  }

  presenter->set_drawable_size(vp_w, vp_h);
  presenter->set_display_edr_headroom(enable_hdr_edr ? display_edr_headroom() : 1.0F);

  if (need_activate) {
    std::weak_ptr<DesktopWindowImpl> weak = impl_;
    dispatch_async(dispatch_get_main_queue(), ^{
      auto locked = weak.lock();
      if (!locked) {
        return;
      }
      CAMetalLayer* ml = nil;
      id ov = nil;
      {
        std::lock_guard<std::mutex> lock(locked->mutex);
        if (!locked->open) {
          return;
        }
        ml = locked->metal_layer;
        ov = locked->overlay_view;
      }
      if (ml != nil) {
        ml.hidden = NO;
      }
      if (ov != nil) {
        [(NSView*)ov setNeedsDisplay:YES];
      }
    });
  }

  return presenter->present_texture(mtl_texture, mtl_command_queue, std::move(frame), rect_x,
                                    rect_y, rect_w, rect_h, std::move(completion_guard), src_color,
                                    subtitle_overlay);
}

}  // namespace yacut::platform::macos
