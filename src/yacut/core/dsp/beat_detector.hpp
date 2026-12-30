// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 零外部依赖 C++20 流式节拍/BPM/能量 Drop 检测器：
// - 1024 点 Hann 窗 + 512 点 hop + 原地基-2 Cooley-Tukey FFT；
// - 低频（40–160 Hz 底鼓段）加权的对数幅度谱通量（Log-magnitude Spectral Flux）；
// - 局部滑动均值自适应阈值 + 峰值拾取（最小间隔 ~180 ms）；
// - [60, 180] BPM 区间归一化自相关（偏好 [85, 165] BPM 防止倍频/半频误判）与相位对齐节拍网格；
// - 1.5 s 滑动 RMS 能量曲线跃升检测（静默/铺垫 -> 持续 >= +4.5 dB 且维持 >= 1.5 s 的 Drop）。

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "yacut/export.hpp"

namespace yacut::core {

struct BeatAnalysisResult {
  double estimated_bpm = 0.0;
  double bpm_confidence = 0.0;  // [0.0, 1.0]
  std::vector<std::int64_t> beat_timestamps_ms;
  std::vector<std::int64_t> energy_drops_ms;
};

class YACUT_API BeatDetector final {
 public:
  static constexpr std::size_t kFftSize = 1024U;
  static constexpr std::size_t kHopSize = 512U;
  static constexpr std::size_t kNumBins = kFftSize / 2U + 1U;

  explicit BeatDetector(std::uint32_t sample_rate);

  void reset() noexcept;

  // 流式输入交错 float32 PCM（内部自动下混单声道并清洗 NaN/Inf）。
  void push_interleaved(const float* samples, std::size_t frames, std::uint32_t channels);

  // 结束流式输入并计算 BPM、置信度、节拍时间戳与能量 Drop 列表。
  BeatAnalysisResult finalize();

  std::uint32_t sample_rate() const noexcept { return sample_rate_; }
  std::uint64_t total_frames() const noexcept { return total_frames_; }

 private:
  void process_frame();

  std::uint32_t sample_rate_ = 48000U;
  std::uint64_t total_frames_ = 0U;

  std::array<double, kFftSize> hann_window_{};
  std::array<double, kNumBins> bin_weights_{};
  std::array<float, kFftSize> frame_buf_{};
  std::size_t frame_fill_ = 0U;

  std::array<double, kNumBins> prev_log_mag_{};
  bool has_prev_frame_ = false;

  std::vector<double> onset_env_;
  std::vector<double> hop_msq_;
};

}  // namespace yacut::core
