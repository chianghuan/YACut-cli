// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 平台输出面（design D2/D3）。
//
// 合成始终按草稿画布尺寸出图，渲染器（离屏 GPU 或 CPU 兜底）由编辑器统一拥有，
// 输出面只负责末端消费：
// - 支持零回读直通的 Surface 通过 attach_renderer() 共享编辑器 GPU 上下文做 GPU-to-GPU 上屏；
// - 不支持直通的 Surface 返回 false，由上游自动回读为 cpu_buffer 后调用 present()。
// 本头不包含任何平台头：桌面窗口、移动端原生视口等具体实现分别位于平台层。

#include <cstdint>
#include <memory>

#include "yacut/core/present_geometry.hpp"
#include "yacut/core/runtime/frame_output.hpp"
#include "yacut/hal/renderer.hpp"

namespace yacut::hal {

// 视口尺寸（设备像素）。与画布尺寸无关，可随窗口尺寸变化。
struct SurfaceInfo {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
};

class VideoSurface : public core::IFramePresenter {
 public:
  ~VideoSurface() override = default;

  // 当前视口尺寸。
  virtual SurfaceInfo info() const = 0;

  // 视口画幅填充模式（默认 core::FillMode::aspect_fit）；具体平台 Surface 可覆写以支持实时切换。
  virtual void set_fill_mode(core::FillMode /*mode*/) noexcept {}
  virtual core::FillMode fill_mode() const noexcept { return core::FillMode::aspect_fit; }

  // 当前显示输出面的目标色彩空间（供编辑器色彩管理后端烘焙对应的预览 ODT 3D LUT）。
  // 默认 BT.709 / SDR / Full Range 8-bit；HDR / 广色域窗口（如 macOS P3 / Windows HDR10）覆写。
  virtual ColorInfo display_color_space() const noexcept {
    return ColorInfo{ColorPrimaries::bt709, TransferFunction::sdr, MatrixCoefficients::identity,
                     ColorRange::full, BitDepth::bit8};
  }

  // 可选实时预览 ODT / Look 3D LUT（如 ACES 2.0 Display View 或全局 .cube LUT）。
  // 传 nullptr 表示清除 ODT LUT，退回内置解析色域/OETF 路径。
  // 仅作用于视频帧（不作用于 UI 叠加层），且在操作系统 ICC display_lut 之前级联。
  virtual void set_output_color_lut(
      std::shared_ptr<const core::BakedColorLut3D> /*lut*/) noexcept {}  // NOLINT(performance-unnecessary-value-param)

  // 尝试绑定编辑器持有的共享渲染器（用于零回读 GPU-to-GPU 直通上屏）。
  // 返回 true 表示本 Surface 接管直通上屏并强持有该 shared_ptr 直至 detach_renderer()；
  // 返回 false 表示不支持直通，上游自动回读为 cpu_buffer 后喂给 present()。
  // NOLINTNEXTLINE(performance-unnecessary-value-param) — overrides take ownership by value
  virtual bool attach_renderer(std::shared_ptr<hal::IRenderer> /*renderer*/) {
    return false;
  }

  // 是否支持零回读 GPU 直通上屏时同步叠合 Post-ODT 字幕（默认 false，由上游回读兜底）。
  virtual bool supports_direct_subtitle_overlay() const noexcept { return false; }

  // 带可选 Post-ODT 字幕叠层的呈现入口；不支持直通字幕的 Surface 默认转发至 present()。
  virtual core::Status present_with_subtitle(const core::VideoToken& token,
                                             const core::FrameRef& frame,
                                             const SubtitleOverlayDesc* /*subtitle_overlay*/) {
    return present(token, frame);
  }

  // 解绑渲染器：清窗口末帧缓存、拆 SwapChain/Surface 并在锁外释放 renderer 强引用（幂等）。
  virtual void detach_renderer() noexcept {}
};

}  // namespace yacut::hal
