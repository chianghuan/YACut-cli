// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 音频编码抽象接口（平台无关 HAL 契约）。
//
// 约束：
// 1. 纯头文件，不包含任何平台 SDK 或 libav 头文件；
// 2. 输入样本固定为交错 float32（frames * channel_count）；
// 3. 流参数（codec / 采样率 / 声道布局 / extradata / 帧时长）经 stream_params() 显式提供给封装器；
// 4. 通过 BackendRegistry（BackendKind::audio_encoder）与 AudioEncoderBackend 暴露平台/软编后端。

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "yacut/core/audio_layout.hpp"
#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/runtime/request.hpp"
#include "yacut/hal/encoded_packet.hpp"
#include "yacut/hal/muxer.hpp"

namespace yacut::hal {

// 音频编码会话配置。
struct AudioEncoderConfig {
  AudioCodec codec = AudioCodec::aac;
  std::uint32_t sample_rate = 48000;
  std::uint32_t channel_count = 2;
  core::ChannelLayout channel_layout{};
  std::uint32_t bitrate = 192000;
};

// 音频编码接口（平台原生编码器或软编后端实现）。
class IAudioEncoder {
 public:
  IAudioEncoder() = default;
  IAudioEncoder(const IAudioEncoder&) = delete;
  IAudioEncoder& operator=(const IAudioEncoder&) = delete;
  virtual ~IAudioEncoder() = default;

  virtual core::Status configure(const AudioEncoderConfig& config,
                                 const core::TokenContext& context = {}) = 0;

  virtual core::Expected<AudioStreamParams> stream_params() const = 0;

  virtual core::Status submit(std::span<const float> interleaved_samples, std::size_t frames,
                              const core::TokenContext& context = {}) = 0;

  virtual core::Expected<EncodedPacket> next_packet(const core::TokenContext& context = {}) = 0;

  virtual core::Status flush(const core::TokenContext& context = {}) = 0;

  virtual core::Status reset(const core::TokenContext& context = {}) noexcept = 0;

  virtual void close() noexcept = 0;

  virtual std::string_view backend_name() const noexcept = 0;
};

// 将任意 IAudioEncoder 包装为 core::Backend，供 BackendRegistry 注册与装配层解耦获取。
class AudioEncoderBackend final : public core::Backend {
 public:
  AudioEncoderBackend(std::string name, std::unique_ptr<IAudioEncoder> encoder)
      : name_(std::move(name)), encoder_(std::move(encoder)) {}

  core::BackendKind kind() const noexcept override { return core::BackendKind::audio_encoder; }
  std::string_view name() const noexcept override { return name_; }

  IAudioEncoder* encoder() noexcept { return encoder_.get(); }
  const IAudioEncoder* encoder() const noexcept { return encoder_.get(); }
  std::unique_ptr<IAudioEncoder> take_encoder() noexcept { return std::move(encoder_); }

 private:
  std::string name_;
  std::unique_ptr<IAudioEncoder> encoder_;
};

}  // namespace yacut::hal
