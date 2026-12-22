// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Android NDK AMediaCodec 硬件视频解码器（minSdk 26+，libmediandk.so）。
//
// 职责边界：
// - 实现 hal::IVideoDecoder：支持 h264 (video/avc)、hevc (video/hevc)、vp9 (video/x-vnd.on2.vp9)、
//   av1 (video/av01)；
// - 自动处理 Annex-B / AVCC/HVCC 码流与 csd-0/csd-1 参数集，解码输出紧凑 NV12 或 YUV420P FrameRef
//   （正确处理 stride / slice-height / crop 裁剪与色彩描述）；
// - 不支持或 configure 失败时干净返回错误，交由 RealClipDecodeSession 自动回落纯 LGPL FFmpeg 软解；
// - 运行期遭遇 AMEDIACODEC_ERROR_RECLAIMED 或启动后致命错误时安全销毁坏会话并返回
//   ErrorCode::session_invalidated，触发 L1 1x 重建 + 软解保底。
// - 纯 C++20 头文件，零 <media/NdkMediaCodec.h> 泄漏。

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

#include "yacut/core/coroutine/task.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/runtime/video_token.hpp"
#include "yacut/export.hpp"
#include "yacut/hal/video_decoder.hpp"

namespace yacut::platform::android {

inline constexpr std::string_view kMediaCodecDecoderName = "mediacodec";

struct MediaCodecDecoderOptions {
  // true：configure 缺少参数集直接失败；false：允许首关键帧带内参数集延迟初始化。
  bool strict_parameter_sets = false;
};

class YACUT_API MediaCodecVideoDecoder final : public hal::IVideoDecoder {
 public:
  explicit MediaCodecVideoDecoder(MediaCodecDecoderOptions options = {});
  ~MediaCodecVideoDecoder() override;

  MediaCodecVideoDecoder(const MediaCodecVideoDecoder&) = delete;
  MediaCodecVideoDecoder& operator=(const MediaCodecVideoDecoder&) = delete;

  hal::DecoderCapabilities query_capabilities() const noexcept override;
  bool supports_codec(std::string_view codec) const noexcept override;
  core::Status configure(const hal::DecoderConfig& config) override;
  core::Status submit_packet(const hal::EncodedPacket& packet) override;
  core::Task<core::Expected<hal::DecodedFrame>> retrieve(const core::VideoToken& token) override;
  core::Status signal_end_of_stream() override;
  core::Status flush() override;
  void set_discard_before_pts(std::optional<std::chrono::nanoseconds> min_pts) noexcept override;
  std::chrono::nanoseconds latency() const noexcept override;

  // 当前底层 AMediaCodec 会话是否已被系统回收/失效（需重新 configure() 重建）。
  bool session_invalidated() const noexcept;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace yacut::platform::android
