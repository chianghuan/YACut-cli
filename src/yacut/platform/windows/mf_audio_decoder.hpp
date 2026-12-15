// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Windows 平台原生音频解码器（Windows Media Foundation MFT + 轻量 PCM 直通）：
//
// - 经 BackendRegistry（BackendKind::audio_decoder, name="windows_mf_audio_decoder"）注册；
// - 动态探测系统已安装的音频解码 MFT（AAC / MP3 / FLAC / ALAC / Opus / AC-3 / E-AC-3 / WMA），
//   系统 SKU 未安装对应 MFT 时返回 ErrorCode::unsupported_format，由上层无缝回落至软解后端；
// - PCM（pcm_s16le / pcm_s24le / pcm_s32le / pcm_f32le / pcm_u8）直接零开销转换为平面 float32；
// - 严格保留并回传输出采样率、声道数与 SMPTE/WAVE 声道掩码（AudioDecodedBlock::channel_layout）。

#include <memory>
#include <string_view>

#include "yacut/hal/audio_decoder.hpp"

namespace yacut::platform::windows {

inline constexpr std::string_view kWindowsMfAudioDecoderName = "windows_mf_audio_decoder";

class MfAudioDecoder final : public hal::IAudioDecoder {
 public:
  MfAudioDecoder();
  ~MfAudioDecoder() override;

  MfAudioDecoder(const MfAudioDecoder&) = delete;
  MfAudioDecoder& operator=(const MfAudioDecoder&) = delete;

  hal::AudioDecoderCapabilities query_capabilities() const noexcept override;

  core::Status configure(const hal::AudioDecoderConfig& config) override;

  core::Status submit_packet(const hal::EncodedPacket& packet) override;

  core::Task<core::Expected<hal::AudioDecodedBlock>> retrieve(
      const core::TokenContext& context) override;

  core::Status signal_end_of_stream() override;

  core::Status flush() override;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace yacut::platform::windows
