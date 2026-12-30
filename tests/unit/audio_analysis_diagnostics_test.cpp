// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "support/test_framework.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "yacut/core/dsp/beat_detector.hpp"
#include "yacut/editor/draft_audio_analyze.hpp"

namespace {

}  // namespace

TEST(AudioDiagnostics, BeatDetectorSynthetic120BpmDropAndSilence) {
  constexpr std::uint32_t kSr = 48000U;
  constexpr double kDurationSec = 10.0;
  const std::size_t total_frames = static_cast<std::size_t>(kSr * kDurationSec);
  std::vector<float> pcm(total_frames * 2U, 0.0F);

  // 120 BPM = 1 kick every 0.5 s (80 Hz decaying sine burst).
  // Quiet buildup [0..4s) at 0.12 amp, then sustained Drop at 4.0s at 0.85 amp (+17 dB jump).
  constexpr double kTwoPi = 6.28318530717958647692;
  for (std::size_t i = 0; i < total_frames; ++i) {
    const double t = static_cast<double>(i) / static_cast<double>(kSr);
    const double beat_phase = std::fmod(t, 0.5);
    const double env = std::exp(-beat_phase * 28.0);
    const double section_gain = (t >= 4.0) ? 0.85 : 0.12;
    const float sample =
        static_cast<float>(section_gain * env * std::sin(kTwoPi * 90.0 * beat_phase));
    pcm[i * 2U + 0U] = sample;
    pcm[i * 2U + 1U] = sample;
  }

  yacut::core::BeatDetector det(kSr);
  constexpr std::size_t kChunk = 1024U;
  for (std::size_t off = 0; off < total_frames; off += kChunk) {
    const std::size_t n = std::min(kChunk, total_frames - off);
    det.push_interleaved(pcm.data() + off * 2U, n, 2U);
  }
  const yacut::core::BeatAnalysisResult res = det.finalize();
  EXPECT_TRUE(std::isfinite(res.estimated_bpm));
  EXPECT_NEAR(res.estimated_bpm, 120.0, 2.0);
  EXPECT_TRUE(res.bpm_confidence > 0.25);
  EXPECT_FALSE(res.beat_timestamps_ms.empty());
  EXPECT_FALSE(res.energy_drops_ms.empty());

  // Silence and very short (< 2 s) clip edge cases: finite, zero NaN/Inf.
  yacut::core::BeatDetector silent_det(kSr);
  std::vector<float> zeros(kSr, 0.0F);  // 0.5 s stereo silence
  silent_det.push_interleaved(zeros.data(), zeros.size() / 2U, 2U);
  const yacut::core::BeatAnalysisResult silent_res = silent_det.finalize();
  EXPECT_TRUE(std::isfinite(silent_res.estimated_bpm));
  EXPECT_TRUE(std::isfinite(silent_res.bpm_confidence));
  EXPECT_EQ(silent_res.estimated_bpm, 0.0);
  EXPECT_TRUE(silent_res.beat_timestamps_ms.empty());
  EXPECT_TRUE(silent_res.energy_drops_ms.empty());
}

TEST(AudioDiagnostics, DraftAudioAtAndAnalyzeEditorApi) {
  const std::filesystem::path data_root =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data";
  const std::filesystem::path draft30 =
      data_root / "drafts" / "30-preview-generator-lua-vector-multi-outlet-720p.json";
  ASSERT_TRUE(std::filesystem::exists(draft30));

  // 1) Draft audio snapshot via offline AudioPipeline
  const auto snap_exp = yacut::editor::inspect_draft_audio_at(
      draft30.generic_string(), data_root.generic_string(), {500, 2000}, 100U);
  ASSERT_TRUE(snap_exp.has_value());
  ASSERT_EQ(snap_exp.value().size(), 2U);
  EXPECT_EQ(snap_exp.value()[0].timestamp_ms, 500);
  EXPECT_EQ(snap_exp.value()[1].timestamp_ms, 2000);
  EXPECT_TRUE(std::isfinite(snap_exp.value()[0].mix_rms_db));
  EXPECT_TRUE(std::isfinite(snap_exp.value()[0].mix_peak_db));
  ASSERT_FALSE(snap_exp.value()[0].active_tracks.empty());
  const auto& tr = snap_exp.value()[0].active_tracks[0];
  EXPECT_FALSE(tr.track_id.empty());
  EXPECT_FALSE(tr.clip_id.empty());
  EXPECT_TRUE(std::isfinite(tr.effective_gain_db));
  EXPECT_TRUE(std::isfinite(tr.track_rms_db));
  EXPECT_TRUE(std::isfinite(tr.track_peak_db));

  // 2) Full-draft offline audio analysis with beats enabled
  yacut::editor::AudioAnalyzeOptions opts{};
  opts.detect_beats = true;
  const auto an_exp = yacut::editor::analyze_draft_audio(
      draft30.generic_string(), data_root.generic_string(), opts);
  ASSERT_TRUE(an_exp.has_value());
  const auto& rep = an_exp.value();
  EXPECT_TRUE(rep.audio.duration_ms > 0);
  EXPECT_TRUE(rep.audio.beats_analyzed);
  EXPECT_FALSE(std::isnan(rep.audio.integrated_lufs));
  EXPECT_FALSE(std::isnan(rep.audio.true_peak_dbtp));
  EXPECT_TRUE(std::isfinite(rep.audio.lra_lu));
  EXPECT_FALSE(rep.audio.waveform_peaks.empty());
  EXPECT_FALSE(rep.audio.short_term_lufs.empty());

  // 3) Audible media file analysis with beats + finite LUFS/dBTP
  const std::filesystem::path bgm = data_root / "media-720p" / "bgm-11s.m4a";
  if (std::filesystem::exists(bgm)) {
    const auto bgm_exp = yacut::editor::analyze_media_audio(bgm.generic_string(), opts);
    ASSERT_TRUE(bgm_exp.has_value());
    EXPECT_TRUE(bgm_exp.value().beats_analyzed);
    EXPECT_TRUE(std::isfinite(bgm_exp.value().integrated_lufs));
    EXPECT_TRUE(std::isfinite(bgm_exp.value().true_peak_dbtp));
    EXPECT_TRUE(std::isfinite(bgm_exp.value().lra_lu));
    EXPECT_FALSE(bgm_exp.value().short_term_lufs.empty());
  }
}
