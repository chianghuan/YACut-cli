// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Linux 统一硬件视频解码后端（封装于 ffmpeg 子树，公开头零 libav 依赖）：
// - 运行期按优先级探测：NVDEC（CUDA）→ VA-API（Intel/AMD）→ V4L2 M2M（树莓派 / RK3588 / 嵌入式 SoC）；
// - 支持 H.264 / HEVC（8/10-bit）/ AV1（8/10-bit）/ VP9（8/10-bit）/ VP8 / MJPEG / MPEG-4 /
//   MPEG-2 / VC-1 / WMV3，输出 8-bit NV12 或 10-bit P010；
// - 遇不支持格式或设备无硬解时返回 unsupported_format，由上层无感回落软解。

#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/core/coroutine/task.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/runtime/video_token.hpp"
#include "yacut/core/trace/trace.hpp"
#include "yacut/hal/video_decoder.hpp"

namespace yacut::ffmpeg {

inline constexpr std::string_view kLinuxHwVideoDecoderName = "linux_hw_video_decoder";

struct LinuxHwDecoderCapabilityReport {
  bool available = false;
  std::string preferred_device;  // "cuda" / "vaapi" / "v4l2m2m" / ""
  std::vector<std::string> supported_codecs;
  std::vector<std::string> supported_10bit_codecs;

  bool supports(std::string_view codec) const noexcept;
  bool supports_10bit(std::string_view codec) const noexcept;
};

// 进程级缓存的运行期 Linux 硬件解码能力查询（非 Linux 平台恒返回 available=false）。
const LinuxHwDecoderCapabilityReport& probe_linux_hw_decoder_capabilities();

struct LinuxHwDecoderOptions {
  core::TokenTracer tracer;
};

class FFmpegLinuxHwVideoDecoder final : public hal::IVideoDecoder {
 public:
  explicit FFmpegLinuxHwVideoDecoder(LinuxHwDecoderOptions options = {});
  ~FFmpegLinuxHwVideoDecoder() override;

  FFmpegLinuxHwVideoDecoder(const FFmpegLinuxHwVideoDecoder&) = delete;
  FFmpegLinuxHwVideoDecoder& operator=(const FFmpegLinuxHwVideoDecoder&) = delete;

  hal::DecoderCapabilities query_capabilities() const noexcept override;
  bool supports_codec(std::string_view codec) const noexcept override;
  core::Status configure(const hal::DecoderConfig& config) override;
  core::Status submit_packet(const hal::EncodedPacket& packet) override;
  core::Task<core::Expected<hal::DecodedFrame>> retrieve(const core::VideoToken& token) override;
  core::Status signal_end_of_stream() override;
  core::Status flush() override;
  std::chrono::nanoseconds latency() const noexcept override;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace yacut::ffmpeg
