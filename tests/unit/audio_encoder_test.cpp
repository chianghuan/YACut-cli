// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "yacut/core/audio_layout.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/runtime/request.hpp"
#include "yacut/ffmpeg/audio_encoder.hpp"
#include "yacut/ffmpeg/file_probe.hpp"
#include "yacut/ffmpeg/media_stream_reader.hpp"
#include "yacut/ffmpeg/muxer.hpp"
#include "yacut/ffmpeg/soft_audio_decoder.hpp"
#include "yacut/hal/audio_encoder.hpp"
#include "yacut/hal/muxer.hpp"
#include "support/test_framework.hpp"

namespace {

using yacut::core::ErrorCode;
using yacut::core::Logger;
using yacut::core::LogLevel;
using yacut::core::TokenContext;
using yacut::core::TokenTracer;
using yacut::core::TraceContext;
using yacut::core::error_message;
using yacut::ffmpeg::AudioEncoder;
using yacut::ffmpeg::AudioEncoderConfig;
using yacut::ffmpeg::AudioEncoderOptions;
using yacut::ffmpeg::EncodedPacket;
using yacut::ffmpeg::FFmpegSoftAudioDecoder;
using yacut::ffmpeg::MediaStreamReader;
using yacut::ffmpeg::Muxer;
using yacut::ffmpeg::SoftAudioDecoderConfig;
using yacut::ffmpeg::StreamKind;
using yacut::hal::AudioStreamParams;
using yacut::hal::StreamParams;

// 输出文件只落在系统临时目录，避免污染仓库；析构时删除。
class TempFile {
 public:
  explicit TempFile(std::string_view name) {
    static int counter = 0;
    path_ = std::filesystem::temp_directory_path() /
            ("yacut_audio_mux_" + std::to_string(++counter) + "_" + std::string(name));
    std::error_code ignored;
    std::filesystem::remove(path_, ignored);
  }
  ~TempFile() {
    std::error_code ignored;
    std::filesystem::remove(path_, ignored);
  }
  TempFile(const TempFile&) = delete;
  TempFile& operator=(const TempFile&) = delete;

  const std::filesystem::path& path() const noexcept { return path_; }

 private:
  std::filesystem::path path_;
};

bool same_bytes(std::span<const std::uint8_t> lhs, std::span<const std::uint8_t> rhs) {
  return lhs.size() == rhs.size() &&
         (lhs.empty() || std::memcmp(lhs.data(), rhs.data(), lhs.size()) == 0);
}

struct LogEntry {
  LogLevel level;
  TraceContext trace;
  std::string message;
};

class RecordingLogger final : public Logger {
 public:
  void log(LogLevel level, const TraceContext& trace, std::string_view message) override {
    entries.push_back(LogEntry{level, trace, std::string(message)});
  }

  std::vector<LogEntry> entries;
};

TokenContext make_context() {
  TokenContext context;
  context.id = 73;
  context.epoch = 9;
  return context;
}

void expect_trace(const LogEntry& entry, const TokenContext& context, std::string_view operation) {
  EXPECT_EQ(entry.level, LogLevel::error);
  EXPECT_EQ(entry.trace.token_id, context.id);
  EXPECT_EQ(entry.trace.epoch, context.epoch);
  EXPECT_EQ(entry.trace.timeline_ts, std::chrono::nanoseconds{0});
  EXPECT_TRUE(entry.message.find(operation) != std::string::npos);
  EXPECT_TRUE(entry.message.find("Invalid argument") != std::string::npos);
}

}  // namespace

TEST(AudioEncoder, EncodesOneSecondSilenceAndDecodes) {
  constexpr std::size_t kSampleRate = 48000;
  constexpr std::size_t kChannels = 2;

  AudioEncoder encoder;
  AudioEncoderConfig config;
  config.sample_rate = kSampleRate;
  config.channel_count = kChannels;
  ASSERT_TRUE(encoder.configure(config).ok());

  auto params = encoder.stream_params();
  ASSERT_TRUE(params.has_value());
  EXPECT_EQ(params.value().sample_rate, kSampleRate);
  EXPECT_EQ(params.value().channel_count, kChannels);
  EXPECT_FALSE(params.value().extradata.empty());

  const std::vector<float> silence(kSampleRate * kChannels, 0.0F);
  ASSERT_TRUE(encoder.submit(silence, kSampleRate).ok());
  ASSERT_TRUE(encoder.flush().ok());

  std::vector<EncodedPacket> packets;
  for (;;) {
    auto next = encoder.next_packet();
    if (!next) {
      EXPECT_EQ(next.error(), ErrorCode::container_eof);
      break;
    }
    EXPECT_EQ(next.value().kind, StreamKind::audio);
    EXPECT_TRUE(next.value().owner != nullptr);
    EXPECT_FALSE(next.value().data.empty());
    packets.push_back(std::move(next).value());
  }
  ASSERT_FALSE(packets.empty());

  SoftAudioDecoderConfig decoder_config;
  decoder_config.codec = "aac";
  decoder_config.parameter_sets.push_back(params.value().extradata);
  FFmpegSoftAudioDecoder decoder;
  ASSERT_TRUE(decoder.configure(decoder_config).ok());

  std::size_t decoded_frames = 0;
  for (const EncodedPacket& packet : packets) {
    ASSERT_TRUE(decoder.submit_packet(packet).ok());
    for (;;) {
      auto decoded = yacut::core::sync_wait(decoder.retrieve(TokenContext{}));
      if (!decoded) {
        EXPECT_TRUE(decoded.error() == ErrorCode::not_ready ||
                    decoded.error() == ErrorCode::container_eof);
        break;
      }
      const auto& block = decoded.value();
      EXPECT_EQ(block.sample_rate, kSampleRate);
      EXPECT_EQ(block.channel_count, kChannels);
      EXPECT_TRUE(block.samples.valid());
      const float* samples = block.samples.as<float>();
      const std::size_t count = block.channel_count * block.frame_count;
      for (std::size_t index = 0; index < count; ++index) {
        EXPECT_TRUE(std::isfinite(samples[index]));
      }
      decoded_frames += block.frame_count;
    }
  }

  // AAC 编码/解码各可能保留一帧延迟，允许总共四帧的边界差。
  EXPECT_NEAR(static_cast<double>(decoded_frames), static_cast<double>(kSampleRate), 4096.0);
}

TEST(AudioEncoder, StreamParamsRoundTripThroughMux) {
  constexpr std::uint32_t kSampleRate = 44100;
  constexpr std::uint32_t kChannels = 2;
  constexpr std::size_t kFrames = 11025;  // 0.25 秒

  AudioEncoder encoder;
  AudioEncoderConfig config;
  config.sample_rate = kSampleRate;
  config.channel_count = kChannels;
  ASSERT_TRUE(encoder.configure(config).ok());

  const auto params = encoder.stream_params();
  ASSERT_TRUE(params.has_value());
  EXPECT_EQ(params.value().sample_rate, kSampleRate);
  EXPECT_EQ(params.value().channel_count, kChannels);
  EXPECT_FALSE(params.value().extradata.empty());
  EXPECT_TRUE(params.value().frame_duration.count() > 0);

  const std::vector<float> samples(kFrames * kChannels, 0.0F);
  ASSERT_TRUE(encoder.submit(samples, kFrames).ok());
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

  StreamParams stream;
  stream.kind = StreamKind::audio;
  stream.audio = params.value();

  const TempFile output("roundtrip.mp4");
  Muxer mux;
  ASSERT_TRUE(mux.open(output.path().string(), "mp4", std::span<const StreamParams>{&stream, 1}).ok());
  ASSERT_TRUE(mux.write_header().ok());
  for (EncodedPacket packet : packets) {
    packet.stream_index = 0;
    ASSERT_TRUE(mux.submit_packet(packet).ok());
  }
  ASSERT_TRUE(mux.write_trailer().ok());
  mux.close();

  MediaStreamReader reader;
  const auto reopened = reader.open(output.path().string());
  ASSERT_TRUE(reopened.has_value());
  ASSERT_TRUE(reopened.value().audio_stream_index.has_value());

  const auto& streams = reopened.value().streams;
  const auto audio_it = std::find_if(
      streams.begin(), streams.end(),
      [](const yacut::ffmpeg::StreamInfo& info) { return info.kind == StreamKind::audio; });
  ASSERT_TRUE(audio_it != streams.end());

  const auto& audio = audio_it->audio;
  EXPECT_EQ(audio.codec_name, "aac");
  EXPECT_EQ(audio.sample_rate, params.value().sample_rate);
  EXPECT_EQ(audio.channel_count, params.value().channel_count);
  ASSERT_FALSE(audio.parameter_sets.empty());
  EXPECT_TRUE(same_bytes(audio.parameter_sets.front(), params.value().extradata));
  EXPECT_EQ(audio.frame_duration, params.value().frame_duration);
}

TEST(ErrorCode, AudioEncodeCodesAreDistinctAndDocumented) {
  EXPECT_EQ(static_cast<std::uint16_t>(ErrorCode::audio_encode_failed), 301U);
  EXPECT_EQ(static_cast<std::uint16_t>(ErrorCode::audio_encode_config_unsupported), 302U);
  EXPECT_NE(ErrorCode::audio_encode_failed, ErrorCode::audio_failed);
  EXPECT_NE(ErrorCode::audio_encode_config_unsupported, ErrorCode::audio_encode_failed);
  EXPECT_EQ(error_message(ErrorCode::audio_encode_failed),
            std::string_view("audio encode failed"));
  EXPECT_EQ(error_message(ErrorCode::audio_encode_config_unsupported),
            std::string_view("audio encode configuration unsupported"));
}

TEST(AudioEncoder, UnsupportedSampleRateReportsConfigErrorAndTokenTrace) {
  RecordingLogger logger;
  AudioEncoderOptions options;
  options.tracer = TokenTracer(logger, LogLevel::debug);
  AudioEncoder encoder(options);

  AudioEncoderConfig config;
  config.sample_rate = 12345;  // 不在 FFmpeg AAC 支持的采样率集合中。
  const TokenContext context = make_context();
  const auto configured = encoder.configure(config, context);

  ASSERT_FALSE(configured.ok());
  EXPECT_EQ(configured.error(), ErrorCode::audio_encode_config_unsupported);
  ASSERT_EQ(logger.entries.size(), static_cast<std::size_t>(1));
  expect_trace(logger.entries.front(), context, "avcodec_open2");
}

TEST(AudioEncoder, CorruptedContextReportsEncodeErrorAndTokenTrace) {
  RecordingLogger logger;
  AudioEncoderOptions options;
  options.tracer = TokenTracer(logger, LogLevel::debug);
  AudioEncoder encoder(options);

  const TokenContext context = make_context();
  ASSERT_TRUE(encoder.configure(AudioEncoderConfig{}, context).ok());
  ASSERT_TRUE(logger.entries.empty());
  encoder.corrupt_context_for_test();

  const std::vector<float> samples(2048, 0.0F);
  const auto submitted = encoder.submit(samples, 1024, context);

  ASSERT_FALSE(submitted.ok());
  EXPECT_EQ(submitted.error(), ErrorCode::audio_encode_failed);
  ASSERT_EQ(logger.entries.size(), static_cast<std::size_t>(1));
  expect_trace(logger.entries.front(), context, "av_frame_get_buffer");
}

TEST(AudioEncoder, ImplementsHalInterfaceAndSupportsMultiCodec51RoundTrip) {
  using yacut::core::ChannelLayout;
  using yacut::hal::AudioCodec;
  using yacut::hal::IAudioEncoder;

  struct RoundTripCase {
    AudioCodec codec;
    const char* container;
    const char* ext;
    const char* expected_codec_name;
    ChannelLayout layout;
    std::uint32_t bitrate;
    bool optional_encoder;
  };

  const RoundTripCase cases[] = {
      {AudioCodec::flac, "matroska", "flac51.mkv", "flac", ChannelLayout::surround_5_1(), 0, false},
      {AudioCodec::flac, "matroska", "flac51side.mkv", "flac", ChannelLayout::surround_5_1_side(), 0,
       false},
      {AudioCodec::pcm_s16le, "wav", "pcm16_51.wav", "pcm_s16le", ChannelLayout::surround_5_1(), 0,
       false},
      {AudioCodec::pcm_f32le, "wav", "pcm32_stereo.wav", "pcm_f32le", ChannelLayout::stereo(), 0,
       false},
      {AudioCodec::alac, "mp4", "alac_stereo.mp4", "alac", ChannelLayout::stereo(), 0, false},
      {AudioCodec::aac, "mp4", "aac51.mp4", "aac", ChannelLayout::surround_5_1(), 320000, false},
      {AudioCodec::opus, "matroska", "opus51.mkv", "opus", ChannelLayout::surround_5_1(), 256000,
       true},
  };

  constexpr std::uint32_t kRate = 48000;
  constexpr std::size_t kFrames = 12000;  // 0.25s

  for (const RoundTripCase& tc : cases) {
    AudioEncoder concrete;
    IAudioEncoder& encoder = concrete;
    EXPECT_EQ(encoder.backend_name(), std::string_view("ffmpeg_audio_encoder"));

    yacut::hal::AudioEncoderConfig hal_cfg;
    hal_cfg.codec = tc.codec;
    hal_cfg.sample_rate = kRate;
    hal_cfg.channel_count = tc.layout.channels;
    hal_cfg.channel_layout = tc.layout;
    hal_cfg.bitrate = tc.bitrate;
    const auto cfg_st = encoder.configure(hal_cfg);
    if (!cfg_st.ok() && tc.optional_encoder) {
      continue;
    }
    ASSERT_TRUE(cfg_st.ok());

    const auto params = encoder.stream_params();
    ASSERT_TRUE(params.has_value());
    EXPECT_EQ(params.value().codec, tc.codec);
    EXPECT_EQ(params.value().sample_rate, kRate);
    EXPECT_EQ(params.value().channel_count, tc.layout.channels);
    EXPECT_EQ(params.value().channel_layout, tc.layout);

    std::vector<float> samples(kFrames * tc.layout.channels);
    for (std::size_t i = 0; i < kFrames; ++i) {
      const float v =
          0.35F * static_cast<float>(std::sin(2.0 * 3.141592653589793 * 330.0 *
                                              static_cast<double>(i) / static_cast<double>(kRate)));
      for (std::uint32_t ch = 0; ch < tc.layout.channels; ++ch) {
        samples[i * tc.layout.channels + ch] = v * (0.2F + 0.1F * static_cast<float>(ch));
      }
    }

    // 刻意按非对齐块大小分批 submit，验证内部半帧缓存。
    constexpr std::size_t kChunk = 500;
    for (std::size_t off = 0; off < kFrames; off += kChunk) {
      const std::size_t take = std::min(kChunk, kFrames - off);
      ASSERT_TRUE(encoder
                      .submit(std::span<const float>(samples).subspan(
                                  off * tc.layout.channels, take * tc.layout.channels),
                              take)
                      .ok());
    }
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

    StreamParams stream;
    stream.kind = StreamKind::audio;
    stream.audio = params.value();

    const TempFile output(tc.ext);
    Muxer mux;
    ASSERT_TRUE(
        mux.open(output.path().string(), tc.container, std::span<const StreamParams>{&stream, 1})
            .ok());
    ASSERT_TRUE(mux.write_header().ok());
    for (EncodedPacket pkt : packets) {
      pkt.stream_index = 0;
      ASSERT_TRUE(mux.submit_packet(pkt).ok());
    }
    ASSERT_TRUE(mux.write_trailer().ok());
    mux.close();

    // 验证 file_probe 与 MediaStreamReader 均完整保留声道布局与编码元数据。
    const auto probed = yacut::ffmpeg::probe_file(output.path().string());
    ASSERT_TRUE(probed.has_value());
    ASSERT_TRUE(probed.value().audio.has_value());
    EXPECT_EQ(probed.value().audio->codec_name, tc.expected_codec_name);
    EXPECT_EQ(probed.value().audio->sample_rate, kRate);
    EXPECT_EQ(probed.value().audio->channel_count, tc.layout.channels);
    EXPECT_EQ(probed.value().audio->channel_layout.channels, tc.layout.channels);

    MediaStreamReader reader;
    const auto opened = reader.open(output.path().string());
    ASSERT_TRUE(opened.has_value());
    ASSERT_TRUE(opened.value().audio_stream_index.has_value());
    const auto& ainfo = opened.value().streams[*opened.value().audio_stream_index].audio;
    EXPECT_EQ(ainfo.codec_name, tc.expected_codec_name);
    EXPECT_EQ(ainfo.sample_rate, kRate);
    EXPECT_EQ(ainfo.channel_count, tc.layout.channels);
    EXPECT_EQ(ainfo.channel_layout.channels, tc.layout.channels);
    if (tc.codec == AudioCodec::flac || tc.codec == AudioCodec::pcm_s16le ||
        tc.codec == AudioCodec::pcm_f32le) {
      EXPECT_EQ(ainfo.channel_layout, tc.layout);
      EXPECT_EQ(probed.value().audio->channel_layout, tc.layout);
    }

    // 端到端解复用再解码回平面 float32。
    SoftAudioDecoderConfig dec_cfg;
    dec_cfg.codec = ainfo.codec_name;
    dec_cfg.sample_rate = ainfo.sample_rate;
    dec_cfg.channel_count = ainfo.channel_count;
    dec_cfg.channel_layout = ainfo.channel_layout;
    dec_cfg.bit_rate = ainfo.bit_rate;
    dec_cfg.block_align = ainfo.block_align;
    dec_cfg.bits_per_coded_sample = ainfo.bits_per_coded_sample;
    dec_cfg.parameter_sets = ainfo.parameter_sets;
    dec_cfg.initial_padding = ainfo.initial_padding;
    dec_cfg.trailing_padding = ainfo.trailing_padding;
    dec_cfg.seek_preroll = ainfo.seek_preroll;

    FFmpegSoftAudioDecoder decoder;
    ASSERT_TRUE(decoder.configure(dec_cfg).ok());

    std::size_t decoded_frames = 0;
    for (;;) {
      auto next_pkt = yacut::core::sync_wait(reader.next_packet(StreamKind::audio));
      if (!next_pkt) {
        ASSERT_EQ(next_pkt.error(), ErrorCode::container_eof);
        break;
      }
      ASSERT_TRUE(decoder.submit_packet(next_pkt.value()).ok());
      for (;;) {
        auto blk = yacut::core::sync_wait(decoder.retrieve(TokenContext{}));
        if (!blk) {
          ASSERT_EQ(blk.error(), ErrorCode::not_ready);
          break;
        }
        EXPECT_EQ(blk.value().sample_rate, kRate);
        EXPECT_EQ(blk.value().channel_count, tc.layout.channels);
        EXPECT_EQ(blk.value().channel_layout.channels, tc.layout.channels);
        decoded_frames += blk.value().frame_count;
      }
    }
    ASSERT_TRUE(decoder.signal_end_of_stream().ok());
    for (;;) {
      auto blk = yacut::core::sync_wait(decoder.retrieve(TokenContext{}));
      if (!blk) {
        ASSERT_EQ(blk.error(), ErrorCode::container_eof);
        break;
      }
      decoded_frames += blk.value().frame_count;
    }
    EXPECT_TRUE(decoded_frames >= kFrames - 1024);
  }
}
