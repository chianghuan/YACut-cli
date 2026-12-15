// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Apple AudioToolbox 平台原生音频编码器（macOS / iOS 共享）：
//
// 约束：
// 1. 实现 hal::IAudioEncoder，本头不包含任何 Apple SDK 头文件（PIMPL 隔离）；
// 2. 输入固定为交错 float32（SMPTE/WAVE 位掩码声道顺序），自动设置输入/输出 AudioChannelLayout；
// 3. 支持 AAC（提取 raw AudioSpecificConfig 至 stream_params().extradata）、FLAC、ALAC 与 Opus；
// 4. 若系统不支持某配置（如部分系统版本上的 Opus），返回 ErrorCode::audio_encode_config_unsupported。

#include <cstddef>
#include <memory>
#include <span>
#include <string_view>

#include "yacut/core/error.hpp"
#include "yacut/core/runtime/request.hpp"
#include "yacut/core/trace/trace.hpp"
#include "yacut/hal/audio_encoder.hpp"
#include "yacut/platform/apple/apple_backends.hpp"

namespace yacut::platform::apple {

struct AudioToolboxAudioEncoderOptions {
  core::TokenTracer tracer;
};

class AudioToolboxAudioEncoder final : public hal::IAudioEncoder {
 public:
  explicit AudioToolboxAudioEncoder(AudioToolboxAudioEncoderOptions options = {});
  ~AudioToolboxAudioEncoder() override;

  AudioToolboxAudioEncoder(const AudioToolboxAudioEncoder&) = delete;
  AudioToolboxAudioEncoder& operator=(const AudioToolboxAudioEncoder&) = delete;

  core::Status configure(const hal::AudioEncoderConfig& config,
                         const core::TokenContext& context = {}) override;

  core::Expected<hal::AudioStreamParams> stream_params() const override;

  core::Status submit(std::span<const float> interleaved_samples, std::size_t frames,
                      const core::TokenContext& context = {}) override;

  core::Expected<hal::EncodedPacket> next_packet(const core::TokenContext& context = {}) override;

  core::Status flush(const core::TokenContext& context = {}) override;

  core::Status reset(const core::TokenContext& context = {}) noexcept override;

  void close() noexcept override;

  std::string_view backend_name() const noexcept override {
    return kAudioToolboxAudioEncoderName;
  }

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace yacut::platform::apple
