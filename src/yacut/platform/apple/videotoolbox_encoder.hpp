// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Apple VideoToolbox 硬件视频编码器（macOS / iOS 共享）。
//
// 约束：
// 1. 实现 hal::IVideoEncoder，本头不包含任何 Apple SDK 头文件。
// 2. 支持 H.264 / HEVC（含 10-bit Main10）/ AV1（M3+ 硬件探测；不支持时返回 unsupported_format
//    供上层无缝回落至 SVT-AV1 软编）。
// 3. submit_frame 接受 hal::GpuTexture（TextureKind::cpu_buffer：nv12 / p010 / bgra8 / rgba8）。
// 4. 在 configure() 内完成参数集探测，确保 stream_params() 在写容器头之前即具备完整 SPS/PPS/VPS。
// 5. retrieve_packet 暂无可输出包返回 ErrorCode::not_ready；flush 排空后返回 ErrorCode::container_eof。

#include <chrono>
#include <memory>
#include <string_view>

#include "yacut/hal/video_encoder.hpp"

namespace yacut::platform::apple {

struct VideoToolboxEncoderOptions {
  // true：macOS 上强制仅使用硬件编码器（无硬件时 configure 返回 unsupported_format）；
  // false：优先硬件编码器（AV1 始终要求硬件，避免回落慢速软件实现）。
  bool require_hardware = false;
};

class VideoToolboxVideoEncoder final : public hal::IVideoEncoder {
 public:
  explicit VideoToolboxVideoEncoder(VideoToolboxEncoderOptions options = {});
  ~VideoToolboxVideoEncoder() override;

  VideoToolboxVideoEncoder(const VideoToolboxVideoEncoder&) = delete;
  VideoToolboxVideoEncoder& operator=(const VideoToolboxVideoEncoder&) = delete;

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
  bool accepts_platform_buffer() const noexcept override { return true; }

  // 当前会话是否实际运行在硬件加速编码器上（仅 configure 成功后有效）。
  bool using_hardware_encoder() const noexcept;

  // 当前底层 VideoToolbox 编码会话是否已被系统回收/失效（需重新 configure() 原地重建）。
  bool session_invalidated() const noexcept;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace yacut::platform::apple
