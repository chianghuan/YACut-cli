// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numbers>
#include <string>
#include <vector>

#include "yacut/core/dsp/time_stretcher.hpp"
#include "yacut/core/runtime/audio_request.hpp"
#include "yacut/core/timeline/timeline.hpp"
#include "yacut/draft/draft_loader.hpp"
#include "support/test_framework.hpp"

namespace {

using yacut::core::AudioClipRequest;
using yacut::core::AudioFormat;
using yacut::core::Clip;
using yacut::core::SampleRange;
using yacut::core::Timeline;
using yacut::core::dsp::TimeStretcher;
using yacut::core::dsp::TimeStretcherConfig;

// 在稳态区间通过零交叉率与窄带 DFT 峰值双重测量主频率（Hz）。
double measure_dominant_freq_hz(const std::vector<float>& signal, std::uint32_t sample_rate,
                                double search_min_hz, double search_max_hz) {
  if (signal.size() < 256) {
    return 0.0;
  }
  // 跳过首尾 10% 过渡区，取稳态段做 Hann 加窗 DFT 扫描。
  const std::size_t begin = signal.size() / 10;
  const std::size_t end = signal.size() - begin;
  const std::size_t n = std::min<std::size_t>(end - begin, 16384U);

  double best_freq = 0.0;
  double best_mag2 = -1.0;
  const double step_hz = 1.0;
  for (double f = search_min_hz; f <= search_max_hz; f += step_hz) {
    const double omega = (2.0 * std::numbers::pi_v<double> * f) / static_cast<double>(sample_rate);
    double re = 0.0;
    double im = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
      const double w =
          0.5 * (1.0 - std::cos((2.0 * std::numbers::pi_v<double> * static_cast<double>(i)) /
                                static_cast<double>(n)));
      const double s = static_cast<double>(signal[begin + i]) * w;
      const double phase = omega * static_cast<double>(i);
      re += s * std::cos(phase);
      im -= s * std::sin(phase);
    }
    const double mag2 = re * re + im * im;
    if (mag2 > best_mag2) {
      best_mag2 = mag2;
      best_freq = f;
    }
  }
  return best_freq;
}

double measure_zero_crossing_freq_hz(const std::vector<float>& signal, std::uint32_t sample_rate) {
  if (signal.size() < 256) {
    return 0.0;
  }
  const std::size_t begin = signal.size() / 10;
  const std::size_t end = signal.size() - begin;
  std::size_t rising_crossings = 0;
  for (std::size_t i = begin + 1; i < end; ++i) {
    if (signal[i - 1] <= 0.0F && signal[i] > 0.0F) {
      ++rising_crossings;
    }
  }
  const double duration_sec =
      static_cast<double>(end - begin) / static_cast<double>(sample_rate);
  return static_cast<double>(rising_crossings) / duration_sec;
}

std::vector<float> run_mono_sine(std::uint32_t sample_rate, double freq_hz,
                                 std::size_t input_frames, double speed,
                                 std::size_t chunk_size = 512) {
  TimeStretcher stretcher(TimeStretcherConfig{sample_rate, 1, speed});
  std::vector<float> input(input_frames);
  const double omega =
      (2.0 * std::numbers::pi_v<double> * freq_hz) / static_cast<double>(sample_rate);
  for (std::size_t i = 0; i < input_frames; ++i) {
    input[i] = static_cast<float>(0.8 * std::sin(omega * static_cast<double>(i)));
  }

  std::vector<float> output;
  output.reserve(static_cast<std::size_t>(static_cast<double>(input_frames) / speed) + 4096);
  std::vector<float> scratch(4096);

  for (std::size_t pos = 0; pos < input_frames; pos += chunk_size) {
    const std::size_t n = std::min(chunk_size, input_frames - pos);
    const float* in_ptr = input.data() + pos;
    stretcher.push_planar(&in_ptr, n);

    while (stretcher.available_frames() > 0) {
      float* out_ptr = scratch.data();
      const std::size_t popped = stretcher.pop_planar(&out_ptr, scratch.size());
      output.insert(output.end(), scratch.begin(),
                    scratch.begin() + static_cast<std::ptrdiff_t>(popped));
    }
  }

  stretcher.flush();
  while (stretcher.available_frames() > 0) {
    float* out_ptr = scratch.data();
    const std::size_t popped = stretcher.pop_planar(&out_ptr, scratch.size());
    output.insert(output.end(), scratch.begin(),
                  scratch.begin() + static_cast<std::ptrdiff_t>(popped));
  }
  return output;
}

}  // namespace

TEST(TimeStretch, PureSinePreservesPitchAndScalesDurationAcrossSpeeds) {
  constexpr std::uint32_t kSampleRate = 48000;
  constexpr double kFreqHz = 440.0;
  constexpr std::size_t kInputFrames = 48000;  // 1.0s

  for (const double speed : {0.25, 0.5, 1.5, 2.0, 4.0}) {
    const std::vector<float> out = run_mono_sine(kSampleRate, kFreqHz, kInputFrames, speed);
    const double expected_frames = static_cast<double>(kInputFrames) / speed;

    // 时长按 1/speed 缩放（允许末尾半窗对齐误差）。
    EXPECT_NEAR(static_cast<double>(out.size()), expected_frames, 2048.0);

    // 所有输出样本有限且幅值受控。
    for (float s : out) {
      ASSERT_TRUE(std::isfinite(s));
      EXPECT_TRUE(std::fabs(s) <= 1.25F);
    }

    // 主频率（DFT 与过零率双重校验）保持在输入 440Hz ±3% 以内。
    const double dft_hz = measure_dominant_freq_hz(out, kSampleRate, 150.0, 1200.0);
    const double zcr_hz = measure_zero_crossing_freq_hz(out, kSampleRate);
    EXPECT_NEAR(dft_hz, kFreqHz, kFreqHz * 0.03);
    EXPECT_NEAR(zcr_hz, kFreqHz, kFreqHz * 0.03);
  }
}

TEST(TimeStretch, UnitSpeedIsZeroLatencyExactPassthrough) {
  constexpr std::uint32_t kSampleRate = 48000;
  constexpr std::size_t kFrames = 1024;
  TimeStretcher stretcher(TimeStretcherConfig{kSampleRate, 2, 1.0});
  EXPECT_TRUE(stretcher.is_passthrough());

  std::vector<float> in_l(kFrames);
  std::vector<float> in_r(kFrames);
  for (std::size_t i = 0; i < kFrames; ++i) {
    in_l[i] = std::sin(static_cast<float>(i) * 0.05F);
    in_r[i] = std::cos(static_cast<float>(i) * 0.03F);
  }
  const float* in_ptrs[2] = {in_l.data(), in_r.data()};
  stretcher.push_planar(in_ptrs, kFrames);

  // 零延迟直通：推入即立即可读出等长样本。
  EXPECT_EQ(stretcher.available_frames(), kFrames);
  std::vector<float> out_l(kFrames, 0.0F);
  std::vector<float> out_r(kFrames, 0.0F);
  float* out_ptrs[2] = {out_l.data(), out_r.data()};
  EXPECT_EQ(stretcher.pop_planar(out_ptrs, kFrames), kFrames);

  for (std::size_t i = 0; i < kFrames; ++i) {
    EXPECT_NEAR(out_l[i], in_l[i], 1e-6F);
    EXPECT_NEAR(out_r[i], in_r[i], 1e-6F);
  }
}

TEST(TimeStretch, StereoCoherenceMaintainsExactInterChannelPhase) {
  constexpr std::uint32_t kSampleRate = 48000;
  constexpr std::size_t kInputFrames = 48000;
  constexpr double kFreqHz = 440.0;
  const double omega =
      (2.0 * std::numbers::pi_v<double> * kFreqHz) / static_cast<double>(kSampleRate);

  // 左声道 = +sin(wt)，右声道 = -sin(wt)：严格反相立体声信号。
  // 全声道共享同一 WSOLA 最佳偏移时，输出任意时刻必严格满足 L + R == 0。
  std::vector<float> in_l(kInputFrames);
  std::vector<float> in_r(kInputFrames);
  for (std::size_t i = 0; i < kInputFrames; ++i) {
    const float v = static_cast<float>(0.75 * std::sin(omega * static_cast<double>(i)));
    in_l[i] = v;
    in_r[i] = -v;
  }

  TimeStretcher stretcher(TimeStretcherConfig{kSampleRate, 2, 1.5});
  const float* in_ptrs[2] = {in_l.data(), in_r.data()};
  stretcher.push_planar(in_ptrs, kInputFrames);
  stretcher.flush();

  const std::size_t avail = stretcher.available_frames();
  ASSERT_TRUE(avail > 20000);
  std::vector<float> out_l(avail);
  std::vector<float> out_r(avail);
  float* out_ptrs[2] = {out_l.data(), out_r.data()};
  ASSERT_EQ(stretcher.pop_planar(out_ptrs, avail), avail);

  float max_sum_err = 0.0F;
  for (std::size_t i = 0; i < avail; ++i) {
    ASSERT_TRUE(std::isfinite(out_l[i]));
    ASSERT_TRUE(std::isfinite(out_r[i]));
    max_sum_err = std::max(max_sum_err, std::fabs(out_l[i] + out_r[i]));
  }
  EXPECT_TRUE(max_sum_err < 1e-5F);
}

TEST(TimeStretch, ResetClearsStateCleanlyAndSanitizesNonFiniteInput) {
  constexpr std::uint32_t kSampleRate = 48000;
  TimeStretcher stretcher(TimeStretcherConfig{kSampleRate, 2, 1.75});

  // 注入 NaN / +Inf / -Inf 样本与大振幅信号，输出不得出现非有限值。
  std::vector<float> dirty(4096 * 2, 0.9F);
  dirty[10] = std::numeric_limits<float>::quiet_NaN();
  dirty[100] = std::numeric_limits<float>::infinity();
  dirty[200] = -std::numeric_limits<float>::infinity();
  stretcher.push_interleaved(dirty.data(), 4096);
  const std::size_t dirty_avail = stretcher.available_frames();
  ASSERT_TRUE(dirty_avail > 0);
  std::vector<float> dirty_out(dirty_avail * 2, 0.0F);
  ASSERT_EQ(stretcher.pop_interleaved(dirty_out.data(), dirty_avail), dirty_avail);
  for (float s : dirty_out) {
    ASSERT_TRUE(std::isfinite(s));
  }

  // reset() 必须彻底清空残留重叠尾：随后推入全静音必须输出严格全零（无咔哒残留）。
  stretcher.reset();
  EXPECT_EQ(stretcher.available_frames(), std::size_t{0});

  std::vector<float> silence(4096 * 2, 0.0F);
  stretcher.push_interleaved(silence.data(), 4096);
  stretcher.flush();
  const std::size_t silent_avail = stretcher.available_frames();
  std::vector<float> silent_out(silent_avail * 2, 1.0F);
  ASSERT_EQ(stretcher.pop_interleaved(silent_out.data(), silent_avail), silent_avail);
  for (float s : silent_out) {
    EXPECT_NEAR(s, 0.0F, 1e-6F);
  }

  // 非法/越界倍速安全钳制。
  stretcher.set_speed(std::numeric_limits<double>::quiet_NaN());
  EXPECT_NEAR(stretcher.speed(), 1.0, 1e-6);
  stretcher.set_speed(0.01);
  EXPECT_NEAR(stretcher.speed(), TimeStretcher::kMinSpeed, 1e-6);
  stretcher.set_speed(99.0);
  EXPECT_NEAR(stretcher.speed(), TimeStretcher::kMaxSpeed, 1e-6);
}

TEST(TimeStretch, RapidSpeedAndResetStressTestStaysFiniteAndBounded) {
  constexpr std::uint32_t kSampleRate = 48000;
  constexpr std::size_t kChunk = 480;
  TimeStretcher stretcher(TimeStretcherConfig{kSampleRate, 2, 1.0});

  const double speeds[] = {0.25, 0.5, 0.75, 1.0, 1.25, 1.5, 2.0, 3.0, 4.0};
  std::vector<float> in_interleaved(kChunk * 2);
  std::vector<float> out_interleaved(8192 * 2);

  std::size_t total_out_frames = 0;
  std::size_t phase = 0;
  for (int iter = 0; iter < 400; ++iter) {
    if (iter % 17 == 0) {
      stretcher.reset();
    }
    stretcher.set_speed(speeds[static_cast<std::size_t>(iter) % 9U]);

    for (std::size_t i = 0; i < kChunk; ++i) {
      const float v = static_cast<float>(
          0.6 * std::sin(2.0 * std::numbers::pi_v<double> * 330.0 *
                         static_cast<double>(phase++) / static_cast<double>(kSampleRate)));
      in_interleaved[i * 2] = v;
      in_interleaved[i * 2 + 1] = v * 0.5F;
    }
    stretcher.push_interleaved(in_interleaved.data(), kChunk);

    while (stretcher.available_frames() > 0) {
      const std::size_t popped =
          stretcher.pop_interleaved(out_interleaved.data(), out_interleaved.size() / 2);
      total_out_frames += popped;
      for (std::size_t j = 0; j < popped * 2; ++j) {
        ASSERT_TRUE(std::isfinite(out_interleaved[j]));
        EXPECT_TRUE(std::fabs(out_interleaved[j]) <= 1.5F);
      }
    }
  }
  EXPECT_TRUE(total_out_frames > 0);
}

TEST(TimeStretch, DraftAndTimelinePropagatePreservePitchDefaultAndOverride) {
  const std::string draft_json = R"json({
    "version": 1,
    "canvas": {"width": 320, "height": 180},
    "assets": {"a": "clip.mp4"},
    "tracks": [
      {"id": "a1", "kind": "audio", "clips": [
        {"id": "c_default", "type": "audio", "asset": "a", "speed": 1.5,
         "timeline": {"start": 0, "end": 1000}, "source": {"in": 0}},
        {"id": "c_shift", "type": "audio", "asset": "a", "speed": 2.0, "preserve_pitch": false,
         "timeline": {"start": 1000, "end": 2000}, "source": {"in": 0}}
      ]}
    ]
  })json";

  auto parsed = yacut::draft::parse_draft(draft_json);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(parsed.value().warnings.empty());
  ASSERT_EQ(parsed.value().document.topology->tracks.size(), std::size_t{1});
  const auto& clips = parsed.value().document.topology->tracks[0].clips;
  ASSERT_EQ(clips.size(), std::size_t{2});
  EXPECT_TRUE(clips[0].preserve_pitch);
  EXPECT_FALSE(clips[1].preserve_pitch);

  // 往返序列化：true 默认省略，false 显式保留。
  const std::string serialized = yacut::draft::serialize_draft(parsed.value().document);
  auto reparsed = yacut::draft::parse_draft(serialized);
  ASSERT_TRUE(reparsed.has_value());
  EXPECT_TRUE(reparsed.value().document == parsed.value().document);

  // 校验 resolve_audio_clip_requests 透传 preserve_pitch。
  Timeline tl;
  Clip c1;
  c1.id = 1;
  c1.track = 10;
  c1.asset_id = 1;
  c1.timeline_start = std::chrono::milliseconds(0);
  c1.source_in = std::chrono::milliseconds(0);
  c1.source_out = std::chrono::milliseconds(1500);
  c1.speed = 1.5;
  EXPECT_TRUE(c1.preserve_pitch);  // 默认 true
  ASSERT_TRUE(tl.add_clip(c1).ok());

  Clip c2 = c1;
  c2.id = 2;
  c2.timeline_start = std::chrono::milliseconds(1000);
  c2.source_out = std::chrono::milliseconds(2000);
  c2.speed = 2.0;
  c2.preserve_pitch = false;
  ASSERT_TRUE(tl.add_clip(c2).ok());

  const auto req1 = yacut::core::resolve_audio_clip_requests(
      tl, SampleRange{0, 960}, AudioFormat{48000, 2}, 1.0);
  ASSERT_EQ(req1.size(), std::size_t{1});
  EXPECT_TRUE(req1[0].preserve_pitch);

  const auto req2 = yacut::core::resolve_audio_clip_requests(
      tl, SampleRange{48000, 960}, AudioFormat{48000, 2}, 1.0);
  ASSERT_EQ(req2.size(), std::size_t{1});
  EXPECT_FALSE(req2[0].preserve_pitch);
}
