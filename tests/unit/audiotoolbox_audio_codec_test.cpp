// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <CoreAudio/CoreAudioTypes.h>

#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "support/test_framework.hpp"
#include "yacut/core/audio_layout.hpp"
#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/runtime/request.hpp"
#include "yacut/hal/audio_decoder.hpp"
#include "yacut/hal/audio_encoder.hpp"
#include "yacut/hal/encoded_packet.hpp"
#include "yacut/hal/muxer.hpp"
#include "yacut/platform/apple/apple_audio_layout.hpp"
#include "yacut/platform/apple/apple_backends.hpp"
#include "yacut/platform/apple/audiotoolbox_audio_decoder.hpp"
#include "yacut/platform/apple/audiotoolbox_audio_encoder.hpp"

namespace {

using yacut::core::BackendKind;
using yacut::core::BackendRegistry;
using yacut::core::ChannelLayout;
using yacut::core::ErrorCode;
using yacut::core::TokenContext;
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
using yacut::platform::apple::AudioToolboxAudioDecoder;
using yacut::platform::apple::AudioToolboxAudioEncoder;
using yacut::platform::apple::build_esds_from_asc;
using yacut::platform::apple::extract_asc_from_esds;
using yacut::platform::apple::from_apple_channel_layout;
using yacut::platform::apple::kAudioToolboxAudioDecoderName;
using yacut::platform::apple::kAudioToolboxAudioEncoderName;
using yacut::platform::apple::parse_aac_asc;
using yacut::platform::apple::register_apple_backends;
using yacut::platform::apple::to_apple_channel_layout;

constexpr double kTwoPi = 6.28318530717958647692;

std::vector<float> make_sine_interleaved(std::uint32_t sample_rate, std::uint32_t channels,
                                         std::size_t frames) {
  std::vector<float> samples(frames * static_cast<std::size_t>(channels), 0.0F);
  for (std::size_t f = 0; f < frames; ++f) {
    const double t = static_cast<double>(f) / static_cast<double>(sample_rate);
    for (std::uint32_t c = 0; c < channels; ++c) {
      const double freq = 220.0 * static_cast<double>(c + 1);
      samples[f * static_cast<std::size_t>(channels) + static_cast<std::size_t>(c)] =
          static_cast<float>(0.35 * std::sin(kTwoPi * freq * t));
    }
  }
  return samples;
}

void encode_all(AudioToolboxAudioEncoder& encoder, std::span<const float> pcm, std::size_t frames,
                std::vector<EncodedPacket>& packets) {
  packets.clear();
  const std::size_t channels = pcm.size() / frames;
  constexpr std::size_t kChunkFrames = 1024;
  std::size_t offset = 0;
  while (offset < frames) {
    const std::size_t chunk = std::min(kChunkFrames, frames - offset);
    const auto status = encoder.submit(pcm.subspan(offset * channels, chunk * channels), chunk);
    EXPECT_TRUE(status.ok());
    offset += chunk;
    for (;;) {
      auto next = encoder.next_packet();
      if (!next) {
        EXPECT_EQ(next.error(), ErrorCode::not_ready);
        break;
      }
      packets.push_back(std::move(next).value());
    }
  }
  EXPECT_TRUE(encoder.flush().ok());
  for (;;) {
    auto next = encoder.next_packet();
    if (!next) {
      EXPECT_EQ(next.error(), ErrorCode::container_eof);
      break;
    }
    packets.push_back(std::move(next).value());
  }
}

void decode_all(AudioToolboxAudioDecoder& decoder, std::span<const EncodedPacket> packets,
                std::vector<AudioDecodedBlock>& blocks) {
  blocks.clear();
  for (const EncodedPacket& pkt : packets) {
    EXPECT_TRUE(decoder.submit_packet(pkt).ok());
    for (;;) {
      auto res = yacut::core::sync_wait(decoder.retrieve(TokenContext{}));
      if (!res) {
        EXPECT_EQ(res.error(), ErrorCode::not_ready);
        break;
      }
      blocks.push_back(std::move(res).value());
    }
  }
  EXPECT_TRUE(decoder.signal_end_of_stream().ok());
  for (;;) {
    auto res = yacut::core::sync_wait(decoder.retrieve(TokenContext{}));
    if (!res) {
      EXPECT_EQ(res.error(), ErrorCode::container_eof);
      break;
    }
    blocks.push_back(std::move(res).value());
  }
}

}  // namespace

TEST(AudioToolboxAudioCodec, EsdsAscBuilderAndParserRoundTrip) {
  // AAC-LC 48kHz stereo: objectType=2 (00010), srIdx=3 (0011), chCfg=2 (0010) -> 0x11 0x90
  const std::vector<std::uint8_t> asc_stereo = {0x11U, 0x90U};
  const std::vector<std::uint8_t> esds = build_esds_from_asc(asc_stereo, 192000U, 192000U);
  ASSERT_FALSE(esds.empty());
  EXPECT_EQ(esds[0], static_cast<std::uint8_t>(0x03U));

  const std::vector<std::uint8_t> extracted = extract_asc_from_esds(esds);
  EXPECT_TRUE(extracted == asc_stereo);

  // AAC-LC 48kHz 5.1: objectType=2, srIdx=3, chCfg=6 -> 0x11 0xB0
  const std::vector<std::uint8_t> asc_51 = {0x11U, 0xB0U};
  EXPECT_TRUE(extract_asc_from_esds(build_esds_from_asc(asc_51, 384000U, 384000U)) == asc_51);

  // 非 0x03 开头的裸 ASC 必须原样透传。
  EXPECT_TRUE(extract_asc_from_esds(asc_stereo) == asc_stereo);

  // 兼容 Apple 4 字节 0x80 填充可扩展长度与 fullbox 4 字节前导零。
  const std::vector<std::uint8_t> apple_padded_esds = {
      0x00U, 0x00U, 0x00U, 0x00U,  // fullbox version/flags
      0x03U, 0x80U, 0x80U, 0x80U, 0x22U,  // ES_Descriptor, len=34
      0x00U, 0x00U, 0x00U,                // ES_ID + flags
      0x04U, 0x80U, 0x80U, 0x80U, 0x14U,  // DecoderConfigDescriptor, len=20
      0x40U, 0x15U, 0x00U, 0x00U, 0x00U,  // objType + streamType + bufferSizeDB
      0x00U, 0x02U, 0xEEU, 0x00U,         // maxBitrate = 192000
      0x00U, 0x02U, 0xEEU, 0x00U,         // avgBitrate = 192000
      0x05U, 0x80U, 0x80U, 0x80U, 0x02U,  // DecoderSpecificInfo, len=2
      0x11U, 0x90U,                       // raw ASC
      0x06U, 0x80U, 0x80U, 0x80U, 0x01U,  // SLConfigDescriptor, len=1
      0x02U,
  };
  EXPECT_TRUE(extract_asc_from_esds(apple_padded_esds) == asc_stereo);

  const auto parsed_stereo = parse_aac_asc(asc_stereo);
  EXPECT_TRUE(parsed_stereo.valid);
  EXPECT_EQ(parsed_stereo.sample_rate, 48000U);
  EXPECT_EQ(parsed_stereo.channel_count, 2U);
  EXPECT_EQ(parsed_stereo.channel_layout, ChannelLayout::stereo());

  const auto parsed_51 = parse_aac_asc(asc_51);
  EXPECT_TRUE(parsed_51.valid);
  EXPECT_EQ(parsed_51.sample_rate, 48000U);
  EXPECT_EQ(parsed_51.channel_count, 6U);
  EXPECT_EQ(parsed_51.channel_layout, ChannelLayout::surround_5_1());
}

TEST(AudioToolboxAudioCodec, ChannelLayoutRoundTripAndStandardTags) {
  const std::array<ChannelLayout, 10> presets = {
      ChannelLayout::mono(),
      ChannelLayout::stereo(),
      ChannelLayout::layout_2_1(),
      ChannelLayout::layout_3_0(),
      ChannelLayout::quad(),
      ChannelLayout::surround_4_0(),
      ChannelLayout::surround_5_0(),
      ChannelLayout::surround_5_1(),
      ChannelLayout::surround_5_1_side(),
      ChannelLayout::surround_7_1(),
  };

  for (const ChannelLayout& layout : presets) {
    const AudioChannelLayout acl = to_apple_channel_layout(layout);
    EXPECT_EQ(acl.mChannelLayoutTag, kAudioChannelLayoutTag_UseChannelBitmap);
    EXPECT_EQ(static_cast<std::uint64_t>(acl.mChannelBitmap), layout.effective_mask());
    const ChannelLayout restored = from_apple_channel_layout(&acl, layout.channels);
    EXPECT_EQ(restored, layout);
  }

  auto from_tag = [](AudioChannelLayoutTag tag, std::uint32_t fallback) {
    AudioChannelLayout acl{};
    acl.mChannelLayoutTag = tag;
    return from_apple_channel_layout(&acl, fallback);
  };

  EXPECT_EQ(from_tag(kAudioChannelLayoutTag_Mono, 1), ChannelLayout::mono());
  EXPECT_EQ(from_tag(kAudioChannelLayoutTag_Stereo, 2), ChannelLayout::stereo());
  EXPECT_EQ(from_tag(kAudioChannelLayoutTag_MPEG_3_0_A, 3), ChannelLayout::layout_3_0());
  EXPECT_EQ(from_tag(kAudioChannelLayoutTag_Quadraphonic, 4), ChannelLayout::quad());
  EXPECT_EQ(from_tag(kAudioChannelLayoutTag_MPEG_5_0_A, 5), ChannelLayout::surround_5_0());
  EXPECT_EQ(from_tag(kAudioChannelLayoutTag_MPEG_5_1_A, 6), ChannelLayout::surround_5_1());
  EXPECT_EQ(from_tag(kAudioChannelLayoutTag_MPEG_5_1_D, 6), ChannelLayout::surround_5_1());
  EXPECT_EQ(from_tag(kAudioChannelLayoutTag_ITU_3_2_1, 6), ChannelLayout::surround_5_1());
  EXPECT_EQ(from_tag(kAudioChannelLayoutTag_MPEG_7_1_C, 8), ChannelLayout::surround_7_1());
  EXPECT_EQ(from_tag(kAudioChannelLayoutTag_MPEG_7_1_A, 8).channels, 8U);
  EXPECT_TRUE(from_tag(kAudioChannelLayoutTag_MPEG_7_1_A, 8).valid());

  const ChannelLayout discrete =
      from_tag(kAudioChannelLayoutTag_DiscreteInOrder | 10U, 10U);
  EXPECT_EQ(discrete.channels, 10U);
  EXPECT_EQ(discrete.mask, 0ULL);
}

TEST(AudioToolboxAudioCodec, UnsupportedCodecsAndBackendRegistration) {
  AudioToolboxAudioDecoder decoder;
  EXPECT_EQ(decoder.query_capabilities().name, kAudioToolboxAudioDecoderName);
  EXPECT_TRUE(decoder.query_capabilities().hardware_or_platform);

  EXPECT_EQ(decoder.configure(AudioDecoderConfig{}).error(), ErrorCode::invalid_argument);

  for (const char* unsupported : {"vorbis", "dts", "wmav2", "unknown_codec"}) {
    AudioDecoderConfig cfg;
    cfg.codec = unsupported;
    cfg.sample_rate = 48000;
    cfg.channel_count = 2;
    EXPECT_EQ(decoder.configure(cfg).error(), ErrorCode::unsupported_format);
  }

  AudioToolboxAudioEncoder encoder;
  EXPECT_EQ(encoder.backend_name(), kAudioToolboxAudioEncoderName);

  for (AudioCodec unsupported : {AudioCodec::mp3, AudioCodec::pcm_s16le, AudioCodec::pcm_f32le}) {
    AudioEncoderConfig cfg;
    cfg.codec = unsupported;
    cfg.sample_rate = 48000;
    cfg.channel_count = 2;
    cfg.bitrate = 192000;
    EXPECT_EQ(encoder.configure(cfg).error(), ErrorCode::audio_encode_config_unsupported);
  }

  BackendRegistry registry;
  ASSERT_TRUE(register_apple_backends(registry).ok());
  EXPECT_TRUE(registry.supports(BackendKind::audio_decoder, kAudioToolboxAudioDecoderName));
  EXPECT_TRUE(registry.supports(BackendKind::audio_encoder, kAudioToolboxAudioEncoderName));

  auto created_dec = registry.create(BackendKind::audio_decoder, kAudioToolboxAudioDecoderName);
  ASSERT_TRUE(created_dec.has_value());
  auto* dec_backend = dynamic_cast<AudioDecoderBackend*>(created_dec.value().get());
  ASSERT_TRUE(dec_backend != nullptr);
  EXPECT_TRUE(dec_backend->decoder() != nullptr);

  auto created_enc = registry.create(BackendKind::audio_encoder, kAudioToolboxAudioEncoderName);
  ASSERT_TRUE(created_enc.has_value());
  auto* enc_backend = dynamic_cast<AudioEncoderBackend*>(created_enc.value().get());
  ASSERT_TRUE(enc_backend != nullptr);
  EXPECT_TRUE(enc_backend->encoder() != nullptr);
}

TEST(AudioToolboxAudioCodec, AacLcEncodeDecodeRoundTripStereo48k) {
  constexpr std::uint32_t kSampleRate = 48000;
  constexpr std::uint32_t kChannels = 2;
  constexpr std::size_t kFrames = 24000;  // 0.5 秒

  AudioToolboxAudioEncoder encoder;
  AudioEncoderConfig enc_cfg;
  enc_cfg.codec = AudioCodec::aac;
  enc_cfg.sample_rate = kSampleRate;
  enc_cfg.channel_count = kChannels;
  enc_cfg.channel_layout = ChannelLayout::stereo();
  enc_cfg.bitrate = 192000;
  ASSERT_TRUE(encoder.configure(enc_cfg).ok());

  const auto params = encoder.stream_params();
  ASSERT_TRUE(params.has_value());
  EXPECT_EQ(params.value().codec, AudioCodec::aac);
  EXPECT_EQ(params.value().sample_rate, kSampleRate);
  EXPECT_EQ(params.value().channel_count, kChannels);
  EXPECT_EQ(params.value().channel_layout, ChannelLayout::stereo());
  EXPECT_FALSE(params.value().extradata.empty());
  EXPECT_NE(params.value().extradata[0], static_cast<std::uint8_t>(0x03U));
  EXPECT_TRUE(params.value().frame_duration.count() > 0);

  const std::vector<float> pcm = make_sine_interleaved(kSampleRate, kChannels, kFrames);
  std::vector<EncodedPacket> packets;
  encode_all(encoder, pcm, kFrames, packets);
  ASSERT_FALSE(packets.empty());

  std::int64_t prev_raw_pts = -1;
  for (const EncodedPacket& pkt : packets) {
    EXPECT_EQ(pkt.kind, StreamKind::audio);
    EXPECT_TRUE(pkt.owner != nullptr);
    EXPECT_FALSE(pkt.data.empty());
    EXPECT_TRUE(pkt.has_rational_timestamps());
    EXPECT_EQ(pkt.time_base_num, 1U);
    EXPECT_EQ(pkt.time_base_den, kSampleRate);
    EXPECT_TRUE(pkt.raw_pts > prev_raw_pts);
    EXPECT_TRUE(pkt.raw_duration > 0);
    prev_raw_pts = pkt.raw_pts;
  }

  AudioDecoderConfig dec_cfg;
  dec_cfg.codec = "aac";
  dec_cfg.sample_rate = kSampleRate;
  dec_cfg.channel_count = kChannels;
  dec_cfg.channel_layout = ChannelLayout::stereo();
  dec_cfg.parameter_sets.push_back(params.value().extradata);

  AudioToolboxAudioDecoder decoder;
  ASSERT_TRUE(decoder.configure(dec_cfg).ok());

  std::vector<AudioDecodedBlock> blocks;
  decode_all(decoder, packets, blocks);
  ASSERT_FALSE(blocks.empty());

  std::size_t total_frames = 0;
  double energy_sum = 0.0;
  for (const AudioDecodedBlock& block : blocks) {
    EXPECT_TRUE(block.samples.valid());
    EXPECT_EQ(block.sample_rate, kSampleRate);
    EXPECT_EQ(block.channel_count, kChannels);
    EXPECT_EQ(block.channel_layout, ChannelLayout::stereo());
    EXPECT_TRUE(block.frame_count > 0);
    const float* data = block.samples.as<float>();
    const std::size_t total_samples = static_cast<std::size_t>(block.channel_count) * block.frame_count;
    for (std::size_t i = 0; i < total_samples; ++i) {
      EXPECT_TRUE(std::isfinite(data[i]));
      energy_sum += static_cast<double>(data[i]) * static_cast<double>(data[i]);
    }
    total_frames += block.frame_count;
  }
  EXPECT_NEAR(static_cast<double>(total_frames), static_cast<double>(kFrames), 4096.0);
  EXPECT_TRUE(energy_sum > 10.0);

  // 验证 flush 后可复用解码会话。
  ASSERT_TRUE(decoder.flush().ok());
  std::vector<AudioDecodedBlock> again;
  decode_all(decoder, packets, again);
  EXPECT_FALSE(again.empty());
}

TEST(AudioToolboxAudioCodec, AacLcEncodeDecodeRoundTrip51Surround) {
  constexpr std::uint32_t kSampleRate = 48000;
  constexpr std::uint32_t kChannels = 6;
  constexpr std::size_t kFrames = 24000;

  AudioToolboxAudioEncoder encoder;
  AudioEncoderConfig enc_cfg;
  enc_cfg.codec = AudioCodec::aac;
  enc_cfg.sample_rate = kSampleRate;
  enc_cfg.channel_count = kChannels;
  enc_cfg.channel_layout = ChannelLayout::surround_5_1();
  enc_cfg.bitrate = 384000;
  ASSERT_TRUE(encoder.configure(enc_cfg).ok());

  const auto params = encoder.stream_params();
  ASSERT_TRUE(params.has_value());
  EXPECT_EQ(params.value().channel_count, kChannels);
  EXPECT_EQ(params.value().channel_layout, ChannelLayout::surround_5_1());
  EXPECT_FALSE(params.value().extradata.empty());

  const std::vector<float> pcm = make_sine_interleaved(kSampleRate, kChannels, kFrames);
  std::vector<EncodedPacket> packets;
  encode_all(encoder, pcm, kFrames, packets);
  ASSERT_FALSE(packets.empty());

  AudioDecoderConfig dec_cfg;
  dec_cfg.codec = "aac";
  dec_cfg.sample_rate = kSampleRate;
  dec_cfg.channel_count = kChannels;
  dec_cfg.channel_layout = ChannelLayout::surround_5_1();
  dec_cfg.parameter_sets.push_back(params.value().extradata);

  AudioToolboxAudioDecoder decoder;
  ASSERT_TRUE(decoder.configure(dec_cfg).ok());

  std::vector<AudioDecodedBlock> blocks;
  decode_all(decoder, packets, blocks);
  ASSERT_FALSE(blocks.empty());

  std::size_t total_frames = 0;
  for (const AudioDecodedBlock& block : blocks) {
    EXPECT_EQ(block.sample_rate, kSampleRate);
    EXPECT_EQ(block.channel_count, kChannels);
    EXPECT_EQ(block.channel_layout, ChannelLayout::surround_5_1());
    total_frames += block.frame_count;
  }
  EXPECT_NEAR(static_cast<double>(total_frames), static_cast<double>(kFrames), 4096.0);
}

TEST(AudioToolboxAudioCodec, AlacAndFlacRoundTrip) {
  constexpr std::uint32_t kSampleRate = 48000;
  constexpr std::uint32_t kChannels = 2;
  constexpr std::size_t kFrames = 12288;  // 3 * 4096

  struct Case {
    AudioCodec enc_codec;
    const char* dec_codec;
  };
  const std::array<Case, 2> cases = {{
      {AudioCodec::alac, "alac"},
      {AudioCodec::flac, "flac"},
  }};

  const std::vector<float> pcm = make_sine_interleaved(kSampleRate, kChannels, kFrames);

  for (const Case& c : cases) {
    AudioToolboxAudioEncoder encoder;
    AudioEncoderConfig enc_cfg;
    enc_cfg.codec = c.enc_codec;
    enc_cfg.sample_rate = kSampleRate;
    enc_cfg.channel_count = kChannels;
    enc_cfg.channel_layout = ChannelLayout::stereo();
    enc_cfg.bitrate = 0;
    ASSERT_TRUE(encoder.configure(enc_cfg).ok());

    const auto params = encoder.stream_params();
    ASSERT_TRUE(params.has_value());
    EXPECT_EQ(params.value().codec, c.enc_codec);
    EXPECT_EQ(params.value().sample_rate, kSampleRate);
    EXPECT_EQ(params.value().channel_count, kChannels);
    EXPECT_EQ(params.value().channel_layout, ChannelLayout::stereo());

    std::vector<EncodedPacket> packets;
    encode_all(encoder, pcm, kFrames, packets);
    ASSERT_FALSE(packets.empty());

    AudioDecoderConfig dec_cfg;
    dec_cfg.codec = c.dec_codec;
    dec_cfg.sample_rate = kSampleRate;
    dec_cfg.channel_count = kChannels;
    dec_cfg.channel_layout = ChannelLayout::stereo();
    if (!params.value().extradata.empty()) {
      dec_cfg.parameter_sets.push_back(params.value().extradata);
    }

    AudioToolboxAudioDecoder decoder;
    ASSERT_TRUE(decoder.configure(dec_cfg).ok());

    std::vector<AudioDecodedBlock> blocks;
    decode_all(decoder, packets, blocks);
    ASSERT_FALSE(blocks.empty());

    std::size_t total_frames = 0;
    double energy_sum = 0.0;
    for (const AudioDecodedBlock& block : blocks) {
      EXPECT_EQ(block.sample_rate, kSampleRate);
      EXPECT_EQ(block.channel_count, kChannels);
      EXPECT_EQ(block.channel_layout, ChannelLayout::stereo());
      const float* data = block.samples.as<float>();
      const std::size_t count = static_cast<std::size_t>(block.channel_count) * block.frame_count;
      for (std::size_t i = 0; i < count; ++i) {
        EXPECT_TRUE(std::isfinite(data[i]));
        energy_sum += static_cast<double>(data[i]) * static_cast<double>(data[i]);
      }
      total_frames += block.frame_count;
    }
    EXPECT_EQ(total_frames, kFrames);
    EXPECT_TRUE(energy_sum > 10.0);
  }
}

TEST(AudioToolboxAudioCodec, PcmDirectDecodeHandlesSkipSamplesAndDiscard) {
  constexpr std::uint32_t kSampleRate = 48000;
  constexpr std::uint32_t kChannels = 2;
  constexpr std::size_t kFrames = 16;

  AudioDecoderConfig cfg;
  cfg.codec = "pcm_f32le";
  cfg.sample_rate = kSampleRate;
  cfg.channel_count = kChannels;
  cfg.channel_layout = ChannelLayout::stereo();

  AudioToolboxAudioDecoder decoder;
  ASSERT_TRUE(decoder.configure(cfg).ok());

  std::vector<float> interleaved(kFrames * kChannels);
  for (std::size_t f = 0; f < kFrames; ++f) {
    interleaved[f * 2] = static_cast<float>(f) * 0.05F;
    interleaved[f * 2 + 1] = -static_cast<float>(f) * 0.05F;
  }
  const std::span<const std::uint8_t> raw_bytes(
      reinterpret_cast<const std::uint8_t*>(interleaved.data()),
      interleaved.size() * sizeof(float));

  // 第一个包带 is_discard=true，不得产出。
  EncodedPacket discard_pkt;
  discard_pkt.kind = StreamKind::audio;
  discard_pkt.data = raw_bytes;
  discard_pkt.is_discard = true;
  ASSERT_TRUE(decoder.submit_packet(discard_pkt).ok());

  // 第二个包带 skip_samples=4, discard_padding=2 -> 应仅产出 10 帧（原始下标 4..13）。
  std::array<std::uint8_t, 10> skip_sd{};
  skip_sd[0] = 4U;  // skip_samples = 4 (LE32)
  skip_sd[4] = 2U;  // discard_padding = 2 (LE32)
  const std::array<SideDataEntry, 1> sd_entries = {{{SideDataType::skip_samples, skip_sd}}};

  EncodedPacket keep_pkt;
  keep_pkt.kind = StreamKind::audio;
  keep_pkt.data = raw_bytes;
  keep_pkt.pts = std::chrono::milliseconds(100);
  keep_pkt.dts = keep_pkt.pts;
  keep_pkt.side_data = sd_entries;
  ASSERT_TRUE(decoder.submit_packet(keep_pkt).ok());

  auto decoded = yacut::core::sync_wait(decoder.retrieve(TokenContext{}));
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded.value().frame_count, static_cast<std::size_t>(10));
  EXPECT_EQ(decoded.value().channel_count, kChannels);
  EXPECT_EQ(decoded.value().channel_layout, ChannelLayout::stereo());

  const float* planes = decoded.value().samples.as<float>();
  EXPECT_NEAR(planes[0], 4.0F * 0.05F, 1e-6);
  EXPECT_NEAR(planes[10], -4.0F * 0.05F, 1e-6);
  EXPECT_TRUE(decoded.value().pts > std::chrono::milliseconds(100));
}
