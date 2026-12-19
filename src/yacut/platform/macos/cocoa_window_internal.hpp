// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// macOS 平台层内部共享头：供 cocoa_window.mm 与 cocoa_metal_presenter.mm 共享 DesktopWindowImpl。

#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "yacut/hal/media_info.hpp"
#include "yacut/platform/macos/cocoa_window.hpp"

@class YACutPreviewView;
@class YACutOverlayView;
@class YACutWindowDelegate;
@class YACutAppDelegate;

namespace yacut::platform::macos {

struct DesktopWindowImpl {
  explicit DesktopWindowImpl(DesktopWindowConfig window_config)
      : config(std::move(window_config)),
        client_width(config.width),
        client_height(config.height) {}

  void request_redraw_main_thread();
  void request_overlay_redraw_main_thread();
  void invalidate_cursor_rects_main_thread();
  void handle_window_resized_main_thread(std::uint32_t width, std::uint32_t height);
  void handle_window_will_close_main_thread();
  void handle_window_resign_key_main_thread();
  void close_window_main_thread();
  void draw_frame_and_overlay(NSRect bounds, NSRect dirty_rect);
  void draw_overlay(NSRect bounds);
  void draw_scrubber(NSRect bounds);
  void dispatch_key(DesktopKey key);
  bool has_scrub_callback() const noexcept;
  bool handle_mouse_down_main_thread(NSPoint pt, NSRect bounds);
  void handle_mouse_dragged_main_thread(NSPoint pt, NSRect bounds);
  void handle_mouse_up_main_thread(NSPoint pt, NSRect bounds);
  void handle_mouse_moved_main_thread(NSPoint pt, NSRect bounds);
  void handle_mouse_exited_main_thread(NSRect bounds);

  DesktopWindowConfig config;
  mutable std::mutex mutex;
  NSWindow* window = nil;
  YACutPreviewView* view = nil;
  YACutOverlayView* overlay_view = nil;
  CAMetalLayer* metal_layer = nil;
  id<MTLRenderPipelineState> metal_present_pso_sdr = nil;
  id<MTLRenderPipelineState> metal_present_pso_hdr = nil;
  id<MTLSamplerState> metal_present_sampler = nil;
  id<MTLTexture> metal_dummy_odt_lut = nil;
  id<MTLTexture> metal_odt_lut_tex = nil;
  std::uint64_t metal_odt_lut_hash = 0;
  std::uint32_t metal_odt_lut_edge = 0;
  std::shared_ptr<const core::BakedColorLut3D> metal_pending_odt_lut;
  bool metal_active = false;
  bool metal_hdr_edr_active = false;
  hal::ColorPrimaries metal_layer_primaries = hal::ColorPrimaries::bt709;
  YACutWindowDelegate* window_delegate = nil;
  YACutAppDelegate* app_delegate = nil;
  NSTimer* overlay_timer = nil;
  CGColorSpaceRef color_space = nullptr;
  CGImageRef cached_image = nullptr;
  std::uint64_t cached_sequence = 0;
  bool open = false;
  bool close_requested = false;
  bool running_loop = false;
  std::uint32_t client_width = 0;
  std::uint32_t client_height = 0;
  bool present_pending = false;
  DesktopWindow::KeyCallback on_key;
  DesktopWindow::OverlayProvider overlay;
  DesktopWindow::ProgressProvider progress_provider;
  DesktopWindow::ScrubCallback on_scrub;
  bool dragging = false;
  bool hovering_bar = false;
  double drag_fraction = 0.0;
  std::shared_ptr<std::vector<std::uint8_t>> front;
  std::shared_ptr<std::vector<std::uint8_t>> back;
  std::uint32_t front_width = 0;
  std::uint32_t front_height = 0;
  std::uint32_t back_width = 0;
  std::uint32_t back_height = 0;
  std::uint64_t sequence = 0;
};

}  // namespace yacut::platform::macos
