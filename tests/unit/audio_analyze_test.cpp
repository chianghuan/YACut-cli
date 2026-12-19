// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

#include "support/test_framework.hpp"
#include "yacut/core/dsp/loudness.hpp"
#include "yacut/editor/media_audio_analyze.hpp"

namespace {

using yacut::core::ErrorCode;
using yacut::core::Expected;
using yacut::editor::AudioAnalysisReport;
using yacut::editor::AudioAnalyzeOptions;
using yacut::editor::analyze_media_audio;

constexpr double kTwoPi = 6.283185307179586476925286766559;

struct TempDir {
  std::filesystem::path path;
  explicit TempDir(const char* name) {
    path = std::filesystem::temp_directory_path() /
           (std::string("yacut_audio_analyze_test_") + name + "_" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

std::filesystem::path data_path(const char* relative) {
  return std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / relative;
}

bool write_f32_wav(const std::filesystem::path& path, std::uint32_t sample_rate,
                   std::uint32_t channels, const std::vector<float>& interleaved) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    return false;
  }
  const std::uint32_t data_bytes = static_cast<std::uint32_t>(interleaved.size() * sizeof(float));
  const std::uint32_t riff_size = 36U + data_bytes;
  const std::uint32_t fmt_size = 16U;
  const std::uint16_t fmt_tag = 3U;  // IEEE float32
  const std::uint16_t ch16 = static_cast<std::uint16_t>(channels);
  const std::uint16_t bits = 32U;
  const std::uint16_t block_align = static_cast<std::uint16_t>(channels * 4U);
  const std::uint32_t byte_rate = sample_rate * block_align;

  out.write("RIFF", 4);
  out.write(reinterpret_cast<const char*>(&riff_size), 4);
  out.write("WAVE", 4);
  out.write("fmt ", 4);
  out.write(reinterpret_cast<const char*>(&fmt_size), 4);
  out.write(reinterpret_cast<const char*>(&fmt_tag), 2);
  out.write(reinterpret_cast<const char*>(&ch16), 2);
  out.write(reinterpret_cast<const char*>(&sample_rate), 4);
  out.write(reinterpret_cast<const char*>(&byte_rate), 4);
  out.write(reinterpret_cast<const char*>(&block_align), 2);
  out.write(reinterpret_cast<const char*>(&bits), 2);
  out.write("data", 4);
  out.write(reinterpret_cast<const char*>(&data_bytes), 4);
  out.write(reinterpret_cast<const char*>(interleaved.data()),
            static_cast<std::streamsize>(data_bytes));
  return out.good();
}

void append_sine(std::vector<float>& out, std::uint32_t sample_rate, std::uint32_t channels,
                 double duration_sec, double freq_hz, float amplitude) {
  const std::size_t frames = static_cast<std::size_t>(std::llround(duration_sec * sample_rate));
  const std::size_t old_size = out.size();
  out.resize(old_size + frames * channels);
  for (std::size_t f = 0; f < frames; ++f) {
    const float sample =
        amplitude * static_cast<float>(std::sin(kTwoPi * freq_hz * static_cast<double>(f) /
                                                static_cast<double>(sample_rate)));
    for (std::uint32_t c = 0; c < channels; ++c) {
      out[old_size + f * channels + c] = sample;
    }
  }
}

void append_silence(std::vector<float>& out, std::uint32_t sample_rate, std::uint32_t channels,
                    double duration_sec) {
  const std::size_t frames = static_cast<std::size_t>(std::llround(duration_sec * sample_rate));
  out.insert(out.end(), frames * channels, 0.0F);
}

TEST(AudioAnalyze, KnownSine1kHzMinus12Dbfs) {
  TempDir tmp("sine_1k");
  const std::filesystem::path wav_path = tmp.path / "sine_1k_-12dbfs.wav";

  constexpr std::uint32_t kRate = 44100U;
  constexpr std::uint32_t kChannels = 2U;
  const float amp = static_cast<float>(std::pow(10.0, -12.0 / 20.0));  // ~0.25119

  std::vector<float> pcm;
  append_sine(pcm, kRate, kChannels, 2.0, 1000.0, amp);
  ASSERT_TRUE(write_f32_wav(wav_path, kRate, kChannels, pcm));

  Expected<AudioAnalysisReport> res = analyze_media_audio(wav_path.string());
  ASSERT_TRUE(res.has_value());
  const AudioAnalysisReport& report = res.value();

  EXPECT_NEAR(report.duration_ms, 2000, 15);
  EXPECT_EQ(report.sample_rate, kRate);
  EXPECT_EQ(report.channel_count, kChannels);

  // Stereo 1kHz sine at -12 dBFS peak:
  // True peak ~ -12.0 dBTP; BS.1770-4 integrated LUFS ~ -12.0 LUFS (K-weighting +0.69dB at 1kHz);
  // RMS per channel ~ -15.01 dB.
  EXPECT_NEAR(report.true_peak_dbtp, -12.0, 0.25);
  EXPECT_NEAR(report.integrated_lufs, -12.0, 0.25);
  EXPECT_TRUE(std::isfinite(report.max_momentary_lufs));
  EXPECT_NEAR(report.max_momentary_lufs, report.integrated_lufs, 0.5);
  EXPECT_TRUE(report.silence_segments.empty());

  ASSERT_TRUE(report.waveform_peaks.size() >= 19U && report.waveform_peaks.size() <= 21U);
  for (std::size_t i = 1; i + 1 < report.waveform_peaks.size(); ++i) {
    const auto& bin = report.waveform_peaks[i];
    EXPECT_NEAR(bin.peak_linear, amp, 0.01);
    EXPECT_NEAR(bin.rms_db, -15.01, 0.35);
    EXPECT_TRUE(bin.end_ms > bin.start_ms);
  }
}

TEST(AudioAnalyze, AlternatingToneAndSilence) {
  TempDir tmp("alt_silence");
  const std::filesystem::path wav_path = tmp.path / "alternating.wav";

  constexpr std::uint32_t kRate = 44100U;
  constexpr std::uint32_t kChannels = 2U;
  const float amp = static_cast<float>(std::pow(10.0, -12.0 / 20.0));

  // [0.0, 1.0) tone, [1.0, 1.8) silence (0.8s), [1.8, 2.8) tone, [2.8, 3.3) trailing silence (0.5s)
  std::vector<float> pcm;
  append_sine(pcm, kRate, kChannels, 1.0, 1000.0, amp);
  append_silence(pcm, kRate, kChannels, 0.8);
  append_sine(pcm, kRate, kChannels, 1.0, 1000.0, amp);
  append_silence(pcm, kRate, kChannels, 0.5);
  ASSERT_TRUE(write_f32_wav(wav_path, kRate, kChannels, pcm));

  AudioAnalyzeOptions opts;
  opts.peak_window_ms = 100U;
  opts.silence_threshold_db = -40.0F;
  opts.min_silence_ms = 300U;

  Expected<AudioAnalysisReport> res = analyze_media_audio(wav_path.string(), opts);
  ASSERT_TRUE(res.has_value());
  const AudioAnalysisReport& report = res.value();

  EXPECT_NEAR(report.duration_ms, 3300, 15);
  ASSERT_EQ(report.silence_segments.size(), 2U);

  EXPECT_NEAR(report.silence_segments[0].start_ms, 1000, 100);
  EXPECT_NEAR(report.silence_segments[0].end_ms, 1800, 100);
  EXPECT_EQ(report.silence_segments[0].duration_ms,
            report.silence_segments[0].end_ms - report.silence_segments[0].start_ms);
  EXPECT_NEAR(report.silence_segments[0].duration_ms, 800, 100);

  EXPECT_NEAR(report.silence_segments[1].start_ms, 2800, 100);
  EXPECT_NEAR(report.silence_segments[1].end_ms, 3300, 100);
  EXPECT_EQ(report.silence_segments[1].duration_ms,
            report.silence_segments[1].end_ms - report.silence_segments[1].start_ms);
  EXPECT_NEAR(report.silence_segments[1].duration_ms, 500, 100);
}

TEST(AudioAnalyze, PureSilenceAndNanSanitization) {
  TempDir tmp("silence_nan");

  // 1. Pure silence WAV
  {
    const std::filesystem::path silence_path = tmp.path / "pure_silence.wav";
    std::vector<float> pcm;
    append_silence(pcm, 48000U, 1U, 1.5);
    ASSERT_TRUE(write_f32_wav(silence_path, 48000U, 1U, pcm));

    Expected<AudioAnalysisReport> res = analyze_media_audio(silence_path.string());
    ASSERT_TRUE(res.has_value());
    const AudioAnalysisReport& report = res.value();

    EXPECT_NEAR(report.duration_ms, 1500, 15);
    EXPECT_EQ(report.integrated_lufs, yacut::core::kSilenceLufs);
    EXPECT_EQ(report.max_short_term_lufs, yacut::core::kSilenceLufs);
    EXPECT_EQ(report.max_momentary_lufs, yacut::core::kSilenceLufs);
    EXPECT_EQ(report.true_peak_dbtp, yacut::core::kSilenceLufs);
    ASSERT_EQ(report.silence_segments.size(), 1U);
    EXPECT_EQ(report.silence_segments[0].start_ms, 0);
    EXPECT_EQ(report.silence_segments[0].end_ms, report.duration_ms);
    EXPECT_EQ(report.silence_segments[0].duration_ms, report.duration_ms);
  }

  // 2. NaN / Inf samples are sanitized cleanly
  {
    const std::filesystem::path nan_path = tmp.path / "nan_inf.wav";
    std::vector<float> pcm;
    append_silence(pcm, 48000U, 1U, 0.5);
    pcm[100] = std::numeric_limits<float>::quiet_NaN();
    pcm[200] = std::numeric_limits<float>::infinity();
    pcm[300] = -std::numeric_limits<float>::infinity();
    ASSERT_TRUE(write_f32_wav(nan_path, 48000U, 1U, pcm));

    Expected<AudioAnalysisReport> res = analyze_media_audio(nan_path.string());
    ASSERT_TRUE(res.has_value());
    const AudioAnalysisReport& report = res.value();
    EXPECT_FALSE(report.waveform_peaks.empty());
    for (const auto& bin : report.waveform_peaks) {
      EXPECT_TRUE(std::isfinite(bin.peak_linear));
      EXPECT_TRUE(std::isfinite(bin.rms_db));
    }
    EXPECT_FALSE(std::isnan(report.integrated_lufs));
    EXPECT_FALSE(std::isnan(report.true_peak_dbtp));
  }
}

TEST(AudioAnalyze, RealAssetBgm11s) {
  const std::filesystem::path bgm = data_path("media-720p/bgm-11s.m4a");
  ASSERT_TRUE(std::filesystem::exists(bgm));

  Expected<AudioAnalysisReport> res = analyze_media_audio(bgm.string());
  ASSERT_TRUE(res.has_value());
  const AudioAnalysisReport& report = res.value();

  EXPECT_TRUE(report.duration_ms >= 10000 && report.duration_ms <= 12500);
  EXPECT_TRUE(report.sample_rate > 0U);
  EXPECT_TRUE(report.channel_count > 0U);
  EXPECT_TRUE(std::isfinite(report.integrated_lufs));
  EXPECT_TRUE(report.integrated_lufs > -70.0 && report.integrated_lufs < 0.0);
  EXPECT_TRUE(std::isfinite(report.max_short_term_lufs));
  EXPECT_TRUE(std::isfinite(report.max_momentary_lufs));
  EXPECT_TRUE(std::isfinite(report.true_peak_dbtp));
  EXPECT_FALSE(report.waveform_peaks.empty());

  for (const auto& bin : report.waveform_peaks) {
    EXPECT_TRUE(bin.end_ms >= bin.start_ms);
    EXPECT_TRUE(std::isfinite(bin.peak_linear) && bin.peak_linear >= 0.0F);
    EXPECT_TRUE(std::isfinite(bin.rms_db) && bin.rms_db >= -120.0F);
  }
}

TEST(AudioAnalyze, ErrorHandlingAndNoAudioStream) {
  // Empty path
  Expected<AudioAnalysisReport> empty_res = analyze_media_audio("");
  ASSERT_FALSE(empty_res.has_value());
  EXPECT_EQ(empty_res.error(), ErrorCode::invalid_argument);

  // Invalid options
  {
    AudioAnalyzeOptions bad;
    bad.peak_window_ms = 0U;
    Expected<AudioAnalysisReport> r = analyze_media_audio("dummy.wav", bad);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error(), ErrorCode::invalid_argument);
  }
  {
    AudioAnalyzeOptions bad;
    bad.min_silence_ms = 0U;
    Expected<AudioAnalysisReport> r = analyze_media_audio("dummy.wav", bad);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error(), ErrorCode::invalid_argument);
  }
  {
    AudioAnalyzeOptions bad;
    bad.silence_threshold_db = std::numeric_limits<float>::quiet_NaN();
    Expected<AudioAnalysisReport> r = analyze_media_audio("dummy.wav", bad);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error(), ErrorCode::invalid_argument);
  }
  {
    AudioAnalyzeOptions bad;
    bad.silence_threshold_db = 1.0F;
    Expected<AudioAnalysisReport> r = analyze_media_audio("dummy.wav", bad);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error(), ErrorCode::invalid_argument);
  }

  // Missing file -> container_open_failed
  Expected<AudioAnalysisReport> missing_res =
      analyze_media_audio("C:/nonexistent_yacut_audio_analyze_file_12345.wav");
  ASSERT_FALSE(missing_res.has_value());
  EXPECT_EQ(missing_res.error(), ErrorCode::container_open_failed);

  // Video-only file -> unsupported_format
  const std::filesystem::path video_only = data_path("media-720p/BigBuckBunny-720p.mp4");
  ASSERT_TRUE(std::filesystem::exists(video_only));
  Expected<AudioAnalysisReport> no_audio_res = analyze_media_audio(video_only.string());
  ASSERT_FALSE(no_audio_res.has_value());
  EXPECT_EQ(no_audio_res.error(), ErrorCode::unsupported_format);
}

TEST(AudioAnalyze, Stress20sMultiSegment) {
  TempDir tmp("stress_20s");
  const std::filesystem::path wav_path = tmp.path / "stress_20s.wav";

  constexpr std::uint32_t kRate = 48000U;
  constexpr std::uint32_t kChannels = 2U;
  const float amp = static_cast<float>(std::pow(10.0, -14.0 / 20.0));

  // 5 cycles of (2.5s tone + 1.5s silence) = 20.0s total
  std::vector<float> pcm;
  pcm.reserve(static_cast<std::size_t>(kRate) * kChannels * 20U);
  for (int i = 0; i < 5; ++i) {
    append_sine(pcm, kRate, kChannels, 2.5, 440.0 + static_cast<double>(i) * 110.0, amp);
    append_silence(pcm, kRate, kChannels, 1.5);
  }
  ASSERT_TRUE(write_f32_wav(wav_path, kRate, kChannels, pcm));

  Expected<AudioAnalysisReport> res = analyze_media_audio(wav_path.string());
  ASSERT_TRUE(res.has_value());
  const AudioAnalysisReport& report = res.value();

  EXPECT_NEAR(report.duration_ms, 20000, 25);
  EXPECT_EQ(report.sample_rate, kRate);
  EXPECT_EQ(report.channel_count, kChannels);
  EXPECT_TRUE(report.waveform_peaks.size() >= 198U && report.waveform_peaks.size() <= 202U);
  EXPECT_TRUE(std::isfinite(report.integrated_lufs));
  EXPECT_TRUE(std::isfinite(report.max_short_term_lufs));
  EXPECT_TRUE(std::isfinite(report.max_momentary_lufs));
  EXPECT_TRUE(std::isfinite(report.true_peak_dbtp));

  ASSERT_EQ(report.silence_segments.size(), 5U);
  std::int64_t prev_end = -1;
  for (std::size_t i = 0; i < report.silence_segments.size(); ++i) {
    const auto& seg = report.silence_segments[i];
    const std::int64_t expected_start = static_cast<std::int64_t>(i) * 4000 + 2500;
    const std::int64_t expected_end = expected_start + 1500;
    EXPECT_TRUE(seg.start_ms >= prev_end);
    EXPECT_NEAR(seg.start_ms, expected_start, 100);
    EXPECT_NEAR(seg.end_ms, expected_end, 100);
    EXPECT_EQ(seg.duration_ms, seg.end_ms - seg.start_ms);
    EXPECT_NEAR(seg.duration_ms, 1500, 100);
    prev_end = seg.end_ms;
  }
}

}  // namespace
