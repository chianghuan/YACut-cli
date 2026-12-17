// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Windows D3D11VA 硬件视频解码后端（封装于 ffmpeg 子树，公开头零 libav / d3d11 依赖）：
// - 通过 ID3D11VideoDevice 实机枚举 GPU 支持的 8-bit 与 10-bit 硬件解码 Profile GUID，
//   并交叉校验 FFmpeg 对应解码器的 AV_HWDEVICE_TYPE_D3D11VA 能力，绕开微软商店付费扩展；
// - 支持 8-bit NV12 与 10-bit P010（HEVC Main10 / VP9 Profile 2 / AV1 10-bit HDR）输出；
//   遇 12-bit / 4:2:2 / 4:4:4 / Alpha / 不支持编码时显式返回 unsupported_format，无感回落软解。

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

inline constexpr std::string_view kD3D11VAVideoDecoderName = "windows_d3d11va_video_decoder";

struct D3D11VACapabilityReport {
  bool available = false;
  std::vector<std::string> supported_codecs;
  std::vector<std::string> supported_10bit_codecs;

  bool supports(std::string_view codec) const noexcept;
  bool supports_10bit(std::string_view codec) const noexcept;
};

// 进程级缓存的运行期 D3D11VA 硬件能力查询（非 Windows 平台恒返回 available=false）。
const D3D11VACapabilityReport& probe_d3d11va_capabilities();

struct D3D11VADecoderOptions {
  core::TokenTracer tracer;
};

class FFmpegD3D11VAVideoDecoder final : public hal::IVideoDecoder {
 public:
  explicit FFmpegD3D11VAVideoDecoder(D3D11VADecoderOptions options = {});
  ~FFmpegD3D11VAVideoDecoder() override;

  FFmpegD3D11VAVideoDecoder(const FFmpegD3D11VAVideoDecoder&) = delete;
  FFmpegD3D11VAVideoDecoder& operator=(const FFmpegD3D11VAVideoDecoder&) = delete;

  hal::DecoderCapabilities query_capabilities() const noexcept override;
  bool supports_codec(std::string_view codec) const noexcept override;
  core::Status configure(const hal::DecoderConfig& config) override;
  core::Status submit_packet(const hal::EncodedPacket& packet) override;
  core::Task<core::Expected<hal::DecodedFrame>> retrieve(const core::VideoToken& token) override;
  core::Status signal_end_of_stream() override;
  core::Status flush() override;
  void set_discard_before_pts(std::optional<std::chrono::nanoseconds> min_pts) noexcept override;
  void set_defer_export_flush(bool defer) noexcept override;
  void commit_pending_exports() noexcept override;
  std::chrono::nanoseconds latency() const noexcept override;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace yacut::ffmpeg
