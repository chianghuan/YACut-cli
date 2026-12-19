// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// FFmpeg 统一硬件视频编码后端（Windows / Linux 桌面与嵌入式复用）：
//
// 探测优先级：
// - Windows：NVENC → QSV → AMF → Media Foundation（MFT）
// - Linux  ：NVENC → VA-API（Intel/AMD）→ V4L2 M2M（树莓派 / RK3588 / 全志 / 嵌入式 SoC）
// - Apple  ：优先使用原生 platform::apple::VideoToolboxVideoEncoder；若直接调用本类则探测 videotoolbox
//
// 约束：
// 1. 本头不包含任何 libav 头文件；仅调用操作系统与 GPU 驱动原生硬件编码器，不含 GPL 软编组件。
// 2. 支持 NV12 / P010（HEVC Main10 / AV1 10-bit）/ BGRA8 / RGBA8 输入，零 libswscale 依赖。
// 3. 若当前机器所有候选硬件编码器均不可用，configure() 返回 unsupported_format 供上层无缝回落软编。

#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/hal/video_encoder.hpp"

namespace yacut::ffmpeg {

inline constexpr std::string_view kFFmpegHwVideoEncoderName = "ffmpeg_hw_video_encoder";

// 返回当前编译平台与运行期 FFmpeg 库中已注册的硬件视频编码器候选列表（按优先级排序）。
std::vector<std::string> probe_hw_video_encoder_candidates(hal::VideoCodec codec);

class FFmpegHwVideoEncoder final : public hal::IVideoEncoder {
 public:
  FFmpegHwVideoEncoder();
  ~FFmpegHwVideoEncoder() override;

  FFmpegHwVideoEncoder(const FFmpegHwVideoEncoder&) = delete;
  FFmpegHwVideoEncoder& operator=(const FFmpegHwVideoEncoder&) = delete;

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
  bool accepts_platform_buffer() const noexcept override;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace yacut::ffmpeg
