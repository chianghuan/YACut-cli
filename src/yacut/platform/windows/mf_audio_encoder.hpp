// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Windows 平台原生音频编码器（Windows Media Foundation MFT）：
//
// - 经 BackendRegistry（BackendKind::audio_encoder, name="windows_mf_audio_encoder"）注册；
// - 动态探测系统音频编码 MFT，支持 AAC-LC（44.1/48kHz, 1/2/6ch，自动提取裸 AudioSpecificConfig）
//   与 FLAC（若系统安装 Windows FLAC 编码 MFT）；
// - 对系统不支持的编码格式或采样率/声道配置返回 ErrorCode::audio_encode_config_unsupported，
//   由上层无缝回落至 FFmpeg 软编后端。

#include <memory>
#include <string_view>

#include "yacut/hal/audio_encoder.hpp"

namespace yacut::platform::windows {

inline constexpr std::string_view kWindowsMfAudioEncoderName = "windows_mf_audio_encoder";

class MfAudioEncoder final : public hal::IAudioEncoder {
 public:
  MfAudioEncoder();
  ~MfAudioEncoder() override;

  MfAudioEncoder(const MfAudioEncoder&) = delete;
  MfAudioEncoder& operator=(const MfAudioEncoder&) = delete;

  core::Status configure(const hal::AudioEncoderConfig& config,
                         const core::TokenContext& context = {}) override;

  core::Expected<hal::AudioStreamParams> stream_params() const override;

  core::Status submit(std::span<const float> interleaved_samples, std::size_t frames,
                      const core::TokenContext& context = {}) override;

  core::Expected<hal::EncodedPacket> next_packet(const core::TokenContext& context = {}) override;

  core::Status flush(const core::TokenContext& context = {}) override;

  core::Status reset(const core::TokenContext& context = {}) noexcept override;

  void close() noexcept override;

  std::string_view backend_name() const noexcept override;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace yacut::platform::windows
