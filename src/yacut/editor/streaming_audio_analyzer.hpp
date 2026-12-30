// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 编辑器层内部共享的单遍流式音频分析累加器（供 media_audio_analyze 与 draft_audio_analyze 复用）：
// - ITU-R BS.1770-4 / EBU R128 响度（综合/短期/瞬时/真峰值）、~500 ms 短期 LUFS 曲线与 LRA；
// - 固定时间窗波形峰值/RMS 包络与连续静音区间检测；
// - 可选单遍内联 core::BeatDetector（节拍/BPM/能量 Drop，零额外解码遍）。

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "yacut/core/audio_layout.hpp"
#include "yacut/core/dsp/beat_detector.hpp"
#include "yacut/core/dsp/loudness.hpp"
#include "yacut/editor/media_audio_analyze.hpp"

namespace yacut::editor::detail {

inline constexpr float kMinRmsDb = -120.0F;
inline constexpr double kMinRmsLinear = 1.0e-6;  // 20 * log10(1e-6) == -120 dB
inline constexpr std::size_t kShortTermBinHops = 5U;  // 5 * 100 ms == 500 ms

inline float sanitize_audio_sample(float x) noexcept { return std::isfinite(x) ? x : 0.0F; }

inline std::int64_t audio_frames_to_ms(std::uint64_t frames, std::uint32_t sample_rate) noexcept {
  return static_cast<std::int64_t>(
      std::llround(static_cast<double>(frames) * 1000.0 / static_cast<double>(sample_rate)));
}

class StreamingAudioAnalyzer final {
 public:
  StreamingAudioAnalyzer(std::uint32_t sample_rate, core::ChannelLayout layout,
                         const AudioAnalyzeOptions& options)
      : sample_rate_(std::max<std::uint32_t>(sample_rate, 1U)),
        channels_(std::max<std::uint32_t>(layout.channels, 1U)),
        options_(options),
        meter_(sample_rate_, layout),
        hop_frames_(std::max<std::size_t>(
            1U, static_cast<std::size_t>(std::llround(static_cast<double>(sample_rate_) * 0.1)))),
        meter_hop_rem_(hop_frames_),
        window_frames_(std::max<std::uint64_t>(
            1U, static_cast<std::uint64_t>(std::llround(
                    static_cast<double>(sample_rate_) *
                    static_cast<double>(options.peak_window_ms) * 0.001)))) {
    if (options_.detect_beats) {
      beat_detector_.emplace(sample_rate_);
    }
  }

  void process_interleaved(std::span<const float> interleaved, std::size_t frames) {
    if (frames == 0U || interleaved.size() < frames * static_cast<std::size_t>(channels_)) {
      return;
    }

    // 1. 按精确 100 ms hop 边界喂入 LoudnessMeter，同步采样 500 ms 短期 LUFS 曲线与 LRA 块。
    std::size_t offset = 0U;
    while (offset < frames) {
      const std::size_t chunk = std::min(frames - offset, meter_hop_rem_);
      const std::span<const float> sub =
          interleaved.subspan(offset * static_cast<std::size_t>(channels_),
                              chunk * static_cast<std::size_t>(channels_));
      meter_.process_interleaved(sub, chunk);
      meter_total_frames_ += chunk;
      meter_hop_rem_ -= chunk;
      offset += chunk;

      if (meter_hop_rem_ == 0U) {
        meter_hop_rem_ = hop_frames_;
        on_loudness_hop_completed();
      }
    }

    // 2. 单遍内联喂入 BeatDetector（仅在 options.detect_beats == true 时启用）。
    if (beat_detector_.has_value()) {
      beat_detector_->push_interleaved(interleaved.data(), frames, channels_);
    }

    // 3. 累计波形峰值 / RMS 包络并流式检测静音段。
    const std::size_t ch = static_cast<std::size_t>(channels_);
    for (std::size_t f = 0U; f < frames; ++f) {
      const std::size_t base = f * ch;
      for (std::size_t c = 0U; c < ch; ++c) {
        const float x = sanitize_audio_sample(interleaved[base + c]);
        const float abs_x = std::fabs(x);
        if (abs_x > bin_peak_) {
          bin_peak_ = abs_x;
        }
        bin_sum_sq_ += static_cast<double>(x) * static_cast<double>(x);
      }
      ++bin_frames_;
      ++total_frames_;
      if (bin_frames_ >= window_frames_) {
        flush_bin();
      }
    }
  }

  AudioAnalysisReport finalize() {
    if (bin_frames_ > 0U) {
      flush_bin();
    }
    flush_silence();

    if (meter_total_frames_ > st_bin_start_frame_) {
      const double s_lufs = meter_.short_term_lufs();
      const double m_lufs = meter_.momentary_lufs();
      const double bin_lufs =
          std::isfinite(s_lufs) ? s_lufs : (std::isfinite(m_lufs) ? m_lufs : core::kSilenceLufs);
      short_term_lufs_.push_back(ShortTermLufsBin{
          audio_frames_to_ms(st_bin_start_frame_, sample_rate_),
          audio_frames_to_ms(meter_total_frames_, sample_rate_),
          bin_lufs,
      });
      st_bin_start_frame_ = meter_total_frames_;
    }

    AudioAnalysisReport report;
    report.duration_ms = audio_frames_to_ms(total_frames_, sample_rate_);
    report.sample_rate = sample_rate_;
    report.channel_count = channels_;
    report.integrated_lufs = meter_.integrated_lufs();
    report.max_short_term_lufs = max_short_term_lufs_;
    report.max_momentary_lufs = max_momentary_lufs_;
    report.true_peak_dbtp = meter_.true_peak_dbtp();
    report.lra_lu = compute_lra_lu(report.integrated_lufs);
    report.waveform_peaks = std::move(waveform_peaks_);
    report.short_term_lufs = std::move(short_term_lufs_);
    report.silence_segments = std::move(silence_segments_);

    if (beat_detector_.has_value()) {
      core::BeatAnalysisResult beats = beat_detector_->finalize();
      report.beats_analyzed = true;
      report.estimated_bpm = beats.estimated_bpm;
      report.bpm_confidence = beats.bpm_confidence;
      report.beat_timestamps_ms = std::move(beats.beat_timestamps_ms);
      report.energy_drops_ms = std::move(beats.energy_drops_ms);
    }
    return report;
  }

 private:
  void on_loudness_hop_completed() {
    ++completed_hops_;
    const double m_lufs = meter_.momentary_lufs();
    if (std::isfinite(m_lufs) && m_lufs > max_momentary_lufs_) {
      max_momentary_lufs_ = m_lufs;
    }
    const double s_lufs = meter_.short_term_lufs();
    if (std::isfinite(s_lufs)) {
      if (s_lufs > max_short_term_lufs_) {
        max_short_term_lufs_ = s_lufs;
      }
      if (s_lufs >= -70.0) {
        lra_short_term_blocks_.push_back(s_lufs);
      }
    }

    if ((completed_hops_ % kShortTermBinHops) == 0U) {
      const double bin_lufs =
          std::isfinite(s_lufs) ? s_lufs : (std::isfinite(m_lufs) ? m_lufs : core::kSilenceLufs);
      short_term_lufs_.push_back(ShortTermLufsBin{
          audio_frames_to_ms(st_bin_start_frame_, sample_rate_),
          audio_frames_to_ms(meter_total_frames_, sample_rate_),
          bin_lufs,
      });
      st_bin_start_frame_ = meter_total_frames_;
    }
  }

  double compute_lra_lu(double integrated_lufs) const {
    if (!std::isfinite(integrated_lufs) || lra_short_term_blocks_.size() < 2U) {
      return 0.0;
    }
    const double rel_gate = integrated_lufs - 20.0;
    std::vector<double> gated;
    gated.reserve(lra_short_term_blocks_.size());
    for (double v : lra_short_term_blocks_) {
      if (v >= -70.0 && v >= rel_gate) {
        gated.push_back(v);
      }
    }
    if (gated.size() < 2U) {
      return 0.0;
    }
    std::sort(gated.begin(), gated.end());
    auto percentile = [&](double p) noexcept -> double {
      const double pos = p * static_cast<double>(gated.size() - 1U);
      const auto lo = static_cast<std::size_t>(std::floor(pos));
      const auto hi = std::min(lo + 1U, gated.size() - 1U);
      const double frac = pos - static_cast<double>(lo);
      return gated[lo] * (1.0 - frac) + gated[hi] * frac;
    };
    return std::max(0.0, percentile(0.95) - percentile(0.10));
  }

  void flush_bin() {
    if (bin_frames_ == 0U) {
      return;
    }
    const std::uint64_t end_frame = bin_start_frame_ + bin_frames_;
    const double mean_sq =
        bin_sum_sq_ / static_cast<double>(bin_frames_ * static_cast<std::uint64_t>(channels_));
    const double rms = (mean_sq > 0.0 && std::isfinite(mean_sq)) ? std::sqrt(mean_sq) : 0.0;
    const float rms_db = (rms <= kMinRmsLinear)
                             ? kMinRmsDb
                             : std::max(kMinRmsDb, static_cast<float>(20.0 * std::log10(rms)));

    WaveformPeakBin bin;
    bin.start_ms = audio_frames_to_ms(bin_start_frame_, sample_rate_);
    bin.end_ms = audio_frames_to_ms(end_frame, sample_rate_);
    bin.peak_linear = std::isfinite(bin_peak_) ? bin_peak_ : 0.0F;
    bin.rms_db = std::isfinite(rms_db) ? rms_db : kMinRmsDb;
    waveform_peaks_.push_back(bin);

    if (bin.rms_db <= options_.silence_threshold_db) {
      if (!in_silence_) {
        in_silence_ = true;
        silence_start_ms_ = bin.start_ms;
      }
      silence_end_ms_ = bin.end_ms;
    } else {
      flush_silence();
    }

    bin_start_frame_ = end_frame;
    bin_frames_ = 0U;
    bin_peak_ = 0.0F;
    bin_sum_sq_ = 0.0;
  }

  void flush_silence() {
    if (!in_silence_) {
      return;
    }
    const std::int64_t dur_ms = silence_end_ms_ - silence_start_ms_;
    if (dur_ms >= static_cast<std::int64_t>(options_.min_silence_ms)) {
      silence_segments_.push_back(SilenceSegment{silence_start_ms_, silence_end_ms_, dur_ms});
    }
    in_silence_ = false;
  }

  std::uint32_t sample_rate_ = 48000U;
  std::uint32_t channels_ = 2U;
  AudioAnalyzeOptions options_{};
  core::LoudnessMeter meter_;
  std::optional<core::BeatDetector> beat_detector_;

  std::size_t hop_frames_ = 4800U;
  std::size_t meter_hop_rem_ = 4800U;
  std::uint64_t meter_total_frames_ = 0U;
  std::uint64_t st_bin_start_frame_ = 0U;
  std::uint64_t completed_hops_ = 0U;
  std::uint64_t window_frames_ = 4800U;

  std::uint64_t total_frames_ = 0U;
  std::uint64_t bin_start_frame_ = 0U;
  std::uint64_t bin_frames_ = 0U;
  float bin_peak_ = 0.0F;
  double bin_sum_sq_ = 0.0;

  double max_momentary_lufs_ = core::kSilenceLufs;
  double max_short_term_lufs_ = core::kSilenceLufs;

  bool in_silence_ = false;
  std::int64_t silence_start_ms_ = 0;
  std::int64_t silence_end_ms_ = 0;

  std::vector<double> lra_short_term_blocks_;
  std::vector<WaveformPeakBin> waveform_peaks_;
  std::vector<ShortTermLufsBin> short_term_lufs_;
  std::vector<SilenceSegment> silence_segments_;
};

}  // namespace yacut::editor::detail
