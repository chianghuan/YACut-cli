// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// iOS 原生视频输出面（CAMetalLayer 零回读上屏 + Post-ODT 字幕叠层 + iOS 16+ HDR EDR + 后台 GPU 保护）。
//
// 职责边界：
// - 不自建 UIWindow / UIView；宿主将 UIView.layer（CAMetalLayer*）经 `(__bridge void*)` 传入；
// - 通过 attach_renderer() 共享编辑器持有的 MetalGpuContext，复用了 apple::MetalLayerPresenter；
// - 监听 UIApplication 前后台通知，并在 set_backgrounded(true) 时串行排空呈现边界，
//   杜绝 iOS 退后台后提交 Metal CommandBuffer 触发的 SIGKILL；
// - 纯 C++20 接口，零 Objective-C / UIKit / Metal 头文件泄漏。

#include <cstdint>
#include <memory>

#include "yacut/core/color_management.hpp"
#include "yacut/core/present_geometry.hpp"
#include "yacut/export.hpp"
#include "yacut/hal/surface.hpp"

namespace yacut::platform::ios {

struct IosSurfaceConfig {
  // 宿主 UIView 持有的 `(__bridge void*)CAMetalLayer*`。
  void* ca_metal_layer = nullptr;
  // 初始视口尺寸（设备像素，>= 1）。
  std::uint32_t width = 1;
  std::uint32_t height = 1;
  core::FillMode fill_mode = core::FillMode::aspect_fit;
  // iOS 16+ 支持 EDR 的屏幕上允许开启 extended linear HDR 直通；iOS 15 自动回落 SDR。
  bool enable_hdr_edr = true;
};

class YACUT_API IosVideoSurface final : public hal::VideoSurface {
 public:
  explicit IosVideoSurface(IosSurfaceConfig config);
  ~IosVideoSurface() override;

  IosVideoSurface(const IosVideoSurface&) = delete;
  IosVideoSurface& operator=(const IosVideoSurface&) = delete;

  // 宿主视图尺寸 / 旋转 / scale 变化时更新像素尺寸（width_px / height_px 单位为像素）。
  void set_drawable_size(std::uint32_t width_px, std::uint32_t height_px) noexcept;

  // 宿主可选显式注入当前屏幕 EDR headroom（>= 1.0）；未注入时自动从 UIScreen 查询。
  void set_display_edr_headroom(float headroom) noexcept;

  // 显式通知前后台切换：进入后台后阻止向 Metal 队列提交新命令，防止 iOS 后台 GPU 强杀。
  void set_backgrounded(bool backgrounded) noexcept;
  bool is_backgrounded() const noexcept;

  // 热替换或摘除底层 CAMetalLayer（传 nullptr 表示安全摘除，不破坏已附着渲染器引用）。
  void replace_layer(void* ca_metal_layer, std::uint32_t width_px = 0,
                     std::uint32_t height_px = 0) noexcept;
  void detach_layer() noexcept;

  bool valid() const noexcept;
  bool using_metal() const noexcept;
  bool hdr_edr_active() const noexcept;
  float display_edr_headroom() const noexcept;
  core::PresentRect last_rect() const noexcept;
  std::uint64_t presented() const noexcept;

  core::Status present(const core::VideoToken& token, const core::FrameRef& frame) override;
  bool supports_direct_subtitle_overlay() const noexcept override { return using_metal(); }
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
  std::shared_ptr<Impl> impl_;
};

}  // namespace yacut::platform::ios
