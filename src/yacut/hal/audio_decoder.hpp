// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 音频解码抽象接口（平台无关 HAL 契约）。
//
// 约束：
// 1. 纯头文件，不包含任何平台 SDK 或 libav 头文件；
// 2. 解码输出统一为平面 float32（第 c 声道从偏移 c * frame_count 开始），并附带声道布局；
// 3. 实例跨帧复用：flush() 清空内部状态与在途队列，无需重建会话；
// 4. 通过 BackendRegistry（BackendKind::audio_decoder）与 AudioDecoderBackend 暴露平台/软解后端。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "yacut/core/audio_layout.hpp"
#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/coroutine/task.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/runtime/frame_ref.hpp"
#include "yacut/core/runtime/request.hpp"
#include "yacut/hal/encoded_packet.hpp"

namespace yacut::hal {

// 音频解码后端能力描述。
struct AudioDecoderCapabilities {
  std::string_view name;
  bool hardware_or_platform = false;
};

// 音频解码会话配置。
// parameter_sets 由调用方持有；configure 返回前后端须完成拷贝，之后调用方可释放。
struct AudioDecoderConfig {
  std::string codec;  // e.g. "aac", "mp3", "flac", "opus", "vorbis", "alac", "ac3", "eac3", "pcm_s16le", "pcm_f32le"
  std::uint32_t sample_rate = 0;
  std::uint32_t channel_count = 0;
  core::ChannelLayout channel_layout{};
  std::uint32_t bit_rate = 0;
  std::uint32_t block_align = 0;
  std::uint32_t bits_per_coded_sample = 0;
  std::vector<std::span<const std::uint8_t>> parameter_sets;
  std::int32_t initial_padding = 0;
  std::int32_t trailing_padding = 0;
  std::int32_t seek_preroll = 0;
};

// 解码产出的一块平面 float32 音频：第 c 声道从第 c * frame_count 个样本开始。
struct AudioDecodedBlock {
  core::FrameRef samples;
  std::uint32_t sample_rate = 0;
  std::uint32_t channel_count = 0;
  core::ChannelLayout channel_layout{};
  std::size_t frame_count = 0;
  std::chrono::nanoseconds pts{0};
};

// 音频解码接口（平台原生解码器或软解后端实现）。
class IAudioDecoder {
 public:
  IAudioDecoder() = default;
  IAudioDecoder(const IAudioDecoder&) = delete;
  IAudioDecoder& operator=(const IAudioDecoder&) = delete;
  virtual ~IAudioDecoder() = default;

  virtual AudioDecoderCapabilities query_capabilities() const noexcept { return {}; }

  virtual core::Status configure(const AudioDecoderConfig& config) = 0;

  virtual core::Status submit_packet(const EncodedPacket& packet) = 0;

  virtual core::Task<core::Expected<AudioDecodedBlock>> retrieve(
      const core::TokenContext& context) = 0;

  virtual core::Status signal_end_of_stream() { return {}; }

  virtual core::Status flush() = 0;
};

// 将任意 IAudioDecoder 包装为 core::Backend，供 BackendRegistry 注册与装配层解耦获取。
class AudioDecoderBackend final : public core::Backend {
 public:
  AudioDecoderBackend(std::string name, std::unique_ptr<IAudioDecoder> decoder)
      : name_(std::move(name)), decoder_(std::move(decoder)) {}

  core::BackendKind kind() const noexcept override { return core::BackendKind::audio_decoder; }
  std::string_view name() const noexcept override { return name_; }

  IAudioDecoder* decoder() noexcept { return decoder_.get(); }
  const IAudioDecoder* decoder() const noexcept { return decoder_.get(); }
  std::unique_ptr<IAudioDecoder> take_decoder() noexcept { return std::move(decoder_); }

 private:
  std::string name_;
  std::unique_ptr<IAudioDecoder> decoder_;
};

}  // namespace yacut::hal
