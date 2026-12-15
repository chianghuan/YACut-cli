// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Windows D3D11VA 硬件视频解码后端（封装于 ffmpeg 子树，公开头零 libav / d3d11 依赖）：
// - 通过 ID3D11VideoDevice 实机枚举 GPU 支持的硬件解码 Profile GUID，并交叉校验 FFmpeg
//   对应解码器的 AV_HWDEVICE_TYPE_D3D11VA 能力，绕开微软商店 HEVC / AV1 / VP9 付费扩展；
// - 严格遵守 8-bit 契约：仅输出 NV12（8-bit），遇 10-bit P010 / Alpha 流 / 不支持编码时
//   显式返回 unsupported_format，由上层无感回落通用软解。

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

  bool supports(std::string_view codec) const noexcept;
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
  std::chrono::nanoseconds latency() const noexcept override;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace yacut::ffmpeg
