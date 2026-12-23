// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// HarmonyOS (OHOS) AVCodec Kit 硬件视频解码器（API 12+，libnative_media_vdec.so）。
//
// 职责边界：
// - 实现 hal::IVideoDecoder：支持 H.264 (video/avc) 与 HEVC (video/hevc，含 8-bit / 10-bit)；
// - 自动处理 Annex-B / AVCC / HVCC 码流与参数集（SPS/PPS/VPS），输出紧凑 NV12 / YUV420P / P010
//   FrameRef（正确处理 stride / slice-height 与色彩空间元数据）；
// - 不支持或 configure 失败时干净返回错误，交由 RealClipDecodeSession 自动回落纯 LGPL FFmpeg 软解；
// - 运行期遭遇硬件资源回收或致命错误时安全销毁坏会话并返回 ErrorCode::session_invalidated；
// - 纯 C++20 头文件，零 <multimedia/player_framework/*.h> 泄漏。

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

namespace yacut::platform::ohos {

inline constexpr std::string_view kOhosVideoDecoderName = "ohos_avcodec";

struct OhosVideoDecoderOptions {
  // true：configure 缺少参数集直接失败；false：允许首关键帧带内参数集延迟初始化。
  bool strict_parameter_sets = false;
};

class YACUT_API OhosVideoDecoder final : public hal::IVideoDecoder {
 public:
  explicit OhosVideoDecoder(OhosVideoDecoderOptions options = {});
  ~OhosVideoDecoder() override;

  OhosVideoDecoder(const OhosVideoDecoder&) = delete;
  OhosVideoDecoder& operator=(const OhosVideoDecoder&) = delete;

  hal::DecoderCapabilities query_capabilities() const noexcept override;
  bool supports_codec(std::string_view codec) const noexcept override;
  core::Status configure(const hal::DecoderConfig& config) override;
  core::Status submit_packet(const hal::EncodedPacket& packet) override;
  core::Task<core::Expected<hal::DecodedFrame>> retrieve(const core::VideoToken& token) override;
  core::Status signal_end_of_stream() override;
  core::Status flush() override;
  void set_discard_before_pts(std::optional<std::chrono::nanoseconds> min_pts) noexcept override;
  std::chrono::nanoseconds latency() const noexcept override;

  // 当前底层 OH_AVCodec 会话是否已被系统回收/失效（需重新 configure() 重建）。
  bool session_invalidated() const noexcept;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace yacut::platform::ohos
