// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 单素材基础音频感知与分析引擎（analyze_media_audio）：
//
// - 只订阅音频流、单遍流式解码，跳过视频解码与整文件 PCM 缓存；
// - 复用 core::LoudnessMeter 输出 ITU-R BS.1770-4 综合/最大短期/最大瞬时响度（LUFS）
//   与 4x 过采样真峰值（dBTP）；
// - 同时按固定时间窗累计波形峰值/RMS 包络并检测连续静音区间（含尾部静音）。

#include <cstdint>
#include <string_view>
#include <vector>

#include "yacut/core/dsp/loudness.hpp"
#include "yacut/core/error.hpp"
#include "yacut/export.hpp"

namespace yacut::editor {

struct AudioAnalyzeOptions {
  std::uint32_t peak_window_ms = 100U;
  float silence_threshold_db = -40.0F;
  std::uint32_t min_silence_ms = 300U;
};

struct WaveformPeakBin {
  std::int64_t start_ms = 0;
  std::int64_t end_ms = 0;
  float peak_linear = 0.0F;
  float rms_db = -120.0F;
};

struct SilenceSegment {
  std::int64_t start_ms = 0;
  std::int64_t end_ms = 0;
  std::int64_t duration_ms = 0;
};

struct AudioAnalysisReport {
  std::int64_t duration_ms = 0;
  std::uint32_t sample_rate = 0;
  std::uint32_t channel_count = 0;
  double integrated_lufs = core::kSilenceLufs;
  double max_short_term_lufs = core::kSilenceLufs;
  double max_momentary_lufs = core::kSilenceLufs;
  double true_peak_dbtp = core::kSilenceLufs;
  std::vector<WaveformPeakBin> waveform_peaks;
  std::vector<SilenceSegment> silence_segments;
};

// 单素材单遍音频响度、波形包络与静音区间分析（只读音频流，不解码视频）。
YACUT_API core::Expected<AudioAnalysisReport> analyze_media_audio(
    std::string_view media_path, const AudioAnalyzeOptions& options = {});

}  // namespace yacut::editor
