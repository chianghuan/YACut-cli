// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

#include "yacut/core/audio_layout.hpp"
#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/runtime/audio_request.hpp"
#include "yacut/hal/audio_decoder.hpp"
#include "yacut/hal/audio_encoder.hpp"
#include "yacut/hal/audio_output.hpp"
#include "yacut/hal/muxer.hpp"
#include "support/test_framework.hpp"

namespace {

using yacut::core::AudioFormat;
using yacut::core::BackendKind;
using yacut::core::ChannelLayout;
using yacut::core::ErrorCode;
using yacut::core::Expected;
using yacut::core::Status;
using yacut::core::Task;
using yacut::core::TokenContext;
namespace cb = yacut::core::channel_bit;

class StubAudioDecoder final : public yacut::hal::IAudioDecoder {
 public:
  yacut::hal::AudioDecoderCapabilities query_capabilities() const noexcept override {
    return {"stub_audio_dec", false};
  }
  Status configure(const yacut::hal::AudioDecoderConfig&) override { return {}; }
  Status submit_packet(const yacut::hal::EncodedPacket&) override { return {}; }
  Task<Expected<yacut::hal::AudioDecodedBlock>> retrieve(const TokenContext&) override {
    co_return ErrorCode::not_ready;
  }
  Status flush() override { return {}; }
};

class StubAudioEncoder final : public yacut::hal::IAudioEncoder {
 public:
  Status configure(const yacut::hal::AudioEncoderConfig&, const TokenContext&) override {
    return {};
  }
  Expected<yacut::hal::AudioStreamParams> stream_params() const override {
    return yacut::hal::AudioStreamParams{};
  }
  Status submit(std::span<const float>, std::size_t, const TokenContext&) override { return {}; }
  Expected<yacut::hal::EncodedPacket> next_packet(const TokenContext&) override {
    return ErrorCode::not_ready;
  }
  Status flush(const TokenContext&) override { return {}; }
  Status reset(const TokenContext&) noexcept override { return {}; }
  void close() noexcept override {}
  std::string_view backend_name() const noexcept override { return "stub_audio_enc"; }
};

}  // namespace

TEST(AudioLayout, SpeakerBitmaskConstantsMatchSmpteWaveFfmpeg) {
  EXPECT_EQ(cb::front_left, 1ULL << 0);
  EXPECT_EQ(cb::front_right, 1ULL << 1);
  EXPECT_EQ(cb::front_center, 1ULL << 2);
  EXPECT_EQ(cb::low_frequency, 1ULL << 3);
  EXPECT_EQ(cb::back_left, 1ULL << 4);
  EXPECT_EQ(cb::back_right, 1ULL << 5);
  EXPECT_EQ(cb::front_left_of_center, 1ULL << 6);
  EXPECT_EQ(cb::front_right_of_center, 1ULL << 7);
  EXPECT_EQ(cb::back_center, 1ULL << 8);
  EXPECT_EQ(cb::side_left, 1ULL << 9);
  EXPECT_EQ(cb::side_right, 1ULL << 10);
  EXPECT_EQ(cb::top_center, 1ULL << 11);
  EXPECT_EQ(cb::top_front_left, 1ULL << 12);
  EXPECT_EQ(cb::top_front_center, 1ULL << 13);
  EXPECT_EQ(cb::top_front_right, 1ULL << 14);
  EXPECT_EQ(cb::top_back_left, 1ULL << 15);
  EXPECT_EQ(cb::top_back_center, 1ULL << 16);
  EXPECT_EQ(cb::top_back_right, 1ULL << 17);
}

TEST(AudioLayout, PresetsHaveExpectedChannelsMasksAndNames) {
  const auto mono = ChannelLayout::mono();
  EXPECT_EQ(mono.channels, 1U);
  EXPECT_EQ(mono.mask, cb::front_center);
  EXPECT_TRUE(mono.valid());
  EXPECT_FALSE(mono.unspecified());
  EXPECT_EQ(mono.effective_mask(), cb::front_center);
  EXPECT_EQ(mono.name(), std::string_view("mono"));

  const auto stereo = ChannelLayout::stereo();
  EXPECT_EQ(stereo.channels, 2U);
  EXPECT_EQ(stereo.mask, cb::front_left | cb::front_right);
  EXPECT_TRUE(stereo.valid());
  EXPECT_EQ(stereo.name(), std::string_view("stereo"));

  const auto l21 = ChannelLayout::layout_2_1();
  EXPECT_EQ(l21.channels, 3U);
  EXPECT_EQ(l21.mask, cb::front_left | cb::front_right | cb::low_frequency);
  EXPECT_TRUE(l21.valid());
  EXPECT_EQ(l21.name(), std::string_view("2.1"));

  const auto l30 = ChannelLayout::layout_3_0();
  EXPECT_EQ(l30.channels, 3U);
  EXPECT_EQ(l30.mask, cb::front_left | cb::front_right | cb::front_center);
  EXPECT_TRUE(l30.valid());
  EXPECT_EQ(l30.name(), std::string_view("3.0"));

  const auto quad = ChannelLayout::quad();
  EXPECT_EQ(quad.channels, 4U);
  EXPECT_EQ(quad.mask, cb::front_left | cb::front_right | cb::back_left | cb::back_right);
  EXPECT_TRUE(quad.valid());
  EXPECT_EQ(quad.name(), std::string_view("quad"));

  const auto s40 = ChannelLayout::surround_4_0();
  EXPECT_EQ(s40.channels, 4U);
  EXPECT_EQ(s40.mask, cb::front_left | cb::front_right | cb::front_center | cb::back_center);
  EXPECT_TRUE(s40.valid());
  EXPECT_EQ(s40.name(), std::string_view("4.0"));

  const auto s50 = ChannelLayout::surround_5_0();
  EXPECT_EQ(s50.channels, 5U);
  EXPECT_EQ(s50.mask, cb::front_left | cb::front_right | cb::front_center | cb::back_left |
                          cb::back_right);
  EXPECT_TRUE(s50.valid());
  EXPECT_EQ(s50.name(), std::string_view("5.0"));

  const auto s51 = ChannelLayout::surround_5_1();
  EXPECT_EQ(s51.channels, 6U);
  EXPECT_EQ(s51.mask, cb::front_left | cb::front_right | cb::front_center | cb::low_frequency |
                          cb::back_left | cb::back_right);
  EXPECT_TRUE(s51.valid());
  EXPECT_EQ(s51.name(), std::string_view("5.1"));

  const auto s51s = ChannelLayout::surround_5_1_side();
  EXPECT_EQ(s51s.channels, 6U);
  EXPECT_EQ(s51s.mask, cb::front_left | cb::front_right | cb::front_center | cb::low_frequency |
                           cb::side_left | cb::side_right);
  EXPECT_TRUE(s51s.valid());
  EXPECT_EQ(s51s.name(), std::string_view("5.1(side)"));
  EXPECT_TRUE(s51 != s51s);

  const auto s71 = ChannelLayout::surround_7_1();
  EXPECT_EQ(s71.channels, 8U);
  EXPECT_EQ(s71.mask, cb::front_left | cb::front_right | cb::front_center | cb::low_frequency |
                          cb::back_left | cb::back_right | cb::side_left | cb::side_right);
  EXPECT_TRUE(s71.valid());
  EXPECT_EQ(s71.name(), std::string_view("7.1"));
}

TEST(AudioLayout, FromMaskAndDefaultForChannelsAndValidation) {
  const ChannelLayout empty{};
  EXPECT_TRUE(empty.unspecified());
  EXPECT_FALSE(empty.valid());
  EXPECT_EQ(empty.effective_mask(), 0ULL);
  EXPECT_EQ(empty.name(), std::string_view("unspecified"));

  const ChannelLayout from_zero = ChannelLayout::from_mask(0);
  EXPECT_EQ(from_zero, empty);

  const ChannelLayout custom = ChannelLayout::from_mask(cb::front_left | cb::front_right |
                                                        cb::top_front_left | cb::top_front_right);
  EXPECT_EQ(custom.channels, 4U);
  EXPECT_TRUE(custom.valid());
  EXPECT_FALSE(custom.unspecified());
  EXPECT_EQ(custom.name(), std::string_view("custom"));

  // Unspecified mask with valid channel count resolves via effective_mask().
  const ChannelLayout implicit_51{6, 0};
  EXPECT_TRUE(implicit_51.valid());
  EXPECT_FALSE(implicit_51.unspecified());
  EXPECT_EQ(implicit_51.effective_mask(), ChannelLayout::surround_5_1().mask);
  EXPECT_EQ(implicit_51.name(), std::string_view("5.1"));

  // Mismatched channel count and mask popcount is invalid.
  const ChannelLayout mismatched{2, cb::front_center};
  EXPECT_FALSE(mismatched.valid());
  EXPECT_FALSE(mismatched.unspecified());
  EXPECT_EQ(mismatched.name(), std::string_view("custom"));

  const ChannelLayout zero_channels_with_mask{0, cb::front_center};
  EXPECT_FALSE(zero_channels_with_mask.valid());
  EXPECT_FALSE(zero_channels_with_mask.unspecified());
  EXPECT_EQ(zero_channels_with_mask.name(), std::string_view("unspecified"));

  // default_for_channels across 0..10.
  EXPECT_EQ(ChannelLayout::default_for_channels(0), empty);
  EXPECT_EQ(ChannelLayout::default_for_channels(1), ChannelLayout::mono());
  EXPECT_EQ(ChannelLayout::default_for_channels(2), ChannelLayout::stereo());
  EXPECT_EQ(ChannelLayout::default_for_channels(3), ChannelLayout::layout_2_1());
  EXPECT_EQ(ChannelLayout::default_for_channels(4), ChannelLayout::quad());
  EXPECT_EQ(ChannelLayout::default_for_channels(5), ChannelLayout::surround_5_0());
  EXPECT_EQ(ChannelLayout::default_for_channels(6), ChannelLayout::surround_5_1());
  EXPECT_EQ(ChannelLayout::default_for_channels(7).channels, 7U);
  EXPECT_TRUE(ChannelLayout::default_for_channels(7).valid());
  EXPECT_EQ(ChannelLayout::default_for_channels(8), ChannelLayout::surround_7_1());

  const ChannelLayout ten_ch = ChannelLayout::default_for_channels(10);
  EXPECT_EQ(ten_ch.channels, 10U);
  EXPECT_EQ(ten_ch.mask, 0ULL);
  EXPECT_TRUE(ten_ch.valid());
  EXPECT_EQ(ten_ch.effective_mask(), 0ULL);
  EXPECT_EQ(ten_ch.name(), std::string_view("unspecified"));
}

TEST(AudioLayout, AudioFormatAndAudioOutputConfigPreserveAggregateInitAndEffectiveLayout) {
  // Existing 2-argument aggregate initializations compile cleanly.
  const AudioFormat fmt{48000, 6};
  EXPECT_TRUE(fmt.valid());
  EXPECT_TRUE(fmt.channel_layout.unspecified());
  EXPECT_EQ(fmt.effective_layout(), ChannelLayout::surround_5_1());

  const AudioFormat fmt_side{48000, 6, ChannelLayout::surround_5_1_side()};
  EXPECT_EQ(fmt_side.effective_layout(), ChannelLayout::surround_5_1_side());

  const yacut::hal::AudioOutputConfig out_cfg{48000, 2};
  EXPECT_TRUE(out_cfg.channel_layout.unspecified());
  EXPECT_EQ(out_cfg.effective_layout(), ChannelLayout::stereo());

  const yacut::hal::AudioOutputConfig out_cfg_51{48000, 6, ChannelLayout::surround_5_1_side()};
  EXPECT_EQ(out_cfg_51.effective_layout(), ChannelLayout::surround_5_1_side());
}

TEST(AudioLayout, HalAudioDecoderEncoderAndMuxerContractsCompile) {
  yacut::hal::AudioStreamParams stream_params{};
  stream_params.codec = yacut::hal::AudioCodec::flac;
  stream_params.sample_rate = 48000;
  stream_params.channel_count = 6;
  stream_params.channel_layout = ChannelLayout::surround_5_1();
  EXPECT_EQ(static_cast<std::uint8_t>(yacut::hal::AudioCodec::aac), 0U);
  EXPECT_EQ(static_cast<std::uint8_t>(yacut::hal::AudioCodec::mp3), 1U);
  EXPECT_EQ(static_cast<std::uint8_t>(yacut::hal::AudioCodec::flac), 2U);
  EXPECT_EQ(static_cast<std::uint8_t>(yacut::hal::AudioCodec::opus), 3U);
  EXPECT_EQ(static_cast<std::uint8_t>(yacut::hal::AudioCodec::alac), 4U);
  EXPECT_EQ(static_cast<std::uint8_t>(yacut::hal::AudioCodec::pcm_s16le), 5U);
  EXPECT_EQ(static_cast<std::uint8_t>(yacut::hal::AudioCodec::pcm_f32le), 6U);
  EXPECT_EQ(stream_params.channel_layout, ChannelLayout::surround_5_1());

  yacut::hal::AudioDecoderBackend dec_backend("stub_dec", std::make_unique<StubAudioDecoder>());
  EXPECT_EQ(dec_backend.kind(), BackendKind::audio_decoder);
  EXPECT_EQ(dec_backend.name(), std::string_view("stub_dec"));
  ASSERT_TRUE(dec_backend.decoder() != nullptr);
  EXPECT_EQ(dec_backend.decoder()->query_capabilities().name, std::string_view("stub_audio_dec"));
  EXPECT_TRUE(dec_backend.decoder()->signal_end_of_stream().ok());
  auto taken_dec = dec_backend.take_decoder();
  EXPECT_TRUE(taken_dec != nullptr);
  EXPECT_TRUE(dec_backend.decoder() == nullptr);

  yacut::hal::AudioEncoderBackend enc_backend("stub_enc", std::make_unique<StubAudioEncoder>());
  EXPECT_EQ(enc_backend.kind(), BackendKind::audio_encoder);
  EXPECT_EQ(enc_backend.name(), std::string_view("stub_enc"));
  ASSERT_TRUE(enc_backend.encoder() != nullptr);
  EXPECT_EQ(enc_backend.encoder()->backend_name(), std::string_view("stub_audio_enc"));
  auto taken_enc = enc_backend.take_encoder();
  EXPECT_TRUE(taken_enc != nullptr);
  EXPECT_TRUE(enc_backend.encoder() == nullptr);
}
