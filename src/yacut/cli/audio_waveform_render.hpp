// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <cstdint>
#include <string_view>
#include <vector>

#include "yacut/core/error.hpp"

namespace yacut::cli {

struct WaveformPeakSample {
  std::int64_t start_ms = 0;
  std::int64_t end_ms = 0;
  float peak_linear = 0.0F;
  float rms_db = -120.0F;
};

struct WaveformShortTermLufsSample {
  std::int64_t start_ms = 0;
  std::int64_t end_ms = 0;
  double lufs = -70.0;
};

struct WaveformSilenceSpan {
  std::int64_t start_ms = 0;
  std::int64_t end_ms = 0;
};

struct AudioWaveformRenderInput {
  std::int64_t duration_ms = 0;
  double integrated_lufs = -70.0;
  double true_peak_dbtp = -120.0;
  double lra_lu = 0.0;
  double estimated_bpm = 0.0;
  std::vector<WaveformPeakSample> peaks;
  std::vector<WaveformShortTermLufsSample> short_term_lufs;
  std::vector<WaveformSilenceSpan> silence_segments;
  std::vector<std::int64_t> video_cuts_ms;
  std::vector<std::int64_t> beat_timestamps_ms;
  std::vector<std::int64_t> energy_drops_ms;
};

// Render a 1600x520 dark high-contrast diagnostic waveform + LUFS PNG to `output_path`.
core::Status render_audio_waveform_png(const AudioWaveformRenderInput& input,
                                       std::string_view output_path);

}  // namespace yacut::cli
