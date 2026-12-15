// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// FFmpeg 多格式音频编码后端（实现 hal::IAudioEncoder）。
//
// 支持 AAC-LC / FLAC / Opus / ALAC / PCM(s16le, f32le) / MP3（若编解码库可用），
// 保留精确声道布局，并在边界自动将交错 float32 转换为编码器原生样本格式。
// libav 类型与头文件只出现在实现文件。

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

#include "yacut/core/audio_layout.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/runtime/request.hpp"
#include "yacut/core/trace/trace.hpp"
#include "yacut/ffmpeg/encoded_packet.hpp"
#include "yacut/ffmpeg/sample_converter.hpp"
#include "yacut/hal/audio_encoder.hpp"
#include "yacut/hal/muxer.hpp"

namespace yacut::ffmpeg {

// 向后兼容配置：默认仍为 48kHz 立体声 192kbps AAC-LC 交错 float32 输入。
struct AudioEncoderConfig {
  hal::AudioCodec codec = hal::AudioCodec::aac;
  std::uint32_t sample_rate = 48000;
  std::uint32_t channel_count = 2;
  core::ChannelLayout channel_layout{};
  std::uint32_t bitrate = 192000;
  SampleFormat input_format = SampleFormat::f32_interleaved;
};

struct AudioEncoderOptions {
  core::TokenTracer tracer;
};

class AudioEncoder final : public hal::IAudioEncoder {
 public:
  explicit AudioEncoder(AudioEncoderOptions options = {});
  ~AudioEncoder() override;

  AudioEncoder(const AudioEncoder&) = delete;
  AudioEncoder& operator=(const AudioEncoder&) = delete;

  // HAL 接口配置入口：输入固定为交错 float32。
  core::Status configure(const hal::AudioEncoderConfig& config,
                         const core::TokenContext& context = {}) override;

  // 重复 configure 会丢弃上一段编码状态；输入只接受交错 float32。
  core::Status configure(const AudioEncoderConfig& config,
                         const core::TokenContext& context = {});

  // 返回的 extradata 视图由编码器持有，configure/reset/close 前保持有效。
  core::Expected<hal::AudioStreamParams> stream_params() const override;

  // frames 是每声道样本数；samples 至少包含 frames * channel_count 个交错样本。
  // 时间戳由内部已提交样本数推导，调用方不能指定 pts。
  core::Status submit(std::span<const float> samples, std::size_t frames,
                      const core::TokenContext& context = {}) override;

  // 暂无可输出包返回 not_ready；flush 后全部取完返回 container_eof。
  core::Expected<EncodedPacket> next_packet(const core::TokenContext& context = {}) override;

  // 冲完编码器尾帧；flush 后不再接受新样本。
  core::Status flush(const core::TokenContext& context = {}) override;

  // 保留配置并重建编码会话，清空未取包与样本计数。
  core::Status reset(const core::TokenContext& context = {}) noexcept override;

  void close() noexcept override;

  std::string_view backend_name() const noexcept override;

#if defined(YACUT_AUDIO_ENCODER_TESTING)
  // 仅单元测试：破坏已打开上下文的声道布局，驱动真实 FFmpeg 提交失败。
  void corrupt_context_for_test() noexcept;
#endif

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace yacut::ffmpeg
