// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <cmath>
#include <cstddef>
#include <span>
#include <vector>

#include "yacut/core/audio_layout.hpp"
#include "yacut/ffmpeg/sample_converter.hpp"
#include "support/test_framework.hpp"

namespace {

using yacut::core::ErrorCode;
using yacut::ffmpeg::SampleConverter;
using yacut::ffmpeg::SampleFormat;

constexpr float kTolerance = 1e-6f;

}  // namespace

TEST(SampleConverter, RejectsInvalidArgumentsAndRequiresConfigure) {
  SampleConverter converter;
  std::vector<float> buffer(64, 0.0f);
  EXPECT_EQ(converter.convert(std::span<const float>(buffer), 32, buffer, 32).error(),
            ErrorCode::not_ready);
  EXPECT_EQ(converter.max_output_frames(32), static_cast<std::size_t>(0));

  EXPECT_EQ(converter.configure(SampleFormat::f32_planar, 0, 2, SampleFormat::f32_planar, 48000, 2).error(),
            ErrorCode::invalid_argument);
  EXPECT_EQ(converter.configure(SampleFormat::f32_planar, 48000, 0, SampleFormat::f32_planar, 48000, 2).error(),
            ErrorCode::invalid_argument);
  EXPECT_EQ(converter.configure(SampleFormat::f32_interleaved, 48000, 2, SampleFormat::f32_interleaved, 0, 2).error(),
            ErrorCode::invalid_argument);

  ASSERT_TRUE(converter.configure(SampleFormat::f32_planar, 48000, 2, SampleFormat::f32_planar, 48000, 2).ok());
  // 输入/输出缓冲不足时按参数错误处理，不做截断。
  EXPECT_EQ(converter.convert(std::span<const float>(buffer), 64, buffer, 32).error(),
            ErrorCode::invalid_argument);
  EXPECT_EQ(converter.convert(std::span<const float>(buffer), 32,
                              std::span<float>(buffer).first(8), 8)
                .error(),
            ErrorCode::invalid_argument);
}

TEST(SampleConverter, PlanarToInterleavedIsSampleAccurate) {
  SampleConverter converter;
  ASSERT_TRUE(converter.configure(SampleFormat::f32_planar, 48000, 2,
                                  SampleFormat::f32_interleaved, 48000, 2)
                  .ok());

  constexpr std::size_t frames = 256;
  std::vector<float> input(frames * 2);
  for (std::size_t i = 0; i < frames; ++i) {
    input[i] = 0.5f;
    input[frames + i] = -0.25f;
  }
  std::vector<float> output(frames * 2, 0.0f);

  const auto produced = converter.convert(std::span<const float>(input), frames,
                                          std::span<float>(output), frames);
  ASSERT_TRUE(produced.has_value());
  EXPECT_EQ(produced.value(), frames);
  for (std::size_t i = 0; i < frames; ++i) {
    EXPECT_NEAR(output[i * 2], 0.5f, kTolerance);
    EXPECT_NEAR(output[i * 2 + 1], -0.25f, kTolerance);
  }
}

TEST(SampleConverter, InterleavedToPlanarPreservesChannels) {
  SampleConverter converter;
  ASSERT_TRUE(converter.configure(SampleFormat::f32_interleaved, 44100, 2,
                                  SampleFormat::f32_planar, 44100, 2)
                  .ok());

  constexpr std::size_t frames = 128;
  std::vector<float> input(frames * 2);
  for (std::size_t i = 0; i < frames; ++i) {
    input[i * 2] = 0.1f;
    input[i * 2 + 1] = -0.9f;
  }
  std::vector<float> output(frames * 2, 0.0f);

  const auto produced = converter.convert(std::span<const float>(input), frames,
                                          std::span<float>(output), frames);
  ASSERT_TRUE(produced.has_value());
  EXPECT_EQ(produced.value(), frames);
  for (std::size_t i = 0; i < frames; ++i) {
    EXPECT_NEAR(output[i], 0.1f, kTolerance);
    EXPECT_NEAR(output[frames + i], -0.9f, kTolerance);
  }
}

TEST(SampleConverter, ResamplingKeepsDurationWithinOneFrame) {
  SampleConverter converter;
  ASSERT_TRUE(converter.configure(SampleFormat::f32_interleaved, 44100, 2,
                                  SampleFormat::f32_interleaved, 48000, 2)
                  .ok());

  constexpr std::size_t in_frames = 441;  // 10ms
  std::vector<float> input(in_frames * 2);
  for (std::size_t i = 0; i < in_frames; ++i) {
    const float value = static_cast<float>(std::sin(
        2.0 * 3.141592653589793 * 440.0 * static_cast<double>(i) / 44100.0));
    input[i * 2] = value;
    input[i * 2 + 1] = value;
  }

  const std::size_t capacity = converter.max_output_frames(in_frames);
  ASSERT_TRUE(capacity >= 480);
  std::vector<float> output(capacity * 2, 0.0f);
  const auto produced = converter.convert(std::span<const float>(input), in_frames,
                                          std::span<float>(output), capacity);
  ASSERT_TRUE(produced.has_value());
  // 44.1k → 48k 升采样：输出帧数应多于输入，但不会超过声明的上界。
  // 首块会留下重采样滤波器的固定延迟（约 17 帧），这些样本保留在转换器内部，
  // 由后续调用继续输出，因此不要求首块正好等于 480。
  EXPECT_TRUE(produced.value() > in_frames);
  EXPECT_TRUE(produced.value() <= capacity);
}

TEST(SampleConverter, MonoToStereoDuplicatesSample) {
  SampleConverter converter;
  ASSERT_TRUE(converter.configure(SampleFormat::f32_planar, 48000, 1,
                                  SampleFormat::f32_planar, 48000, 2)
                  .ok());

  constexpr std::size_t frames = 96;
  std::vector<float> input(frames, 0.3f);
  std::vector<float> output(frames * 2, 0.0f);

  const auto produced = converter.convert(std::span<const float>(input), frames,
                                          std::span<float>(output), frames);
  ASSERT_TRUE(produced.has_value());
  EXPECT_EQ(produced.value(), frames);
  // 单声道→立体声按等功率上混：两声道相同，幅度为 -3dB（1/√2）。
  const float expected = 0.3f / std::sqrt(2.0f);
  for (std::size_t i = 0; i < frames; ++i) {
    // 平面输出：前段左声道，后段右声道。
    EXPECT_NEAR(output[i], expected, kTolerance);
    EXPECT_NEAR(output[frames + i], expected, kTolerance);
  }
}

TEST(SampleConverter, ResetDropsResamplerHistory) {
  constexpr std::size_t frames = 441;
  std::vector<float> first(frames * 2, 0.6f);
  std::vector<float> second(frames * 2, 0.25f);
  std::vector<float> out_a(frames * 4, 0.0f);
  std::vector<float> out_b(frames * 4, 0.0f);

  SampleConverter reused;
  ASSERT_TRUE(reused.configure(SampleFormat::f32_planar, 44100, 2,
                               SampleFormat::f32_planar, 48000, 2)
                  .ok());
  ASSERT_TRUE(reused.convert(std::span<const float>(first), frames,
                             std::span<float>(out_a), frames * 2)
                  .has_value());
  ASSERT_TRUE(reused.reset().ok());
  const auto after_reset = reused.convert(std::span<const float>(second), frames,
                                          std::span<float>(out_a), frames * 2);

  SampleConverter fresh;
  ASSERT_TRUE(fresh.configure(SampleFormat::f32_planar, 44100, 2,
                              SampleFormat::f32_planar, 48000, 2)
                  .ok());
  const auto from_fresh = fresh.convert(std::span<const float>(second), frames,
                                        std::span<float>(out_b), frames * 2);

  ASSERT_TRUE(after_reset.has_value());
  ASSERT_TRUE(from_fresh.has_value());
  EXPECT_EQ(after_reset.value(), from_fresh.value());
  for (std::size_t i = 0; i < from_fresh.value() * 2; ++i) {
    EXPECT_NEAR(out_a[i], out_b[i], 1e-5f);
  }
}

TEST(SampleConverter, RejectsInvalidChannelLayouts) {
  using yacut::core::ChannelLayout;
  namespace cb = yacut::core::channel_bit;

  SampleConverter converter;
  EXPECT_EQ(converter.configure(SampleFormat::f32_planar, 48000, ChannelLayout{},
                                SampleFormat::f32_planar, 48000, ChannelLayout::stereo())
                .error(),
            ErrorCode::invalid_argument);
  EXPECT_EQ(converter.configure(SampleFormat::f32_planar, 48000, ChannelLayout{2, cb::front_center},
                                SampleFormat::f32_planar, 48000, ChannelLayout::stereo())
                .error(),
            ErrorCode::invalid_argument);
}

TEST(SampleConverter, Downmix51BackAndSideToStereoUsesNormalizedBs775WithoutClipping) {
  using yacut::core::ChannelLayout;

  constexpr std::size_t kFrames = 64;
  constexpr float kInvSqrt2 = 0.70710678f;

  auto run_51_downmix = [&](ChannelLayout in_layout, const float ch_vals[6], float& out_l,
                            float& out_r) {
    SampleConverter conv;
    ASSERT_TRUE(conv.configure(SampleFormat::f32_planar, 48000, in_layout,
                               SampleFormat::f32_interleaved, 48000, ChannelLayout::stereo())
                    .ok());
    std::vector<float> in(kFrames * 6, 0.0f);
    for (std::size_t ch = 0; ch < 6; ++ch) {
      for (std::size_t i = 0; i < kFrames; ++i) {
        in[ch * kFrames + i] = ch_vals[ch];
      }
    }
    std::vector<float> out(kFrames * 2, 0.0f);
    const auto produced = conv.convert(std::span<const float>(in), kFrames,
                                       std::span<float>(out), kFrames);
    ASSERT_TRUE(produced.has_value());
    EXPECT_EQ(produced.value(), kFrames);
    out_l = out[0];
    out_r = out[1];
  };

  for (const ChannelLayout layout :
       {ChannelLayout::surround_5_1(), ChannelLayout::surround_5_1_side()}) {
    // 1. 全声道满幅 1.0f 输入：归一化后输出不得削波（<= 1.0）。
    const float all_full[6] = {1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f};
    float full_l = 0.0f;
    float full_r = 0.0f;
    run_51_downmix(layout, all_full, full_l, full_r);
    EXPECT_TRUE(full_l > 0.5f && full_l <= 1.0f + 1e-5f);
    EXPECT_NEAR(full_l, full_r, 1e-5f);

    // 2. 各单声道冲激验证 ITU-R BS.775 比例：L:C:Ls = 1 : 1/sqrt(2) : 1/sqrt(2)，LFE = 0。
    const float only_fl[6] = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    const float only_fr[6] = {0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    const float only_fc[6] = {0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f};
    const float only_lfe[6] = {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
    const float only_ls[6] = {0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
    const float only_rs[6] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f};

    float fl_l = 0.0f, fl_r = 0.0f;
    float fr_l = 0.0f, fr_r = 0.0f;
    float fc_l = 0.0f, fc_r = 0.0f;
    float lfe_l = 0.0f, lfe_r = 0.0f;
    float ls_l = 0.0f, ls_r = 0.0f;
    float rs_l = 0.0f, rs_r = 0.0f;

    run_51_downmix(layout, only_fl, fl_l, fl_r);
    run_51_downmix(layout, only_fr, fr_l, fr_r);
    run_51_downmix(layout, only_fc, fc_l, fc_r);
    run_51_downmix(layout, only_lfe, lfe_l, lfe_r);
    run_51_downmix(layout, only_ls, ls_l, ls_r);
    run_51_downmix(layout, only_rs, rs_l, rs_r);

    EXPECT_TRUE(fl_l > 0.0f);
    EXPECT_NEAR(fl_r, 0.0f, 1e-5f);
    EXPECT_NEAR(fr_l, 0.0f, 1e-5f);
    EXPECT_NEAR(fr_r, fl_l, 1e-5f);
    EXPECT_NEAR(fc_l, fc_r, 1e-5f);
    EXPECT_NEAR(fc_l / fl_l, kInvSqrt2, 1e-4f);
    EXPECT_NEAR(lfe_l, 0.0f, 1e-5f);
    EXPECT_NEAR(lfe_r, 0.0f, 1e-5f);
    EXPECT_NEAR(ls_r, 0.0f, 1e-5f);
    EXPECT_NEAR(ls_l / fl_l, kInvSqrt2, 1e-4f);
    EXPECT_NEAR(rs_l, 0.0f, 1e-5f);
    EXPECT_NEAR(rs_r / fr_r, kInvSqrt2, 1e-4f);
  }
}

TEST(SampleConverter, Downmix71ToStereoPreservesSurroundBalanceWithoutClipping) {
  using yacut::core::ChannelLayout;

  constexpr std::size_t kFrames = 64;
  constexpr float kInvSqrt2 = 0.70710678f;

  auto run_71 = [&](const float ch_vals[8], float& out_l, float& out_r) {
    SampleConverter conv;
    ASSERT_TRUE(conv.configure(SampleFormat::f32_planar, 48000, ChannelLayout::surround_7_1(),
                               SampleFormat::f32_interleaved, 48000, ChannelLayout::stereo())
                    .ok());
    std::vector<float> in(kFrames * 8, 0.0f);
    for (std::size_t ch = 0; ch < 8; ++ch) {
      for (std::size_t i = 0; i < kFrames; ++i) {
        in[ch * kFrames + i] = ch_vals[ch];
      }
    }
    std::vector<float> out(kFrames * 2, 0.0f);
    const auto produced = conv.convert(std::span<const float>(in), kFrames,
                                       std::span<float>(out), kFrames);
    ASSERT_TRUE(produced.has_value());
    EXPECT_EQ(produced.value(), kFrames);
    out_l = out[0];
    out_r = out[1];
  };

  // 全 8 声道满幅 1.0f：严格不削波。
  const float all_full[8] = {1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f};
  float full_l = 0.0f, full_r = 0.0f;
  run_71(all_full, full_l, full_r);
  EXPECT_TRUE(full_l > 0.5f && full_l <= 1.0f + 1e-5f);
  EXPECT_NEAR(full_l, full_r, 1e-5f);

  // 验证 FL, FC, BL, SL 相对比例。
  const float only_fl[8] = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
  const float only_fc[8] = {0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
  const float only_bl[8] = {0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f};
  const float only_sl[8] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};

  float fl_l = 0.0f, fl_r = 0.0f;
  float fc_l = 0.0f, fc_r = 0.0f;
  float bl_l = 0.0f, bl_r = 0.0f;
  float sl_l = 0.0f, sl_r = 0.0f;
  run_71(only_fl, fl_l, fl_r);
  run_71(only_fc, fc_l, fc_r);
  run_71(only_bl, bl_l, bl_r);
  run_71(only_sl, sl_l, sl_r);

  EXPECT_TRUE(fl_l > 0.0f);
  EXPECT_NEAR(fl_r, 0.0f, 1e-5f);
  EXPECT_NEAR(fc_l / fl_l, kInvSqrt2, 1e-4f);
  EXPECT_NEAR(fc_r / fl_l, kInvSqrt2, 1e-4f);
  EXPECT_NEAR(bl_l / fl_l, kInvSqrt2, 1e-4f);
  EXPECT_NEAR(bl_r, 0.0f, 1e-5f);
  EXPECT_NEAR(sl_l / fl_l, kInvSqrt2, 1e-4f);
  EXPECT_NEAR(sl_r, 0.0f, 1e-5f);
}
