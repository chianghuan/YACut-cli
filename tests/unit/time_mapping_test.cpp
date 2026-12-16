// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <optional>

#include "yacut/ffmpeg/time_base.hpp"
#include "yacut/ffmpeg/timestamp_unwrapper.hpp"
#include "support/test_framework.hpp"

namespace {

using namespace std::chrono_literals;
using yacut::ffmpeg::Rational;
using yacut::ffmpeg::TimestampUnwrapper;
using yacut::ffmpeg::TimestampUnwrapperConfig;
using yacut::ffmpeg::from_nanoseconds;
using yacut::ffmpeg::tick_duration;
using yacut::ffmpeg::to_nanoseconds;

}  // namespace

TEST(TimeBase, MillisecondTimeBaseConvertsBothWays) {
  const Rational milli{1, 1000};
  const auto forward = to_nanoseconds(7, milli);
  ASSERT_TRUE(forward.has_value());
  EXPECT_EQ(forward->value, 7ms);
  EXPECT_FALSE(forward->substituted);

  const auto backward = from_nanoseconds(7ms, milli);
  ASSERT_TRUE(backward.has_value());
  EXPECT_EQ(*backward, 7);
  EXPECT_EQ(tick_duration(milli), 1ms);
}

TEST(TimeBase, NinetyKilohertzRoundTripsWithinOneTick) {
  const Rational ninety_k{1, 90000};
  const auto tick = tick_duration(ninety_k);
  EXPECT_EQ(tick, 11111ns);

  const auto forward = to_nanoseconds(90'000, ninety_k);
  ASSERT_TRUE(forward.has_value());
  EXPECT_EQ(forward->value, 1s);

  for (const std::int64_t raw : {std::int64_t{-12345}, std::int64_t{0},
                                 std::int64_t{12345}, std::int64_t{8'589'934'591}}) {
    const auto converted = to_nanoseconds(raw, ninety_k);
    ASSERT_TRUE(converted.has_value());
    const auto restored = from_nanoseconds(converted->value, ninety_k);
    ASSERT_TRUE(restored.has_value());
    EXPECT_TRUE(std::llabs(*restored - raw) <= 1);
  }
}

TEST(TimeBase, NegativeTimestampsKeepSign) {
  const Rational milli{1, 1000};
  const auto converted = to_nanoseconds(-5, milli);
  ASSERT_TRUE(converted.has_value());
  EXPECT_EQ(converted->value, -5ms);
  const auto restored = from_nanoseconds(-5ms, milli);
  ASSERT_TRUE(restored.has_value());
  EXPECT_EQ(*restored, -5);
}

TEST(TimeBase, NoPtsIsReportedAsSubstitution) {
  const Rational milli{1, 1000};
  const auto converted =
      to_nanoseconds(std::numeric_limits<std::int64_t>::min(), milli);
  ASSERT_TRUE(converted.has_value());
  EXPECT_TRUE(converted->substituted);
  EXPECT_EQ(converted->value.count(), 0);
  EXPECT_TRUE(yacut::ffmpeg::is_nopts(std::numeric_limits<std::int64_t>::min()));
}

TEST(TimeBase, InvalidTimeBaseIsRejected) {
  EXPECT_FALSE(to_nanoseconds(1, Rational{0, 1000}).has_value());
  EXPECT_FALSE(to_nanoseconds(1, Rational{1, -1000}).has_value());
  EXPECT_FALSE(from_nanoseconds(1ms, Rational{-1, 1000}).has_value());
  EXPECT_EQ(tick_duration(Rational{0, 0}).count(), 0);
}

TEST(TimestampUnwrapper, ThirtyThreeBitWrapIsForwardProgress) {
  TimestampUnwrapperConfig config;
  config.time_base = Rational{1, 90000};
  config.wrap_bits = 33;
  config.nominal_interval = 33ms;
  TimestampUnwrapper unwrapper(config);

  constexpr std::int64_t kModulus = std::int64_t{1} << 33;
  const std::int64_t sequence[] = {kModulus - 2, kModulus - 1, 0, 1, 2};
  std::chrono::nanoseconds previous{-1};
  for (const std::int64_t raw : sequence) {
    const auto result = unwrapper.unwrap(raw);
    EXPECT_FALSE(result.discontinuity);
    EXPECT_TRUE(result.value > previous);
    previous = result.value;
  }
}

TEST(TimestampUnwrapper, ThirtyTwoBitMicrosecondWrapIsForwardProgress) {
  TimestampUnwrapperConfig config;
  config.time_base = Rational{1, 1'000'000};
  config.wrap_bits = 32;
  config.nominal_interval = 33ms;
  TimestampUnwrapper unwrapper(config);

  const std::int64_t sequence[] = {4'294'967'290LL, 4'294'967'295LL, 0, 5};
  std::chrono::nanoseconds previous{-1};
  for (const std::int64_t raw : sequence) {
    const auto result = unwrapper.unwrap(raw);
    EXPECT_FALSE(result.discontinuity);
    EXPECT_TRUE(result.value > previous);
    previous = result.value;
  }
}

TEST(TimestampUnwrapper, EncoderResetIsReportedAsDiscontinuity) {
  TimestampUnwrapperConfig config;
  config.time_base = Rational{1, 1000};
  config.wrap_bits = 32;
  config.nominal_interval = 33ms;
  TimestampUnwrapper unwrapper(config);

  EXPECT_EQ(unwrapper.unwrap(9000).value, 0ns);
  EXPECT_EQ(unwrapper.unwrap(9033).value, 33ms);
  EXPECT_EQ(unwrapper.unwrap(9066).value, 66ms);

  const auto reset = unwrapper.unwrap(0);
  EXPECT_TRUE(reset.discontinuity);
  EXPECT_EQ(reset.value, 99ms);
}

TEST(TimestampUnwrapper, LargeForwardJumpIsReportedAsDiscontinuity) {
  TimestampUnwrapperConfig config;
  config.time_base = Rational{1, 1000};
  config.wrap_bits = 64;
  config.nominal_interval = 33ms;
  TimestampUnwrapper unwrapper(config);

  unwrapper.unwrap(0);
  unwrapper.unwrap(33);
  const auto jump = unwrapper.unwrap(5000);  // 前跳约 4.97 秒，超过 1 秒阈值
  EXPECT_TRUE(jump.discontinuity);
  EXPECT_EQ(jump.value, 66ms);
}

TEST(TimestampUnwrapper, NegativeStartIsNormalizedToZero) {
  TimestampUnwrapperConfig config;
  config.time_base = Rational{1, 1000};
  config.wrap_bits = 64;
  config.nominal_interval = 33ms;
  TimestampUnwrapper unwrapper(config);

  EXPECT_EQ(unwrapper.unwrap(-1000).value, 0ns);
  const auto second = unwrapper.unwrap(-967);
  EXPECT_FALSE(second.discontinuity);
  EXPECT_EQ(second.value, 33ms);
}

TEST(TimestampUnwrapper, EpochTimestampsStartAtZero) {
  TimestampUnwrapperConfig config;
  config.time_base = Rational{1, 1'000'000};
  config.wrap_bits = 64;
  config.nominal_interval = 33ms;
  TimestampUnwrapper unwrapper(config);

  constexpr std::int64_t kEpochMicros = 1'700'000'000'000'000LL;
  EXPECT_EQ(unwrapper.unwrap(kEpochMicros).value, 0ns);
  EXPECT_EQ(unwrapper.unwrap(kEpochMicros + 33'000).value, 33ms);
}

TEST(TimestampUnwrapper, DuplicateTimestampsStillIncrease) {
  TimestampUnwrapperConfig config;
  config.time_base = Rational{1, 1000};
  config.wrap_bits = 64;
  config.nominal_interval = 33ms;
  TimestampUnwrapper unwrapper(config);

  const auto first = unwrapper.unwrap(0);
  const auto second = unwrapper.unwrap(0);
  const auto third = unwrapper.unwrap(0);
  EXPECT_TRUE(first.value < second.value);
  EXPECT_TRUE(second.value < third.value);
}

TEST(TimestampUnwrapper, ResetRestartsFromZero) {
  TimestampUnwrapperConfig config;
  config.time_base = Rational{1, 1000};
  config.wrap_bits = 64;
  config.nominal_interval = 33ms;
  TimestampUnwrapper unwrapper(config);

  unwrapper.unwrap(0);
  EXPECT_EQ(unwrapper.unwrap(33).value, 33ms);
  unwrapper.reset();
  EXPECT_FALSE(unwrapper.started());
  EXPECT_EQ(unwrapper.unwrap(5000).value, 0ns);
}

TEST(TimestampUnwrapper, UnwrapPtsStaysAlignedAcrossDuplicateDts) {
  TimestampUnwrapperConfig config;
  config.time_base = Rational{1, 1000};
  config.wrap_bits = 64;
  config.nominal_interval = 33ms;
  TimestampUnwrapper unwrapper(config);

  unwrapper.anchor(100, 100ms);
  const auto pts0 = unwrapper.unwrap_pts(100);
  ASSERT_TRUE(pts0.has_value());
  EXPECT_EQ(*pts0, unwrapper.last_output());

  // 重复 DTS 触发 +1ns 单调推进时，同包 PTS 同步跟进，不得人为制造 dts > pts。
  const auto dts1 = unwrapper.unwrap(100);
  const auto pts1 = unwrapper.unwrap_pts(100);
  ASSERT_TRUE(pts1.has_value());
  EXPECT_EQ(*pts1, dts1.value);
  EXPECT_TRUE(dts1.value <= *pts1);
}

TEST(TimestampUnwrapper, UnwrapPtsStaysAlignedAcrossThirtyThreeBitWrap) {
  TimestampUnwrapperConfig config;
  config.time_base = Rational{1, 90000};
  config.wrap_bits = 33;
  config.nominal_interval = 33ms;
  TimestampUnwrapper unwrapper(config);

  constexpr std::int64_t kModulus = std::int64_t{1} << 33;
  // B 帧在 33-bit 回绕边界：DTS 仍在回绕前，PTS 已跨过回绕点。
  unwrapper.anchor(kModulus - 3000, 0ns);
  const auto pts_straddle = unwrapper.unwrap_pts(3000);
  ASSERT_TRUE(pts_straddle.has_value());
  EXPECT_TRUE(*pts_straddle > unwrapper.last_output());
  const auto delta_straddle = *pts_straddle - unwrapper.last_output();
  EXPECT_TRUE(delta_straddle >= 66ms && delta_straddle <= 67ms);

  // 回绕之后 DTS 与 PTS 均回到小数：两者必须保持同一高周期时间轴，不得跌回 0。
  const auto dts_after = unwrapper.unwrap(0);
  const auto pts_after = unwrapper.unwrap_pts(0);
  ASSERT_TRUE(pts_after.has_value());
  EXPECT_FALSE(dts_after.discontinuity);
  EXPECT_EQ(*pts_after, dts_after.value);
  EXPECT_TRUE(*pts_after > std::chrono::hours(26));
}

TEST(TimestampUnwrapper, UnwrapPtsStaysAlignedAcrossBackwardDiscontinuity) {
  TimestampUnwrapperConfig config;
  config.time_base = Rational{1, 1000};
  config.wrap_bits = 64;
  config.nominal_interval = 33ms;
  TimestampUnwrapper unwrapper(config);

  unwrapper.anchor(10000, 0ns);
  EXPECT_EQ(unwrapper.unwrap(10033).value, 10033ms);

  // 时间戳向后回跳到 0：DTS 按名义间隔重基到 10066ms，PTS 也必须同步重基，不得跌回 0。
  const auto dts_jump = unwrapper.unwrap(0);
  const auto pts_jump = unwrapper.unwrap_pts(0);
  ASSERT_TRUE(pts_jump.has_value());
  EXPECT_TRUE(dts_jump.discontinuity);
  EXPECT_EQ(dts_jump.value, 10066ms);
  EXPECT_EQ(*pts_jump, 10066ms);
}

TEST(TimestampUnwrapper, UnwrapPtsPreservesGenuineNegativeCompositionOffset) {
  TimestampUnwrapperConfig config;
  config.time_base = Rational{1, 1000};
  config.wrap_bits = 64;
  config.nominal_interval = 33ms;
  TimestampUnwrapper unwrapper(config);

  unwrapper.anchor(66, 0ns);
  const auto pts = unwrapper.unwrap_pts(33);
  ASSERT_TRUE(pts.has_value());
  EXPECT_EQ(unwrapper.last_output(), 66ms);
  EXPECT_EQ(*pts, 33ms);
  EXPECT_TRUE(unwrapper.last_output() > *pts);
}
