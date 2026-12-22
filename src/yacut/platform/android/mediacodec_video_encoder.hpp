// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Android NDK AMediaCodec 硬件视频编码器（minSdk 26+，libmediandk.so）。
//
// 职责边界：
// - 实现 hal::IVideoEncoder：支持 H.264 (video/avc) 与 HEVC (video/hevc)，提供商业许可清洁的
//   Android 原生硬编 MP4 导出通路；
// - 接受 cpu_buffer（nv12 / yuv420p / bgra8 / rgba8），按编码器协商的 COLOR_Format 自动打包输入；
// - 在 configure() 内完成参数集探测（AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG），保证 stream_params()
//   在写容器头前具备完整 SPS/PPS/VPS；
// - 运行期遭遇 AMEDIACODEC_ERROR_RECLAIMED 或致命错误时返回 ErrorCode::session_invalidated；
// - 纯 C++20 头文件，零 <media/NdkMediaCodec.h> 泄漏。

#include <chrono>
#include <cstdint>
#include <memory>
#include <string_view>

#include "yacut/export.hpp"
#include "yacut/hal/video_encoder.hpp"

namespace yacut::platform::android {

inline constexpr std::string_view kMediaCodecEncoderName = "mediacodec";

struct MediaCodecEncoderOptions {
  // 保留配置项：默认优先使用系统默认硬件编码器。
  bool prefer_hardware = true;
};

class YACUT_API MediaCodecVideoEncoder final : public hal::IVideoEncoder {
 public:
  explicit MediaCodecVideoEncoder(MediaCodecEncoderOptions options = {});
  ~MediaCodecVideoEncoder() override;

  MediaCodecVideoEncoder(const MediaCodecVideoEncoder&) = delete;
  MediaCodecVideoEncoder& operator=(const MediaCodecVideoEncoder&) = delete;

  hal::VideoEncoderCapabilities query_capabilities() const noexcept override;
  core::Status configure(const hal::VideoEncoderConfig& config) override;
  core::Status submit_frame(const core::FrameRef& frame,
                            std::chrono::nanoseconds pts) override;
  core::Status submit_frame_ticks(const core::FrameRef& frame, std::int64_t pts_ticks,
                                  std::uint32_t time_base_num,
                                  std::uint32_t time_base_den) override;
  core::Task<core::Expected<hal::EncodedPacket>> retrieve_packet() override;
  core::Status flush() override;
  std::chrono::nanoseconds latency() const noexcept override;
  hal::VideoStreamParams stream_params() const override;
  std::string_view backend_name() const noexcept override;

  // 当前底层 AMediaCodec 编码会话是否已被系统回收/失效。
  bool session_invalidated() const noexcept;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace yacut::platform::android
