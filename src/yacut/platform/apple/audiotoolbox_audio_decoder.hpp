// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Apple AudioToolbox 平台原生音频解码器（macOS / iOS 共享）：
//
// 约束：
// 1. 实现 hal::IAudioDecoder，本头不包含任何 Apple SDK 头文件（PIMPL 隔离）；
// 2. 支持 AAC / MP3 / FLAC / ALAC / Opus / AC-3 / E-AC-3（走 AudioConverter）以及
//    pcm_u8 / pcm_s16le / pcm_s24le / pcm_s32le / pcm_f32le（直转平面 float32）；
// 3. 统一输出平面 float32（第 c 声道从 c * frame_count 开始），声道按 SMPTE/WAVE 位掩码低位到高位排列；
// 4. 遇不支持编解码器（如 Vorbis / DTS / WMA）返回 ErrorCode::unsupported_format，由上层无缝回落 FFmpeg。

#include <memory>

#include "yacut/core/coroutine/task.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/runtime/request.hpp"
#include "yacut/core/trace/trace.hpp"
#include "yacut/hal/audio_decoder.hpp"
#include "yacut/platform/apple/apple_backends.hpp"

namespace yacut::platform::apple {

struct AudioToolboxAudioDecoderOptions {
  core::TokenTracer tracer;
};

class AudioToolboxAudioDecoder final : public hal::IAudioDecoder {
 public:
  explicit AudioToolboxAudioDecoder(AudioToolboxAudioDecoderOptions options = {});
  ~AudioToolboxAudioDecoder() override;

  AudioToolboxAudioDecoder(const AudioToolboxAudioDecoder&) = delete;
  AudioToolboxAudioDecoder& operator=(const AudioToolboxAudioDecoder&) = delete;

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

}  // namespace yacut::platform::apple
