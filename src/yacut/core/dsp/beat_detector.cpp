// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/dsp/beat_detector.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numeric>

namespace yacut::core {
namespace {

constexpr double kPi = 3.1415926535897932384626433832795;
constexpr double kLogCompressionGamma = 10.0;
constexpr double kMinBpm = 60.0;
constexpr double kMaxBpm = 180.0;
constexpr double kPrefMinBpm = 85.0;
constexpr double kPrefMaxBpm = 165.0;
constexpr double kMinDurationSec = 2.0;
constexpr double kMinPeakGapSec = 0.180;
constexpr double kDropWindowSec = 1.5;
constexpr double kDropJumpDb = 4.5;
constexpr double kDropMinPostDb = -45.0;
constexpr double kDropMinGapSec = 3.0;
constexpr double kFloorDb = -80.0;

inline float sanitize(float x) noexcept { return std::isfinite(x) ? x : 0.0F; }

// 原地迭代基-2 Cooley-Tukey FFT（N 必须为 2 的幂）。
void fft_radix2_inplace(std::array<double, BeatDetector::kFftSize>& re,
                        std::array<double, BeatDetector::kFftSize>& im) noexcept {
  constexpr std::size_t n = BeatDetector::kFftSize;

  for (std::size_t i = 1U, j = 0U; i < n; ++i) {
    std::size_t bit = n >> 1U;
    for (; (j & bit) != 0U; bit >>= 1U) {
      j ^= bit;
    }
    j ^= bit;
    if (i < j) {
      std::swap(re[i], re[j]);
      std::swap(im[i], im[j]);
    }
  }

  for (std::size_t len = 2U; len <= n; len <<= 1U) {
    const double ang = -2.0 * kPi / static_cast<double>(len);
    const double wlen_re = std::cos(ang);
    const double wlen_im = std::sin(ang);
    const std::size_t half = len >> 1U;
    for (std::size_t i = 0U; i < n; i += len) {
      double w_re = 1.0;
      double w_im = 0.0;
      for (std::size_t j = 0U; j < half; ++j) {
        const std::size_t u = i + j;
        const std::size_t v = u + half;
        const double vr = re[v] * w_re - im[v] * w_im;
        const double vi = re[v] * w_im + im[v] * w_re;
        re[v] = re[u] - vr;
        im[v] = im[u] - vi;
        re[u] += vr;
        im[u] += vi;
        const double next_re = w_re * wlen_re - w_im * wlen_im;
        w_im = w_re * wlen_im + w_im * wlen_re;
        w_re = next_re;
      }
    }
  }
}

double tempo_preference_weight(double bpm) noexcept {
  if (bpm >= kPrefMinBpm && bpm <= kPrefMaxBpm) {
    return 1.0;
  }
  if (bpm < kPrefMinBpm) {
    const double t = std::clamp((bpm - kMinBpm) / (kPrefMinBpm - kMinBpm), 0.0, 1.0);
    return 0.78 + 0.22 * t;
  }
  const double t = std::clamp((kMaxBpm - bpm) / (kMaxBpm - kPrefMaxBpm), 0.0, 1.0);
  return 0.82 + 0.18 * t;
}

double msq_to_db(double mean_sq) noexcept {
  if (!(mean_sq > 0.0) || !std::isfinite(mean_sq)) {
    return kFloorDb;
  }
  return std::clamp(10.0 * std::log10(mean_sq), kFloorDb, 0.0);
}

std::vector<double> compute_local_mean(const std::vector<double>& x, std::size_t half_win) {
  const std::size_t n = x.size();
  std::vector<double> prefix(n + 1U, 0.0);
  for (std::size_t i = 0U; i < n; ++i) {
    prefix[i + 1U] = prefix[i] + x[i];
  }
  std::vector<double> mean(n, 0.0);
  for (std::size_t i = 0U; i < n; ++i) {
    const std::size_t lo = (i > half_win) ? (i - half_win) : 0U;
    const std::size_t hi = std::min(n, i + half_win + 1U);
    mean[i] = (prefix[hi] - prefix[lo]) / static_cast<double>(hi - lo);
  }
  return mean;
}

std::vector<std::size_t> pick_onset_peaks(const std::vector<double>& onset,
                                          const std::vector<double>& local_mean,
                                          double global_mean, std::size_t min_gap) {
  const std::size_t n = onset.size();
  std::vector<std::size_t> peaks;
  if (n < 3U) {
    return peaks;
  }
  for (std::size_t i = 1U; i + 1U < n; ++i) {
    const double thresh = local_mean[i] * 1.35 + global_mean * 0.15;
    if (onset[i] <= thresh || onset[i] < onset[i - 1U] || onset[i] <= onset[i + 1U]) {
      continue;
    }
    if (!peaks.empty() && (i - peaks.back()) < min_gap) {
      if (onset[i] > onset[peaks.back()]) {
        peaks.back() = i;
      }
    } else {
      peaks.push_back(i);
    }
  }
  return peaks;
}

double compute_normalized_acf(const std::vector<double>& odf, std::size_t lag) noexcept {
  const std::size_t n = odf.size();
  if (lag == 0U || lag >= n) {
    return 0.0;
  }
  double dot = 0.0;
  double sum_a = 0.0;
  double sum_b = 0.0;
  const std::size_t count = n - lag;
  for (std::size_t i = 0U; i < count; ++i) {
    const double a = odf[i];
    const double b = odf[i + lag];
    dot += a * b;
    sum_a += a * a;
    sum_b += b * b;
  }
  const double denom = std::sqrt(sum_a * sum_b);
  return (denom > 1e-12 && std::isfinite(denom)) ? std::clamp(dot / denom, 0.0, 1.0) : 0.0;
}

std::vector<std::int64_t> detect_energy_drops(const std::vector<double>& hop_msq,
                                              std::uint32_t sample_rate, double hop_rate) {
  std::vector<std::int64_t> drops;
  const std::size_t n = hop_msq.size();
  const auto win_frames =
      std::max<std::size_t>(2U, static_cast<std::size_t>(std::llround(kDropWindowSec * hop_rate)));
  if (n < 2U * win_frames) {
    return drops;
  }

  std::vector<double> prefix(n + 1U, 0.0);
  for (std::size_t i = 0U; i < n; ++i) {
    prefix[i + 1U] = prefix[i] + hop_msq[i];
  }

  auto range_db = [&](std::size_t lo, std::size_t hi) noexcept -> double {
    if (hi <= lo) {
      return kFloorDb;
    }
    return msq_to_db((prefix[hi] - prefix[lo]) / static_cast<double>(hi - lo));
  };

  const std::size_t half_win = std::max<std::size_t>(1U, win_frames / 2U);
  const std::size_t min_gap =
      std::max<std::size_t>(1U, static_cast<std::size_t>(std::llround(kDropMinGapSec * hop_rate)));

  std::vector<double> jump_curve(n, 0.0);
  for (std::size_t t = win_frames; t + win_frames <= n; ++t) {
    const double pre_db = range_db(t - win_frames, t);
    const double post_db = range_db(t, t + win_frames);
    const double jump = post_db - pre_db;
    if (jump < kDropJumpDb || post_db < kDropMinPostDb) {
      continue;
    }
    // 确认 1.5 s 窗口前后两半均维持明显跃升，过滤瞬态单拍尖峰。
    const double post_h1 = range_db(t, t + half_win);
    const double post_h2 = range_db(t + half_win, t + win_frames);
    if (post_h1 - pre_db >= 3.0 && post_h2 - pre_db >= 3.0) {
      jump_curve[t] = jump;
    }
  }

  std::vector<std::size_t> drop_frames;
  for (std::size_t t = win_frames; t + win_frames <= n; ++t) {
    if (jump_curve[t] <= 0.0) {
      continue;
    }
    const double prev_val = (t > 0U) ? jump_curve[t - 1U] : 0.0;
    const double next_val = (t + 1U < n) ? jump_curve[t + 1U] : 0.0;
    if (jump_curve[t] < prev_val || jump_curve[t] < next_val) {
      continue;
    }
    if (!drop_frames.empty() && (t - drop_frames.back()) < min_gap) {
      if (jump_curve[t] > jump_curve[drop_frames.back()]) {
        drop_frames.back() = t;
      }
    } else {
      drop_frames.push_back(t);
    }
  }

  drops.reserve(drop_frames.size());
  for (std::size_t t : drop_frames) {
    const double ms = static_cast<double>(t * BeatDetector::kHopSize) * 1000.0 /
                      static_cast<double>(sample_rate);
    drops.push_back(static_cast<std::int64_t>(std::llround(ms)));
  }
  return drops;
}

}  // namespace

BeatDetector::BeatDetector(std::uint32_t sample_rate)
    : sample_rate_(std::max<std::uint32_t>(sample_rate, 8000U)) {
  for (std::size_t i = 0U; i < kFftSize; ++i) {
    hann_window_[i] =
        0.5 * (1.0 - std::cos(2.0 * kPi * static_cast<double>(i) / static_cast<double>(kFftSize - 1U)));
  }
  const double bin_hz = static_cast<double>(sample_rate_) / static_cast<double>(kFftSize);
  for (std::size_t k = 0U; k < kNumBins; ++k) {
    if (k == 0U) {
      bin_weights_[k] = 0.0;
      continue;
    }
    const double freq = static_cast<double>(k) * bin_hz;
    // 40–160 Hz 低频底鼓段加权，提升人声/混音场景下的节拍锁定精度。
    bin_weights_[k] = (freq >= 40.0 && freq <= 160.0) ? 2.5 : 1.0;
  }
  reset();
}

void BeatDetector::reset() noexcept {
  total_frames_ = 0U;
  frame_buf_.fill(0.0F);
  frame_fill_ = 0U;
  prev_log_mag_.fill(0.0);
  has_prev_frame_ = false;
  onset_env_.clear();
  hop_msq_.clear();
}

void BeatDetector::push_interleaved(const float* samples, std::size_t frames,
                                    std::uint32_t channels) {
  if (samples == nullptr || frames == 0U || channels == 0U) {
    return;
  }
  const float inv_ch = 1.0F / static_cast<float>(channels);
  const std::size_t ch = static_cast<std::size_t>(channels);
  for (std::size_t f = 0U; f < frames; ++f) {
    float mono = 0.0F;
    const std::size_t base = f * ch;
    for (std::size_t c = 0U; c < ch; ++c) {
      mono += sanitize(samples[base + c]);
    }
    frame_buf_[frame_fill_++] = mono * inv_ch;
    ++total_frames_;
    if (frame_fill_ == kFftSize) {
      process_frame();
      std::memmove(frame_buf_.data(), frame_buf_.data() + kHopSize, kHopSize * sizeof(float));
      frame_fill_ = kHopSize;
    }
  }
}

void BeatDetector::process_frame() {
  double hop_energy = 0.0;
  for (std::size_t i = 0U; i < kHopSize; ++i) {
    const double s = static_cast<double>(frame_buf_[i]);
    hop_energy += s * s;
  }
  hop_msq_.push_back(hop_energy / static_cast<double>(kHopSize));

  std::array<double, kFftSize> re{};
  std::array<double, kFftSize> im{};
  for (std::size_t i = 0U; i < kFftSize; ++i) {
    re[i] = static_cast<double>(frame_buf_[i]) * hann_window_[i];
  }
  fft_radix2_inplace(re, im);

  double flux = 0.0;
  for (std::size_t k = 0U; k < kNumBins; ++k) {
    const double mag = std::hypot(re[k], im[k]);
    const double log_mag = std::log1p(kLogCompressionGamma * mag);
    if (has_prev_frame_) {
      const double diff = log_mag - prev_log_mag_[k];
      if (diff > 0.0) {
        flux += bin_weights_[k] * diff;
      }
    }
    prev_log_mag_[k] = log_mag;
  }
  has_prev_frame_ = true;
  onset_env_.push_back(std::isfinite(flux) ? flux : 0.0);
}

BeatAnalysisResult BeatDetector::finalize() {
  BeatAnalysisResult result;
  const double duration_sec =
      static_cast<double>(total_frames_) / static_cast<double>(sample_rate_);
  const std::size_t n = onset_env_.size();
  if (duration_sec < kMinDurationSec || n < 8U) {
    return result;
  }

  const double max_msq =
      hop_msq_.empty() ? 0.0 : *std::max_element(hop_msq_.begin(), hop_msq_.end());
  if (!(max_msq > 1e-10)) {
    return result;
  }

  const double hop_rate = static_cast<double>(sample_rate_) / static_cast<double>(kHopSize);
  result.energy_drops_ms = detect_energy_drops(hop_msq_, sample_rate_, hop_rate);

  const double max_onset = *std::max_element(onset_env_.begin(), onset_env_.end());
  if (!(max_onset > 1e-6)) {
    return result;
  }

  const auto half_win =
      std::max<std::size_t>(2U, static_cast<std::size_t>(std::llround(0.35 * hop_rate)));
  const std::vector<double> local_mean = compute_local_mean(onset_env_, half_win);
  const double global_mean =
      std::accumulate(onset_env_.begin(), onset_env_.end(), 0.0) / static_cast<double>(n);

  std::vector<double> odf(n, 0.0);
  for (std::size_t i = 0U; i < n; ++i) {
    odf[i] = std::max(0.0, onset_env_[i] - local_mean[i]);
  }

  const auto min_gap =
      std::max<std::size_t>(1U, static_cast<std::size_t>(std::llround(kMinPeakGapSec * hop_rate)));
  const std::vector<std::size_t> peaks =
      pick_onset_peaks(onset_env_, local_mean, global_mean, min_gap);

  const auto min_lag = std::max<std::size_t>(
      1U, static_cast<std::size_t>(std::floor(60.0 * hop_rate / kMaxBpm)));
  const auto max_lag = std::min<std::size_t>(
      n - 1U, static_cast<std::size_t>(std::ceil(60.0 * hop_rate / kMinBpm)));
  if (min_lag >= max_lag) {
    return result;
  }

  std::vector<double> acf(max_lag + 1U, 0.0);
  std::vector<double> acf_vals;
  acf_vals.reserve(max_lag - min_lag + 1U);
  for (std::size_t lag = min_lag; lag <= max_lag; ++lag) {
    acf[lag] = compute_normalized_acf(odf, lag);
    acf_vals.push_back(acf[lag]);
  }

  std::size_t best_lag = min_lag;
  double best_score = -1.0;
  for (std::size_t lag = min_lag; lag <= max_lag; ++lag) {
    const double bpm = 60.0 * hop_rate / static_cast<double>(lag);
    const double harmonic = (2U * lag <= max_lag) ? (0.25 * acf[2U * lag]) : 0.0;
    const double score = tempo_preference_weight(bpm) * (acf[lag] + harmonic);
    if (score > best_score) {
      best_score = score;
      best_lag = lag;
    }
  }

  std::nth_element(acf_vals.begin(), acf_vals.begin() + static_cast<std::ptrdiff_t>(acf_vals.size() / 2U),
                   acf_vals.end());
  const double median_acf = acf_vals[acf_vals.size() / 2U];
  const double raw_acf = acf[best_lag];
  const double confidence =
      (raw_acf > 1e-6) ? std::clamp((raw_acf - median_acf) / std::max(1.0 - median_acf, 1e-6), 0.0, 1.0)
                       : 0.0;
  if (confidence < 0.05) {
    return result;
  }

  double refined_lag = static_cast<double>(best_lag);
  if (best_lag > min_lag && best_lag < max_lag) {
    const double y0 = acf[best_lag - 1U];
    const double y1 = acf[best_lag];
    const double y2 = acf[best_lag + 1U];
    const double denom = y0 - 2.0 * y1 + y2;
    if (std::fabs(denom) > 1e-12 && y1 >= y0 && y1 >= y2) {
      refined_lag += std::clamp(0.5 * (y0 - y2) / denom, -0.5, 0.5);
    }
  }

  result.estimated_bpm = std::clamp(60.0 * hop_rate / refined_lag, kMinBpm, kMaxBpm);
  result.bpm_confidence = confidence;

  // 在 [0, refined_lag) 内搜索使节拍网格对齐 onset 能量总和最大的相位。
  const std::size_t phase_steps = std::max<std::size_t>(1U, best_lag);
  double best_phase = 0.0;
  double best_phase_score = -1.0;
  for (std::size_t p = 0U; p < phase_steps; ++p) {
    double score = 0.0;
    for (double pos = static_cast<double>(p); pos < static_cast<double>(n); pos += refined_lag) {
      const auto idx = static_cast<std::size_t>(std::llround(pos));
      if (idx < n) {
        score += odf[idx];
        if (idx > 0U) {
          score += 0.5 * odf[idx - 1U];
        }
        if (idx + 1U < n) {
          score += 0.5 * odf[idx + 1U];
        }
      }
    }
    if (score > best_phase_score) {
      best_phase_score = score;
      best_phase = static_cast<double>(p);
    }
  }

  // 生成对齐后的节拍时间戳，并吸附到邻近强 onset 峰值。
  const double snap_radius = std::max(1.0, refined_lag * 0.15);
  const auto duration_ms = static_cast<std::int64_t>(std::llround(duration_sec * 1000.0));
  for (double pos = best_phase; pos < static_cast<double>(n); pos += refined_lag) {
    double aligned = pos;
    double best_peak_val = 0.0;
    for (std::size_t pk : peaks) {
      const double dist = std::fabs(static_cast<double>(pk) - pos);
      if (dist <= snap_radius && onset_env_[pk] > best_peak_val) {
        best_peak_val = onset_env_[pk];
        aligned = static_cast<double>(pk);
      }
    }
    const double sample_pos = aligned * static_cast<double>(kHopSize) +
                              static_cast<double>(kFftSize) * 0.5;
    const auto ts_ms = std::clamp<std::int64_t>(
        static_cast<std::int64_t>(std::llround(sample_pos * 1000.0 / static_cast<double>(sample_rate_))),
        0, duration_ms);
    if (result.beat_timestamps_ms.empty() || ts_ms > result.beat_timestamps_ms.back()) {
      result.beat_timestamps_ms.push_back(ts_ms);
    }
  }

  return result;
}

}  // namespace yacut::core
