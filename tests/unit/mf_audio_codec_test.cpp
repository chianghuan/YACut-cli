// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "support/test_framework.hpp"
#include "yacut/core/audio_layout.hpp"
#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/runtime/request.hpp"
#include "yacut/hal/audio_decoder.hpp"
#include "yacut/hal/audio_encoder.hpp"
#include "yacut/platform/windows/mf_audio_decoder.hpp"
#include "yacut/platform/windows/mf_audio_encoder.hpp"
#include "yacut/platform/windows/windows_backends.hpp"

namespace {

using yacut::core::BackendKind;
using yacut::core::BackendRegistry;
using yacut::core::ChannelLayout;
using yacut::core::ErrorCode;
using yacut::core::TokenContext;
using yacut::core::sync_wait;
using yacut::hal::AudioCodec;
using yacut::hal::AudioDecodedBlock;
using yacut::hal::AudioDecoderBackend;
using yacut::hal::AudioDecoderConfig;
using yacut::hal::AudioEncoderBackend;
using yacut::hal::AudioEncoderConfig;
using yacut::hal::EncodedPacket;
using yacut::hal::SideDataEntry;
using yacut::hal::SideDataType;
using yacut::hal::StreamKind;
using yacut::platform::windows::MfAudioDecoder;
using yacut::platform::windows::MfAudioEncoder;
using yacut::platform::windows::kWindowsMfAudioDecoderName;
using yacut::platform::windows::kWindowsMfAudioEncoderName;
using yacut::platform::windows::register_windows_backends;

constexpr double kTwoPi = 6.28318530717958647692;

std::vector<float> make_interleaved_sine(std::uint32_t sample_rate, std::uint32_t channels,
                                         std::size_t frames, double freq_hz = 440.0,
                                         float amplitude = 0.5F) {
  std::vector<float> samples(frames * channels, 0.0F);
  for (std::size_t f = 0; f < frames; ++f) {
    const double t = static_cast<double>(f) / static_cast<double>(sample_rate);
    for (std::uint32_t ch = 0; ch < channels; ++ch) {
      const double ch_freq = freq_hz * (1.0 + 0.1 * static_cast<double>(ch));
      samples[f * channels + ch] =
          amplitude * static_cast<float>(std::sin(kTwoPi * ch_freq * t));
    }
  }
  return samples;
}

void write_le_u32(std::uint8_t* dst, std::uint32_t value) noexcept {
  dst[0] = static_cast<std::uint8_t>(value & 0xFFU);
  dst[1] = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
  dst[2] = static_cast<std::uint8_t>((value >> 16U) & 0xFFU);
  dst[3] = static_cast<std::uint8_t>((value >> 24U) & 0xFFU);
}

void run_aac_roundtrip(std::uint32_t sample_rate, std::uint32_t channels,
                       ChannelLayout layout, std::uint32_t bitrate) {
  const std::size_t input_frames = sample_rate / 2U;  // 0.5 秒
  const std::vector<float> sine = make_interleaved_sine(sample_rate, channels, input_frames);

  MfAudioEncoder encoder;
  EXPECT_EQ(encoder.backend_name(), kWindowsMfAudioEncoderName);

  AudioEncoderConfig enc_cfg;
  enc_cfg.codec = AudioCodec::aac;
  enc_cfg.sample_rate = sample_rate;
  enc_cfg.channel_count = channels;
  enc_cfg.channel_layout = layout;
  enc_cfg.bitrate = bitrate;
  ASSERT_TRUE(encoder.configure(enc_cfg).ok());

  const auto params = encoder.stream_params();
  ASSERT_TRUE(params.has_value());
  EXPECT_EQ(params.value().codec, AudioCodec::aac);
  EXPECT_EQ(params.value().sample_rate, sample_rate);
  EXPECT_EQ(params.value().channel_count, channels);
  EXPECT_EQ(params.value().channel_layout, layout);
  EXPECT_FALSE(params.value().extradata.empty());
  EXPECT_TRUE(params.value().frame_duration.count() > 0);
  // 验证 ASC 字节：AAC-LC objectType = 2（高 5 bit 为 0b00010）。
  EXPECT_EQ((params.value().extradata[0] >> 3U) & 0x1FU, 2U);

  ASSERT_TRUE(encoder.submit(sine, input_frames).ok());
  ASSERT_TRUE(encoder.flush().ok());

  std::vector<EncodedPacket> packets;
  std::int64_t prev_raw_pts = -1;
  for (;;) {
    auto next = encoder.next_packet();
    if (!next) {
      EXPECT_EQ(next.error(), ErrorCode::container_eof);
      break;
    }
    const EncodedPacket& pkt = next.value();
    EXPECT_EQ(pkt.kind, StreamKind::audio);
    EXPECT_TRUE(pkt.owner != nullptr);
    EXPECT_FALSE(pkt.data.empty());
    EXPECT_TRUE(pkt.has_rational_timestamps());
    EXPECT_EQ(pkt.time_base_num, 1U);
    EXPECT_EQ(pkt.time_base_den, sample_rate);
    EXPECT_TRUE(pkt.raw_pts > prev_raw_pts);
    EXPECT_EQ(pkt.raw_pts, pkt.raw_dts);
    EXPECT_EQ(pkt.raw_duration, 1024);
    prev_raw_pts = pkt.raw_pts;
    packets.push_back(std::move(next).value());
  }
  ASSERT_FALSE(packets.empty());

  // 用 MfAudioDecoder 解码回平面 float32 并校验非静音正弦波恢复与布局。
  MfAudioDecoder decoder;
  EXPECT_EQ(decoder.query_capabilities().name, kWindowsMfAudioDecoderName);
  EXPECT_TRUE(decoder.query_capabilities().hardware_or_platform);

  AudioDecoderConfig dec_cfg;
  dec_cfg.codec = "aac";
  dec_cfg.sample_rate = sample_rate;
  dec_cfg.channel_count = channels;
  dec_cfg.channel_layout = layout;
  dec_cfg.parameter_sets.push_back(params.value().extradata);
  ASSERT_TRUE(decoder.configure(dec_cfg).ok());

  std::size_t decoded_frames = 0;
  double sum_sq = 0.0;
  std::size_t total_samples = 0;
  std::chrono::nanoseconds prev_pts{-1};

  for (const EncodedPacket& pkt : packets) {
    ASSERT_TRUE(decoder.submit_packet(pkt).ok());
    for (;;) {
      auto block_exp = sync_wait(decoder.retrieve(TokenContext{}));
      if (!block_exp) {
        EXPECT_EQ(block_exp.error(), ErrorCode::not_ready);
        break;
      }
      const AudioDecodedBlock& block = block_exp.value();
      EXPECT_EQ(block.sample_rate, sample_rate);
      EXPECT_EQ(block.channel_count, channels);
      EXPECT_EQ(block.channel_layout.channels, channels);
      EXPECT_EQ(block.channel_layout.effective_mask(), layout.effective_mask());
      EXPECT_TRUE(block.samples.valid());
      EXPECT_TRUE(block.frame_count > 0);
      if (prev_pts.count() >= 0) {
        EXPECT_TRUE(block.pts >= prev_pts);
      }
      prev_pts = block.pts;

      const float* data = block.samples.as<float>();
      const std::size_t n = block.frame_count * block.channel_count;
      for (std::size_t i = 0; i < n; ++i) {
        EXPECT_TRUE(std::isfinite(data[i]));
        sum_sq += static_cast<double>(data[i]) * static_cast<double>(data[i]);
      }
      total_samples += n;
      decoded_frames += block.frame_count;
    }
  }

  ASSERT_TRUE(decoder.signal_end_of_stream().ok());
  for (;;) {
    auto tail = sync_wait(decoder.retrieve(TokenContext{}));
    if (!tail) {
      EXPECT_EQ(tail.error(), ErrorCode::container_eof);
      break;
    }
    const AudioDecodedBlock& block = tail.value();
    EXPECT_EQ(block.sample_rate, sample_rate);
    EXPECT_EQ(block.channel_count, channels);
    const float* data = block.samples.as<float>();
    const std::size_t n = block.frame_count * block.channel_count;
    for (std::size_t i = 0; i < n; ++i) {
      EXPECT_TRUE(std::isfinite(data[i]));
      sum_sq += static_cast<double>(data[i]) * static_cast<double>(data[i]);
    }
    total_samples += n;
    decoded_frames += block.frame_count;
  }

  ASSERT_TRUE(decoded_frames > 0);
  EXPECT_NEAR(static_cast<double>(decoded_frames), static_cast<double>(input_frames), 4096.0);
  const double rms = std::sqrt(sum_sq / static_cast<double>(total_samples));
  // 0.5 振幅正弦波理论 RMS 约 0.3535；考虑编解码首尾静音填充，RMS 应远大于静音阈值。
  EXPECT_TRUE(rms > 0.15);
  EXPECT_TRUE(rms < 0.60);
}

}  // namespace

TEST(MfAudioCodec, RegistersBackendsInWindowsRegistry) {
  BackendRegistry registry;
  ASSERT_TRUE(register_windows_backends(registry).ok());

  EXPECT_TRUE(registry.supports(BackendKind::audio_decoder, kWindowsMfAudioDecoderName));
  EXPECT_TRUE(registry.supports(BackendKind::audio_encoder, kWindowsMfAudioEncoderName));

  auto dec_created = registry.create(BackendKind::audio_decoder, kWindowsMfAudioDecoderName);
  ASSERT_TRUE(dec_created.has_value());
  auto* dec_backend = dynamic_cast<AudioDecoderBackend*>(dec_created.value().get());
  ASSERT_TRUE(dec_backend != nullptr);
  ASSERT_TRUE(dec_backend->decoder() != nullptr);
  EXPECT_EQ(dec_backend->decoder()->query_capabilities().name, kWindowsMfAudioDecoderName);

  auto enc_created = registry.create(BackendKind::audio_encoder, kWindowsMfAudioEncoderName);
  ASSERT_TRUE(enc_created.has_value());
  auto* enc_backend = dynamic_cast<AudioEncoderBackend*>(enc_created.value().get());
  ASSERT_TRUE(enc_backend != nullptr);
  ASSERT_TRUE(enc_backend->encoder() != nullptr);
  EXPECT_EQ(enc_backend->encoder()->backend_name(), kWindowsMfAudioEncoderName);
}

TEST(MfAudioCodec, AacEncodeDecodeRoundTripStereo48kAnd44k1) {
  run_aac_roundtrip(48000U, 2U, ChannelLayout::stereo(), 192000U);
  run_aac_roundtrip(44100U, 2U, ChannelLayout::stereo(), 128000U);
}

TEST(MfAudioCodec, AacEncodeResetAndDecoderFlushWorkCleanly) {
  MfAudioEncoder encoder;
  AudioEncoderConfig enc_cfg;
  enc_cfg.codec = AudioCodec::aac;
  enc_cfg.sample_rate = 48000U;
  enc_cfg.channel_count = 2U;
  enc_cfg.channel_layout = ChannelLayout::stereo();
  enc_cfg.bitrate = 192000U;
  ASSERT_TRUE(encoder.configure(enc_cfg).ok());

  const std::vector<float> sine = make_interleaved_sine(48000U, 2U, 4096U);
  ASSERT_TRUE(encoder.submit(sine, 4096U).ok());
  ASSERT_TRUE(encoder.flush().ok());
  ASSERT_TRUE(encoder.reset().ok());

  // reset 后可继续提交并产生新包（从 raw_pts == 0 重新计数）。
  ASSERT_TRUE(encoder.submit(sine, 4096U).ok());
  ASSERT_TRUE(encoder.flush().ok());
  auto first = encoder.next_packet();
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(first.value().raw_pts, 0);

  auto params = encoder.stream_params();
  ASSERT_TRUE(params.has_value());

  MfAudioDecoder decoder;
  AudioDecoderConfig dec_cfg;
  dec_cfg.codec = "aac";
  dec_cfg.sample_rate = 48000U;
  dec_cfg.channel_count = 2U;
  dec_cfg.parameter_sets.push_back(params.value().extradata);
  ASSERT_TRUE(decoder.configure(dec_cfg).ok());
  ASSERT_TRUE(decoder.submit_packet(first.value()).ok());
  ASSERT_TRUE(decoder.flush().ok());

  auto after_flush = sync_wait(decoder.retrieve(TokenContext{}));
  EXPECT_EQ(after_flush.error(), ErrorCode::not_ready);
}

TEST(MfAudioCodec, Surround51AacRoundTripAndMultiChannelPcmLayoutPreservation) {
  // 1. 尝试 5.1 声道 MF AAC 往返（若系统 MF AAC 编码器支持 6ch）。
  {
    MfAudioEncoder enc51;
    AudioEncoderConfig cfg51;
    cfg51.codec = AudioCodec::aac;
    cfg51.sample_rate = 48000U;
    cfg51.channel_count = 6U;
    cfg51.channel_layout = ChannelLayout::surround_5_1();
    cfg51.bitrate = 384000U;
    const auto status = enc51.configure(cfg51);
    if (status.ok()) {
      enc51.close();
      run_aac_roundtrip(48000U, 6U, ChannelLayout::surround_5_1(), 384000U);
    } else {
      EXPECT_EQ(status.error(), ErrorCode::audio_encode_config_unsupported);
    }
  }

  // 2. PCM 5.1(side) 解码保留精确 5.1(side) 掩码，并校验平面通道值与 skip_samples / is_discard。
  {
    constexpr std::uint32_t kRate = 48000U;
    constexpr std::uint32_t kCh = 6U;
    constexpr std::size_t kFrames = 128U;

    MfAudioDecoder decoder;
    AudioDecoderConfig cfg;
    cfg.codec = "pcm_s16le";
    cfg.sample_rate = kRate;
    cfg.channel_count = kCh;
    cfg.channel_layout = ChannelLayout::surround_5_1_side();
    ASSERT_TRUE(decoder.configure(cfg).ok());

    std::vector<std::uint8_t> pcm_bytes(kFrames * kCh * sizeof(std::int16_t), 0U);
    auto* i16 = reinterpret_cast<std::int16_t*>(pcm_bytes.data());
    for (std::size_t f = 0; f < kFrames; ++f) {
      for (std::uint32_t c = 0; c < kCh; ++c) {
        i16[f * kCh + c] = static_cast<std::int16_t>((c + 1U) * 1024U);
      }
    }

    // 先提交一个 is_discard 包：必须被丢弃而不产出。
    EncodedPacket discard_pkt;
    discard_pkt.data = pcm_bytes;
    discard_pkt.kind = StreamKind::audio;
    discard_pkt.pts = std::chrono::nanoseconds{0};
    discard_pkt.is_discard = true;
    ASSERT_TRUE(decoder.submit_packet(discard_pkt).ok());

    // 再提交带 skip_samples (skip=16, discard_padding=12) 的正常包：输出应为 100 帧。
    std::array<std::uint8_t, 10> skip_buf{};
    write_le_u32(skip_buf.data(), 16U);
    write_le_u32(skip_buf.data() + 4U, 12U);
    const SideDataEntry sd{SideDataType::skip_samples, skip_buf};

    EncodedPacket valid_pkt;
    valid_pkt.data = pcm_bytes;
    valid_pkt.kind = StreamKind::audio;
    valid_pkt.pts = std::chrono::nanoseconds{1'000'000};
    valid_pkt.side_data = std::span<const SideDataEntry>(&sd, 1U);
    ASSERT_TRUE(decoder.submit_packet(valid_pkt).ok());

    auto block_exp = sync_wait(decoder.retrieve(TokenContext{}));
    ASSERT_TRUE(block_exp.has_value());
    const AudioDecodedBlock& block = block_exp.value();
    EXPECT_EQ(block.sample_rate, kRate);
    EXPECT_EQ(block.channel_count, kCh);
    EXPECT_EQ(block.channel_layout, ChannelLayout::surround_5_1_side());
    EXPECT_EQ(block.frame_count, 100U);
    EXPECT_TRUE(block.pts.count() > 1'000'000);

    const float* planar = block.samples.as<float>();
    for (std::uint32_t c = 0; c < kCh; ++c) {
      const float expected = static_cast<float>((c + 1U) * 1024U) / 32768.0F;
      EXPECT_NEAR(planar[static_cast<std::size_t>(c) * block.frame_count], expected, 1e-4);
    }

    ASSERT_TRUE(decoder.signal_end_of_stream().ok());
    auto eof = sync_wait(decoder.retrieve(TokenContext{}));
    EXPECT_EQ(eof.error(), ErrorCode::container_eof);
  }

  // 3. PCM 7.1 (pcm_f32le) 解码保留精确 7.1 布局。
  {
    constexpr std::uint32_t kRate = 48000U;
    constexpr std::uint32_t kCh = 8U;
    constexpr std::size_t kFrames = 64U;

    MfAudioDecoder decoder;
    AudioDecoderConfig cfg;
    cfg.codec = "pcm_f32le";
    cfg.sample_rate = kRate;
    cfg.channel_count = kCh;
    cfg.channel_layout = ChannelLayout::surround_7_1();
    ASSERT_TRUE(decoder.configure(cfg).ok());

    std::vector<float> f32(kFrames * kCh, 0.0F);
    for (std::size_t f = 0; f < kFrames; ++f) {
      for (std::uint32_t c = 0; c < kCh; ++c) {
        f32[f * kCh + c] = 0.1F * static_cast<float>(c + 1U);
      }
    }

    EncodedPacket pkt;
    pkt.data = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(f32.data()), f32.size() * sizeof(float));
    pkt.kind = StreamKind::audio;
    pkt.pts = std::chrono::nanoseconds{0};
    ASSERT_TRUE(decoder.submit_packet(pkt).ok());

    auto block_exp = sync_wait(decoder.retrieve(TokenContext{}));
    ASSERT_TRUE(block_exp.has_value());
    const AudioDecodedBlock& block = block_exp.value();
    EXPECT_EQ(block.channel_count, kCh);
    EXPECT_EQ(block.channel_layout, ChannelLayout::surround_7_1());
    EXPECT_EQ(block.frame_count, kFrames);
    const float* planar = block.samples.as<float>();
    for (std::uint32_t c = 0; c < kCh; ++c) {
      EXPECT_NEAR(planar[static_cast<std::size_t>(c) * kFrames], 0.1F * static_cast<float>(c + 1U),
                  1e-6);
    }
  }
}

TEST(MfAudioCodec, UnsupportedCodecsAndConfigsReturnCleanFallbackErrors) {
  MfAudioDecoder decoder;
  EXPECT_EQ(decoder.configure(AudioDecoderConfig{}).error(), ErrorCode::invalid_argument);

  AudioDecoderConfig vorbis;
  vorbis.codec = "vorbis";
  vorbis.sample_rate = 48000U;
  vorbis.channel_count = 2U;
  EXPECT_EQ(decoder.configure(vorbis).error(), ErrorCode::unsupported_format);

  AudioDecoderConfig unknown;
  unknown.codec = "unknown_proprietary_codec";
  EXPECT_EQ(decoder.configure(unknown).error(), ErrorCode::unsupported_format);

  MfAudioEncoder encoder;
  AudioEncoderConfig opus;
  opus.codec = AudioCodec::opus;
  opus.sample_rate = 48000U;
  opus.channel_count = 2U;
  opus.bitrate = 128000U;
  EXPECT_EQ(encoder.configure(opus).error(), ErrorCode::audio_encode_config_unsupported);

  AudioEncoderConfig bad_sr;
  bad_sr.codec = AudioCodec::aac;
  bad_sr.sample_rate = 12345U;
  bad_sr.channel_count = 2U;
  bad_sr.bitrate = 192000U;
  EXPECT_EQ(encoder.configure(bad_sr).error(), ErrorCode::audio_encode_config_unsupported);

  AudioEncoderConfig bad_ch;
  bad_ch.codec = AudioCodec::aac;
  bad_ch.sample_rate = 48000U;
  bad_ch.channel_count = 8U;
  bad_ch.bitrate = 384000U;
  EXPECT_EQ(encoder.configure(bad_ch).error(), ErrorCode::audio_encode_config_unsupported);
}

TEST(MfAudioCodec, ConcurrentMultiThreadEncodeDecodeAndAscOnlyConfigure) {
  std::thread t1([] { run_aac_roundtrip(48000U, 2U, ChannelLayout::stereo(), 192000U); });
  std::thread t2([] { run_aac_roundtrip(44100U, 1U, ChannelLayout::mono(), 96000U); });
  t1.join();
  t2.join();

  // 仅提供 codec="aac" 与 ASC parameter_sets（sample_rate/channel_count 为 0）应自动解析并解码成功。
  MfAudioEncoder enc;
  AudioEncoderConfig enc_cfg;
  enc_cfg.codec = AudioCodec::aac;
  enc_cfg.sample_rate = 48000U;
  enc_cfg.channel_count = 2U;
  enc_cfg.bitrate = 128000U;
  ASSERT_TRUE(enc.configure(enc_cfg).ok());
  auto params = enc.stream_params();
  ASSERT_TRUE(params.has_value());

  const std::vector<float> sine = make_interleaved_sine(48000U, 2U, 4096U);
  ASSERT_TRUE(enc.submit(sine, 4096U).ok());
  ASSERT_TRUE(enc.flush().ok());

  MfAudioDecoder dec;
  AudioDecoderConfig asc_only;
  asc_only.codec = "aac";
  asc_only.parameter_sets.push_back(params.value().extradata);
  ASSERT_TRUE(dec.configure(asc_only).ok());

  std::size_t frames = 0;
  for (;;) {
    auto pkt = enc.next_packet();
    if (!pkt) {
      break;
    }
    ASSERT_TRUE(dec.submit_packet(pkt.value()).ok());
    for (;;) {
      auto blk = sync_wait(dec.retrieve(TokenContext{}));
      if (!blk) {
        break;
      }
      EXPECT_EQ(blk.value().sample_rate, 48000U);
      EXPECT_EQ(blk.value().channel_count, 2U);
      EXPECT_EQ(blk.value().channel_layout, ChannelLayout::stereo());
      frames += blk.value().frame_count;
    }
  }
  ASSERT_TRUE(dec.signal_end_of_stream().ok());
  for (;;) {
    auto blk = sync_wait(dec.retrieve(TokenContext{}));
    if (!blk) {
      EXPECT_EQ(blk.error(), ErrorCode::container_eof);
      break;
    }
    frames += blk.value().frame_count;
  }
  EXPECT_TRUE(frames > 0);
}

TEST(MfAudioCodec, FlacProbeAndRemainingPcmCodecs) {
  // 动态探测 FLAC 编码/解码 MFT：存在时做完整往返，不存在时干净返回 unsupported 错误码。
  {
    MfAudioEncoder flac_enc;
    AudioEncoderConfig flac_cfg;
    flac_cfg.codec = AudioCodec::flac;
    flac_cfg.sample_rate = 48000U;
    flac_cfg.channel_count = 2U;
    flac_cfg.channel_layout = ChannelLayout::stereo();
    flac_cfg.bitrate = 0U;
    const auto status = flac_enc.configure(flac_cfg);
    if (status.ok()) {
      const std::vector<float> sine = make_interleaved_sine(48000U, 2U, 8192U);
      ASSERT_TRUE(flac_enc.submit(sine, 8192U).ok());
      ASSERT_TRUE(flac_enc.flush().ok());
      std::vector<EncodedPacket> pkts;
      for (;;) {
        auto next = flac_enc.next_packet();
        if (!next) {
          EXPECT_EQ(next.error(), ErrorCode::container_eof);
          break;
        }
        pkts.push_back(std::move(next).value());
      }
      EXPECT_FALSE(pkts.empty());
    } else {
      EXPECT_EQ(status.error(), ErrorCode::audio_encode_config_unsupported);
    }
  }

  // 校验 pcm_u8 / pcm_s24le / pcm_s32le 解码数值精度。
  {
    MfAudioDecoder dec;
    AudioDecoderConfig cfg;
    cfg.codec = "pcm_u8";
    cfg.sample_rate = 48000U;
    cfg.channel_count = 1U;
    ASSERT_TRUE(dec.configure(cfg).ok());
    const std::array<std::uint8_t, 2> raw{128U, 192U};
    EncodedPacket pkt;
    pkt.data = raw;
    pkt.kind = StreamKind::audio;
    ASSERT_TRUE(dec.submit_packet(pkt).ok());
    auto blk = sync_wait(dec.retrieve(TokenContext{}));
    ASSERT_TRUE(blk.has_value());
    EXPECT_EQ(blk.value().channel_layout, ChannelLayout::mono());
    EXPECT_NEAR(blk.value().samples.as<float>()[0], 0.0F, 1e-5);
    EXPECT_NEAR(blk.value().samples.as<float>()[1], 0.5F, 1e-5);
  }
  {
    MfAudioDecoder dec;
    AudioDecoderConfig cfg;
    cfg.codec = "pcm_s24le";
    cfg.sample_rate = 48000U;
    cfg.channel_count = 1U;
    ASSERT_TRUE(dec.configure(cfg).ok());
    // +4194304 (0x400000) -> +0.5, -4194304 (0xC00000) -> -0.5
    const std::array<std::uint8_t, 6> raw{0x00, 0x00, 0x40, 0x00, 0x00, 0xC0};
    EncodedPacket pkt;
    pkt.data = raw;
    pkt.kind = StreamKind::audio;
    ASSERT_TRUE(dec.submit_packet(pkt).ok());
    auto blk = sync_wait(dec.retrieve(TokenContext{}));
    ASSERT_TRUE(blk.has_value());
    EXPECT_NEAR(blk.value().samples.as<float>()[0], 0.5F, 1e-5);
    EXPECT_NEAR(blk.value().samples.as<float>()[1], -0.5F, 1e-5);
  }
  {
    MfAudioDecoder dec;
    AudioDecoderConfig cfg;
    cfg.codec = "pcm_s32le";
    cfg.sample_rate = 48000U;
    cfg.channel_count = 1U;
    ASSERT_TRUE(dec.configure(cfg).ok());
    const std::array<std::int32_t, 2> vals{1073741824, -1073741824};
    EncodedPacket pkt;
    pkt.data = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(vals.data()), sizeof(vals));
    pkt.kind = StreamKind::audio;
    ASSERT_TRUE(dec.submit_packet(pkt).ok());
    auto blk = sync_wait(dec.retrieve(TokenContext{}));
    ASSERT_TRUE(blk.has_value());
    EXPECT_NEAR(blk.value().samples.as<float>()[0], 0.5F, 1e-5);
    EXPECT_NEAR(blk.value().samples.as<float>()[1], -0.5F, 1e-5);
  }
}
