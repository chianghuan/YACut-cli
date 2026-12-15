// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <string>
#include <vector>

#include "yacut/core/audio_layout.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/runtime/request.hpp"
#include "yacut/ffmpeg/audio_encoder.hpp"
#include "yacut/ffmpeg/media_stream_reader.hpp"
#include "yacut/ffmpeg/soft_audio_decoder.hpp"
#include "yacut/hal/audio_decoder.hpp"
#include "support/test_framework.hpp"

namespace {

using yacut::core::ErrorCode;
using yacut::core::TokenContext;
using yacut::ffmpeg::EncodedPacket;
using yacut::ffmpeg::FFmpegSoftAudioDecoder;
using yacut::ffmpeg::MediaStreamReader;
using yacut::ffmpeg::PcmBlock;
using yacut::ffmpeg::SoftAudioDecoderConfig;
using yacut::ffmpeg::StreamInfo;
using yacut::ffmpeg::StreamKind;

const char* require_media() {
  const char* path = std::getenv("YACUT_TEST_MEDIA");
  if (path == nullptr || *path == '\0') {
    std::fprintf(stderr, "    skipped: YACUT_TEST_MEDIA not set\n");
    return nullptr;
  }
  return path;
}

SoftAudioDecoderConfig make_config(const StreamInfo& info) {
  SoftAudioDecoderConfig config;
  config.codec = info.audio.codec_name;
  for (const auto& set : info.audio.parameter_sets) {
    config.parameter_sets.push_back(set);
  }
  return config;
}

EncodedPacket make_packet(std::span<const std::uint8_t> data, StreamKind kind,
                          std::chrono::nanoseconds pts) {
  EncodedPacket packet;
  packet.data = data;
  packet.kind = kind;
  packet.pts = pts;
  packet.dts = pts;
  return packet;
}

}  // namespace

TEST(SoftAudioDecoder, ConfigureRejectsEmptyOrUnknownCodec) {
  FFmpegSoftAudioDecoder decoder;
  yacut::hal::IAudioDecoder& iface = decoder;
  EXPECT_EQ(iface.query_capabilities().name, std::string_view("ffmpeg_soft_audio_decoder"));
  EXPECT_FALSE(iface.query_capabilities().hardware_or_platform);

  EXPECT_EQ(decoder.configure(SoftAudioDecoderConfig{}).error(), ErrorCode::invalid_argument);

  SoftAudioDecoderConfig unknown;
  unknown.codec = "nonexistent_codec_xyz";
  EXPECT_EQ(decoder.configure(unknown).error(), ErrorCode::unsupported_format);

  // 非音频编码器名必须被拒绝。
  SoftAudioDecoderConfig video_codec;
  video_codec.codec = "h264";
  EXPECT_EQ(decoder.configure(video_codec).error(), ErrorCode::unsupported_format);

  SoftAudioDecoderConfig mp3;
  mp3.codec = "mp3";
  EXPECT_TRUE(decoder.configure(mp3).ok());

  SoftAudioDecoderConfig aac;
  aac.codec = "aac";
  EXPECT_TRUE(decoder.configure(aac).ok());

  SoftAudioDecoderConfig flac;
  flac.codec = "flac";
  EXPECT_TRUE(decoder.configure(flac).ok());

  SoftAudioDecoderConfig opus;
  opus.codec = "opus";
  EXPECT_TRUE(decoder.configure(opus).ok());

  SoftAudioDecoderConfig pcm;
  pcm.codec = "pcm_s16le";
  pcm.sample_rate = 48000;
  pcm.channel_count = 2;
  EXPECT_TRUE(decoder.configure(pcm).ok());
}

TEST(SoftAudioDecoder, SubmitRequiresConfigureAndAudioPackets) {
  FFmpegSoftAudioDecoder decoder;
  std::vector<std::uint8_t> sample{0xFF, 0xFB, 0x90, 0x64};
  EXPECT_EQ(decoder.submit_packet(make_packet(sample, StreamKind::audio,
                                              std::chrono::milliseconds(0)))
                .error(),
            ErrorCode::not_ready);

  SoftAudioDecoderConfig config;
  config.codec = "mp3";
  ASSERT_TRUE(decoder.configure(config).ok());

  EXPECT_EQ(decoder.submit_packet(make_packet({}, StreamKind::audio,
                                              std::chrono::milliseconds(0)))
                .error(),
            ErrorCode::invalid_argument);
  EXPECT_EQ(decoder.submit_packet(make_packet(sample, StreamKind::video,
                                              std::chrono::milliseconds(0)))
                .error(),
            ErrorCode::invalid_argument);

  // 未提交任何包时没有可输出数据，也不得阻塞。
  auto block = yacut::core::sync_wait(decoder.retrieve(TokenContext{}));
  EXPECT_EQ(block.error(), ErrorCode::not_ready);
}

TEST(SoftAudioDecoder, FlushDropsQueuedPackets) {
  FFmpegSoftAudioDecoder decoder;
  SoftAudioDecoderConfig config;
  config.codec = "mp3";
  ASSERT_TRUE(decoder.configure(config).ok());

  const std::vector<std::uint8_t> sample{0xFF, 0xFB, 0x90, 0x64};
  ASSERT_TRUE(decoder.submit_packet(make_packet(sample, StreamKind::audio,
                                                std::chrono::milliseconds(0)))
                  .ok());
  ASSERT_TRUE(decoder.flush().ok());

  auto block = yacut::core::sync_wait(decoder.retrieve(TokenContext{}));
  EXPECT_EQ(block.error(), ErrorCode::not_ready);
}

TEST(SoftAudioDecoder, DecodesContainerAudioToPlanarF32) {
  const char* path = require_media();
  if (path == nullptr) {
    return;
  }

  MediaStreamReader reader;
  const auto opened = reader.open(path);
  ASSERT_TRUE(opened.has_value());

  const StreamInfo* audio_info = nullptr;
  for (const StreamInfo& stream : opened.value().streams) {
    if (stream.kind == StreamKind::audio) {
      audio_info = &stream;
      break;
    }
  }
  if (audio_info == nullptr) {
    std::fprintf(stderr, "    note: media has no audio stream, decode check skipped\n");
    return;
  }
  if (audio_info->audio.codec_name != "mp3" && audio_info->audio.codec_name != "aac") {
    std::fprintf(stderr, "    note: media audio codec %s not covered, check skipped\n",
                 audio_info->audio.codec_name.c_str());
    return;
  }

  FFmpegSoftAudioDecoder decoder;
  ASSERT_TRUE(decoder.configure(make_config(*audio_info)).ok());

  constexpr std::size_t kPacketLimit = 60;
  std::vector<PcmBlock> blocks;
  std::vector<EncodedPacket> submitted;
  for (std::size_t i = 0; i < kPacketLimit; ++i) {
    auto next = yacut::core::sync_wait(reader.next_packet(StreamKind::audio));
    if (!next) {
      break;
    }
    EncodedPacket packet = std::move(next).value();
    submitted.push_back(packet);
    ASSERT_TRUE(decoder.submit_packet(packet).ok());
    for (;;) {
      auto decoded = yacut::core::sync_wait(decoder.retrieve(TokenContext{}));
      if (!decoded) {
        break;
      }
      blocks.push_back(std::move(decoded).value());
    }
  }

  ASSERT_FALSE(blocks.empty());
  EXPECT_EQ(blocks.front().sample_rate, audio_info->audio.sample_rate);
  EXPECT_EQ(blocks.front().channel_count, audio_info->audio.channel_count);

  std::size_t total_frames = 0;
  for (std::size_t i = 0; i < blocks.size(); ++i) {
    EXPECT_TRUE(blocks[i].samples.valid());
    EXPECT_TRUE(blocks[i].frame_count > 0);
    EXPECT_TRUE(blocks[i].samples.size() >=
                static_cast<std::size_t>(blocks[i].channel_count) * blocks[i].frame_count *
                    sizeof(float));
    total_frames += blocks[i].frame_count;
    if (i > 0) {
      // 解码输出的呈现时间不得回退。
      EXPECT_TRUE(blocks[i].pts >= blocks[i - 1].pts);
    }
    // 样本应落在 float PCM 的合理范围内，防止把错误格式当成平面 f32。
    const float* samples = blocks[i].samples.as<float>();
    const std::size_t count =
        static_cast<std::size_t>(blocks[i].channel_count) * blocks[i].frame_count;
    bool in_range = true;
    for (std::size_t s = 0; s < count; ++s) {
      if (!std::isfinite(samples[s]) || std::fabs(samples[s]) > 4.0F) {
        in_range = false;
        break;
      }
    }
    EXPECT_TRUE(in_range);
  }

  // 解码样本总时长应与时间戳跨度加末块时长一致：允许两帧的编码器延迟误差。
  const auto span = blocks.back().pts - blocks.front().pts;
  const double span_frames =
      static_cast<double>(span.count()) * blocks.front().sample_rate / 1'000'000'000.0;
  const double expected_frames = span_frames + static_cast<double>(blocks.back().frame_count);
  const double tolerance = 2.0 * static_cast<double>(blocks.front().frame_count);
  EXPECT_NEAR(static_cast<double>(total_frames), expected_frames, tolerance);
}

TEST(SoftAudioDecoder, DecodesRawPcmS16LeAndF32LeToPlanarF32WithChannelLayout) {
  // 1. PCM s16le 立体声 -> 自动经 Swr 转为平面 float32。
  {
    constexpr std::uint32_t kRate = 48000;
    constexpr std::size_t kFrames = 256;
    std::vector<std::int16_t> pcm_s16(kFrames * 2);
    for (std::size_t i = 0; i < kFrames; ++i) {
      pcm_s16[i * 2] = 16384;      // +0.5
      pcm_s16[i * 2 + 1] = -8192;  // -0.25
    }

    SoftAudioDecoderConfig cfg;
    cfg.codec = "pcm_s16le";
    cfg.sample_rate = kRate;
    cfg.channel_count = 2;
    cfg.channel_layout = yacut::core::ChannelLayout::stereo();
    cfg.block_align = 4;
    cfg.bits_per_coded_sample = 16;

    FFmpegSoftAudioDecoder decoder;
    ASSERT_TRUE(decoder.configure(cfg).ok());

    const auto bytes = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(pcm_s16.data()), pcm_s16.size() * sizeof(std::int16_t));
    ASSERT_TRUE(decoder.submit_packet(make_packet(bytes, StreamKind::audio, std::chrono::nanoseconds{0})).ok());

    auto block = yacut::core::sync_wait(decoder.retrieve(TokenContext{}));
    ASSERT_TRUE(block.has_value());
    EXPECT_EQ(block.value().sample_rate, kRate);
    EXPECT_EQ(block.value().channel_count, 2U);
    EXPECT_EQ(block.value().channel_layout, yacut::core::ChannelLayout::stereo());
    EXPECT_EQ(block.value().frame_count, kFrames);
    const float* planar = block.value().samples.as<float>();
    for (std::size_t i = 0; i < kFrames; ++i) {
      EXPECT_NEAR(planar[i], 0.5F, 1e-4F);
      EXPECT_NEAR(planar[kFrames + i], -0.25F, 1e-4F);
    }
  }

  // 2. PCM f32le 5.1(side) -> 精确保留声道布局并转为平面 float32。
  {
    constexpr std::uint32_t kRate = 48000;
    constexpr std::uint32_t kChannels = 6;
    constexpr std::size_t kFrames = 128;
    const float kChannelValues[kChannels] = {0.1F, -0.2F, 0.3F, -0.4F, 0.5F, -0.6F};
    std::vector<float> pcm_f32(kFrames * kChannels);
    for (std::size_t i = 0; i < kFrames; ++i) {
      for (std::uint32_t ch = 0; ch < kChannels; ++ch) {
        pcm_f32[i * kChannels + ch] = kChannelValues[ch];
      }
    }

    SoftAudioDecoderConfig cfg;
    cfg.codec = "pcm_f32le";
    cfg.sample_rate = kRate;
    cfg.channel_count = kChannels;
    cfg.channel_layout = yacut::core::ChannelLayout::surround_5_1_side();
    cfg.block_align = kChannels * 4U;
    cfg.bits_per_coded_sample = 32;

    FFmpegSoftAudioDecoder decoder;
    ASSERT_TRUE(decoder.configure(cfg).ok());

    const auto bytes = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(pcm_f32.data()), pcm_f32.size() * sizeof(float));
    ASSERT_TRUE(decoder.submit_packet(make_packet(bytes, StreamKind::audio, std::chrono::nanoseconds{0})).ok());

    auto block = yacut::core::sync_wait(decoder.retrieve(TokenContext{}));
    ASSERT_TRUE(block.has_value());
    EXPECT_EQ(block.value().sample_rate, kRate);
    EXPECT_EQ(block.value().channel_count, kChannels);
    EXPECT_EQ(block.value().channel_layout, yacut::core::ChannelLayout::surround_5_1_side());
    EXPECT_EQ(block.value().frame_count, kFrames);
    const float* planar = block.value().samples.as<float>();
    for (std::uint32_t ch = 0; ch < kChannels; ++ch) {
      for (std::size_t i = 0; i < kFrames; ++i) {
        EXPECT_NEAR(planar[ch * kFrames + i], kChannelValues[ch], 1e-6F);
      }
    }
  }
}

TEST(SoftAudioDecoder, RoundTripMultiCodecAnd51LayoutWithEosDrain) {
  using yacut::core::ChannelLayout;
  using yacut::ffmpeg::AudioEncoder;
  using yacut::ffmpeg::AudioEncoderConfig;
  using yacut::hal::AudioCodec;

  struct Case {
    AudioCodec enc_codec;
    const char* dec_codec;
    std::uint32_t rate;
    ChannelLayout layout;
    bool optional_encoder;
  };

  const Case cases[] = {
      {AudioCodec::flac, "flac", 48000, ChannelLayout::stereo(), false},
      {AudioCodec::flac, "flac", 48000, ChannelLayout::surround_5_1(), false},
      {AudioCodec::alac, "alac", 48000, ChannelLayout::stereo(), false},
      {AudioCodec::aac, "aac", 48000, ChannelLayout::surround_5_1(), false},
      {AudioCodec::opus, "opus", 48000, ChannelLayout::stereo(), true},
      {AudioCodec::mp3, "mp3", 48000, ChannelLayout::stereo(), true},
  };

  for (const Case& c : cases) {
    AudioEncoder encoder;
    AudioEncoderConfig enc_cfg;
    enc_cfg.codec = c.enc_codec;
    enc_cfg.sample_rate = c.rate;
    enc_cfg.channel_count = c.layout.channels;
    enc_cfg.channel_layout = c.layout;
    enc_cfg.bitrate = 192000;
    const auto cfg_status = encoder.configure(enc_cfg);
    if (!cfg_status.ok() && c.optional_encoder) {
      continue;
    }
    ASSERT_TRUE(cfg_status.ok());

    const auto params = encoder.stream_params();
    ASSERT_TRUE(params.has_value());
    EXPECT_EQ(params.value().channel_layout, c.layout);

    constexpr std::size_t kTotalFrames = 9600;  // 0.2s at 48kHz
    std::vector<float> input(kTotalFrames * c.layout.channels);
    for (std::size_t i = 0; i < kTotalFrames; ++i) {
      const float wave =
          0.4F * static_cast<float>(std::sin(2.0 * 3.141592653589793 * 440.0 *
                                             static_cast<double>(i) / static_cast<double>(c.rate)));
      for (std::uint32_t ch = 0; ch < c.layout.channels; ++ch) {
        input[i * c.layout.channels + ch] = wave * (ch % 2 == 0 ? 1.0F : -0.5F);
      }
    }

    ASSERT_TRUE(encoder.submit(input, kTotalFrames).ok());
    ASSERT_TRUE(encoder.flush().ok());

    std::vector<EncodedPacket> packets;
    for (;;) {
      auto next = encoder.next_packet();
      if (!next) {
        ASSERT_EQ(next.error(), ErrorCode::container_eof);
        break;
      }
      packets.push_back(std::move(next).value());
    }
    ASSERT_FALSE(packets.empty());

    FFmpegSoftAudioDecoder decoder;
    SoftAudioDecoderConfig dec_cfg;
    dec_cfg.codec = c.dec_codec;
    dec_cfg.sample_rate = c.rate;
    dec_cfg.channel_count = c.layout.channels;
    dec_cfg.channel_layout = c.layout;
    if (!params.value().extradata.empty()) {
      dec_cfg.parameter_sets.push_back(params.value().extradata);
    }
    ASSERT_TRUE(decoder.configure(dec_cfg).ok());

    std::size_t decoded_frames = 0;
    ChannelLayout decoded_layout{};
    for (const EncodedPacket& pkt : packets) {
      ASSERT_TRUE(decoder.submit_packet(pkt).ok());
      for (;;) {
        auto blk = yacut::core::sync_wait(decoder.retrieve(TokenContext{}));
        if (!blk) {
          ASSERT_EQ(blk.error(), ErrorCode::not_ready);
          break;
        }
        EXPECT_EQ(blk.value().sample_rate, c.rate);
        EXPECT_EQ(blk.value().channel_count, c.layout.channels);
        decoded_layout = blk.value().channel_layout;
        decoded_frames += blk.value().frame_count;
      }
    }

    // 通知 EOS 并排空尾帧，最终返回 container_eof。
    ASSERT_TRUE(decoder.signal_end_of_stream().ok());
    bool saw_eof = false;
    for (;;) {
      auto blk = yacut::core::sync_wait(decoder.retrieve(TokenContext{}));
      if (!blk) {
        EXPECT_EQ(blk.error(), ErrorCode::container_eof);
        saw_eof = (blk.error() == ErrorCode::container_eof);
        break;
      }
      decoded_layout = blk.value().channel_layout;
      decoded_frames += blk.value().frame_count;
    }
    EXPECT_TRUE(saw_eof);
    EXPECT_TRUE(decoded_frames > 0);
    EXPECT_EQ(decoded_layout.channels, c.layout.channels);
    if (c.enc_codec == AudioCodec::flac) {
      EXPECT_EQ(decoded_frames, kTotalFrames);
      EXPECT_EQ(decoded_layout, c.layout);
    }

    // flush 后 EOS 状态重置，解码器可立即复用。
    ASSERT_TRUE(decoder.flush().ok());
    auto after_flush = yacut::core::sync_wait(decoder.retrieve(TokenContext{}));
    EXPECT_EQ(after_flush.error(), ErrorCode::not_ready);
  }
}
