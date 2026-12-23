// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 平台无关壳的 Apple CAMetalLayer 零回读上屏呈现器（不自建任何 NSWindow/UIView）：
// - 宿主自行创建 NSView/UIView 与 CAMetalLayer，将 `(__bridge void*)layer` 传入本类；
// - 本类完整负责零回读 Metal 渲染、HDR EDR 直通协商（extendedLinearDisplayP3 /
//   extendedLinearITUR_2020）以及 OCIO ODT 3D LUT 上屏采样；
// - 宿主仅在窗口尺寸或所在屏幕变化时喂入 `set_drawable_size()` 与
//   `set_display_edr_headroom()`（如 NSScreen.maximumPotentialExtendedDynamicRangeColorComponentValue）；
// - 零 Objective-C / Metal / QuartzCore 头文件泄漏，纯 C++20 接口。

#include <cstdint>
#include <memory>

#include "yacut/core/color_management.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/runtime/frame_ref.hpp"
#include "yacut/export.hpp"
#include "yacut/hal/media_info.hpp"
#include "yacut/hal/renderer.hpp"

namespace yacut::platform::apple {

struct MetalLayerPresenterOptions {
  // 允许在 HDR 帧 + 支持 EDR 的屏幕上自动开启 extended linear EDR 直通。
  bool enable_hdr_edr = true;
};

class YACUT_API MetalLayerPresenter {
 public:
  // `ca_metal_layer` 为宿主持有的 `(__bridge void*)CAMetalLayer*`。
  explicit MetalLayerPresenter(void* ca_metal_layer, MetalLayerPresenterOptions options = {});
  ~MetalLayerPresenter();

  MetalLayerPresenter(const MetalLayerPresenter&) = delete;
  MetalLayerPresenter& operator=(const MetalLayerPresenter&) = delete;

  bool valid() const noexcept;

  // 宿主在视图尺寸变化时更新目标逻辑/像素尺寸（单位：像素）。
  void set_drawable_size(std::uint32_t width, std::uint32_t height) noexcept;

  // 预绑定用于呈现的 MTLDevice（主线程安全，避免渲染线程修改 CAMetalLayer.device）。
  void set_device(const void* mtl_device) noexcept;

  // 宿主在切换屏幕或收到显示参数变化通知时注入当前屏幕 EDR headroom（>= 1.0）。
  void set_display_edr_headroom(float headroom) noexcept;

  // 切屏或屏幕色彩配置变化时刷新绑定 CAMetalLayer 的色彩空间与 EDR 状态。
  void refresh_display_colorspace() noexcept;

  // 挂载或清除 OCIO 烘焙的 ODT 3D LUT（nullptr 表示直通）。
  void set_output_color_lut(std::shared_ptr<const core::BakedColorLut3D> lut) noexcept;

  bool hdr_edr_active() const noexcept;
  hal::ColorInfo display_color_space() const noexcept;

  // 零回读呈现一帧 Metal 纹理至绑定的 CAMetalLayer。
  // `mtl_texture` 为 `(__bridge const void*)id<MTLTexture>`，
  // `mtl_command_queue` 为 `(__bridge const void*)id<MTLCommandQueue>`。
  core::Status present_texture(const void* mtl_texture, const void* mtl_command_queue,
                               core::FrameRef frame, std::uint32_t rect_x, std::uint32_t rect_y,
                               std::uint32_t rect_w, std::uint32_t rect_h,
                               std::shared_ptr<void> completion_guard,
                               const hal::ColorInfo& src_color = {},
                               const hal::SubtitleOverlayDesc* subtitle_overlay = nullptr);

  // 解除与外部 CAMetalLayer 的绑定并释放 GPU 呈现管线资源。
  void detach() noexcept;

 private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

}  // namespace yacut::platform::apple
