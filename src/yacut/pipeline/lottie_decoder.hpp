// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 跨平台 Lottie 矢量动画解码器（基于 MIT ThorVG v1.0.0 静态源码内置，全端零系统依赖）：
// - probe_lottie_file()：微秒级扩展名/JSON 头过滤后校验有效 Lottie 动画，返回尺寸/帧率/时长；
// - LottieAnimationDecoder：按时间戳 source_ts 矢量光栅化任意帧为带直通 Alpha 的 BGRA8 帧，
//   无缝接入 RealClipDecodeSession，支持时间轴播放、随机 Seek、倍速、倒放、转场与透明导出；
// - LottieImageDecoder：实现 hal::IImageDecoder 契约，支持静态图轨/缩略图首帧光栅化。

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

#include "yacut/core/error.hpp"
#include "yacut/core/runtime/frame_ref.hpp"
#include "yacut/hal/image_decoder.hpp"

namespace yacut::pipeline {

inline constexpr std::string_view kLottieImageDecoderName = "thorvg_lottie_image_decoder";
inline constexpr std::string_view kLottieClipBackendName = "thorvg_lottie_decoder";

struct LottieProbeInfo {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  double fps = 30.0;
  float total_frames = 0.0F;
  std::chrono::nanoseconds duration{0};
  std::uint64_t file_size_bytes = 0;
};

// 快速探测本地文件是否为有效 Lottie JSON 动画（普通 JSON 草稿会快速拒绝）。
std::optional<LottieProbeInfo> probe_lottie_file(std::string_view path);

// 面向时间轴视频轨的 Lottie 逐帧矢量光栅化会话（线程安全，内置帧缓冲池）。
class LottieAnimationDecoder {
 public:
  LottieAnimationDecoder();
  ~LottieAnimationDecoder();

  LottieAnimationDecoder(const LottieAnimationDecoder&) = delete;
  LottieAnimationDecoder& operator=(const LottieAnimationDecoder&) = delete;

  core::Status open(std::string_view path, std::uint32_t max_dimension = 4096U);
  void close() noexcept;

  bool opened() const noexcept;
  std::uint32_t width() const noexcept;
  std::uint32_t height() const noexcept;
  double fps() const noexcept;
  float total_frames() const noexcept;
  std::chrono::nanoseconds duration() const noexcept;

  // 按源时间戳光栅化单帧 BGRA8（TransferFunction::srgb, AlphaMode::straight）；
  // 超出动画总时长时默认钳位至末帧，负时间戳钳位至第 0 帧。
  core::Expected<core::FrameRef> render_at(std::chrono::nanoseconds source_ts);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// 静态图片接口适配：支持将 Lottie 文件作为静态贴纸/缩略图读取首帧。
class LottieImageDecoder final : public hal::IImageDecoder {
 public:
  LottieImageDecoder() = default;
  ~LottieImageDecoder() override = default;

  std::string_view name() const noexcept override { return kLottieImageDecoderName; }

  core::Expected<hal::DecodedImage> decode_file(
      std::string_view path, const hal::ImageDecodeOptions& options = {}) override;
};

}  // namespace yacut::pipeline
