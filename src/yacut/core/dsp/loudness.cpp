// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/dsp/loudness.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>

namespace yacut::core {
namespace {

constexpr double kPi = 3.1415926535897932384626433832795;
// -70.0 LUFS 绝对门限对应的均方能量：10^((-70.0 + 0.691) / 10.0)
constexpr double kAbsoluteGateEnergy = 1.1724653048236867e-7;

inline float sanitize_sample(float x) noexcept { return std::isfinite(x) ? x : 0.0F; }

// 计算 4x 多相 FIR 过采样系数（4 相 × 12 抽头，Blackman-Harris 窗加权 sinc，逐相归一化至 DC=1）。
// 相位 0 为中心抽头 5 的精确单位脉冲（原样本零失真直通）；相位 1/2/3 分别插值 +0.25/+0.50/+0.75 样本。
struct Polyphase4xTable {
  std::array<std::array<float, 12>, 4> phases{};

  Polyphase4xTable() noexcept {
    constexpr std::size_t kTaps = 12;
    constexpr std::size_t kTotalTaps = 4 * kTaps;
    constexpr double kCenter = 5.0;  // 对应 history 延迟 5 样本
    for (std::size_t p = 0; p < 4; ++p) {
      if (p == 0) {
        phases[p].fill(0.0F);
        phases[p][5] = 1.0F;
        continue;
      }
      const double frac = static_cast<double>(p) * 0.25;
      double sum = 0.0;
      std::array<double, kTaps> tmp{};
      for (std::size_t k = 0; k < kTaps; ++k) {
        const double t = static_cast<double>(k) - kCenter - frac;
        const double sinc = (std::fabs(t) < 1e-12) ? 1.0 : (std::sin(kPi * t) / (kPi * t));
        // 在完整 48 抽头过采样坐标下应用 4 项 Blackman-Harris 窗，获得 > 70 dB 阻带衰减。
        const double u =
            (static_cast<double>(k) * 4.0 + static_cast<double>(4 - p)) /
            static_cast<double>(kTotalTaps);
        const double w = 0.35875 - 0.48829 * std::cos(2.0 * kPi * u) +
                         0.14128 * std::cos(4.0 * kPi * u) -
                         0.01168 * std::cos(6.0 * kPi * u);
        tmp[k] = sinc * w;
        sum += tmp[k];
      }
      const double inv_sum = (std::fabs(sum) > 1e-12) ? (1.0 / sum) : 1.0;
      for (std::size_t k = 0; k < kTaps; ++k) {
        phases[p][k] = static_cast<float>(tmp[k] * inv_sum);
      }
    }
  }
};

const Polyphase4xTable& polyphase_table() noexcept {
  static const Polyphase4xTable kTable;
  return kTable;
}

detail::BiquadCoeffs make_pre_filter_coeffs(std::uint32_t sample_rate) noexcept {
  if (sample_rate == 48000U) {
    // ITU-R BS.1770-4 Table 1 精确 48kHz 一阶高频架型预滤波系数。
    return detail::BiquadCoeffs{
        1.53512485958697,
        -2.69169618940638,
        1.19839281085285,
        -1.69065929318241,
        0.73248077421585,
    };
  }
  const double fs = static_cast<double>(std::max<std::uint32_t>(sample_rate, 8000U));
  constexpr double kF0 = 1681.974450955533;
  constexpr double kGainDb = 3.999843853973347;
  constexpr double kQ = 0.7071752369554196;
  const double k = std::tan(kPi * kF0 / fs);
  const double vh = std::pow(10.0, kGainDb / 20.0);
  const double vb = std::pow(vh, 0.4996667741545416);
  const double a0 = 1.0 + k / kQ + k * k;
  return detail::BiquadCoeffs{
      (vh + vb * k / kQ + k * k) / a0,
      2.0 * (k * k - vh) / a0,
      (vh - vb * k / kQ + k * k) / a0,
      2.0 * (k * k - 1.0) / a0,
      (1.0 - k / kQ + k * k) / a0,
  };
}

detail::BiquadCoeffs make_rlb_filter_coeffs(std::uint32_t sample_rate) noexcept {
  if (sample_rate == 48000U) {
    // ITU-R BS.1770-4 Table 2 精确 48kHz RLB 高通加权系数。
    return detail::BiquadCoeffs{
        1.0,
        -2.0,
        1.0,
        -1.99004745483398,
        0.99007225036621,
    };
  }
  const double fs = static_cast<double>(std::max<std::uint32_t>(sample_rate, 8000U));
  constexpr double kF0 = 38.13547087602444;
  constexpr double kQ = 0.5003270373238773;
  const double k = std::tan(kPi * kF0 / fs);
  const double a0 = 1.0 + k / kQ + k * k;
  return detail::BiquadCoeffs{
      1.0 / a0,
      -2.0 / a0,
      1.0 / a0,
      2.0 * (k * k - 1.0) / a0,
      (1.0 - k / kQ + k * k) / a0,
  };
}

double channel_weight_for_bit(std::uint64_t bit) noexcept {
  if (bit == channel_bit::low_frequency) {
    return 0.0;  // LFE 不计入 BS.1770 响度
  }
  if (bit == channel_bit::back_left || bit == channel_bit::back_right ||
      bit == channel_bit::side_left || bit == channel_bit::side_right ||
      bit == channel_bit::back_center) {
    return 1.41;  // Ls / Rs 环绕声道 +1.5 dB 加权（BS.1770-4）
  }
  return 1.0;  // L / R / C 及其他声道
}

std::vector<double> build_channel_weights(std::uint32_t channels, ChannelLayout layout) {
  std::vector<double> weights(channels, 1.0);
  const std::uint64_t mask = layout.effective_mask();
  if (mask == 0) {
    return weights;
  }
  std::uint32_t idx = 0;
  std::uint64_t remaining = mask;
  while (remaining != 0 && idx < channels) {
    const std::uint64_t lsb = remaining & (~remaining + 1ULL);
    weights[idx] = channel_weight_for_bit(lsb);
    remaining ^= lsb;
    ++idx;
  }
  return weights;
}

}  // namespace

namespace detail {

float Oversampler4xChannel::process_peak(float x) noexcept {
  // 写入环形历史缓冲：write_pos 始终指向最旧样本（即即将被覆写的槽位）。
  history[write_pos] = x;
  const std::size_t newest = write_pos;
  write_pos = (write_pos + 1U) % kTaps;

  const auto& phases = polyphase_table().phases;

  // 相位 0：直接取延迟 kGroupDelay 样本的原样本。
  const std::size_t center_idx = (newest + kTaps - kGroupDelay) % kTaps;
  float peak = std::fabs(history[center_idx]);

  // 相位 1 / 2 / 3：12 抽头多相卷积。
  // k = 0 对应最新样本 (newest)，k = 11 对应最旧样本 (newest + 1) % kTaps。
  for (std::size_t p = 1; p < 4; ++p) {
    const auto& coeff = phases[p];
    float acc = 0.0F;
    std::size_t idx = newest;
    for (std::size_t k = 0; k < kTaps; ++k) {
      acc += history[idx] * coeff[k];
      idx = (idx == 0U) ? (kTaps - 1U) : (idx - 1U);
    }
    const float abs_acc = std::fabs(acc);
    if (abs_acc > peak) {
      peak = abs_acc;
    }
  }
  return peak;
}

}  // namespace detail

LoudnessMeter::LoudnessMeter(std::uint32_t sample_rate, ChannelLayout layout)
    : sample_rate_(std::max<std::uint32_t>(sample_rate, 1U)),
      channels_(std::max<std::uint32_t>(layout.channels, 1U)),
      layout_(layout.valid() ? layout : ChannelLayout::default_for_channels(channels_)) {
  init_filters_and_weights();
}

LoudnessMeter::LoudnessMeter(std::uint32_t sample_rate, std::uint32_t channels)
    : LoudnessMeter(sample_rate, ChannelLayout::default_for_channels(std::max<std::uint32_t>(channels, 1U))) {}

void LoudnessMeter::init_filters_and_weights() {
  pre_filter_ = make_pre_filter_coeffs(sample_rate_);
  rlb_filter_ = make_rlb_filter_coeffs(sample_rate_);
  pre_state_.resize(channels_);
  rlb_state_.resize(channels_);
  oversamplers_.resize(channels_);
  channel_weights_ = build_channel_weights(channels_, layout_);
  hop_frames_ = std::max<std::size_t>(
      1U, static_cast<std::size_t>(std::llround(static_cast<double>(sample_rate_) * 0.1)));
  hop_energy_.assign(channels_, 0.0);
  reset();
}

void LoudnessMeter::reset() noexcept {
  for (auto& s : pre_state_) {
    s.reset();
  }
  for (auto& s : rlb_state_) {
    s.reset();
  }
  for (auto& os : oversamplers_) {
    os.reset();
  }
  std::fill(hop_energy_.begin(), hop_energy_.end(), 0.0);
  hop_sample_count_ = 0;
  recent_hops_.fill(0.0);
  recent_hop_pos_ = 0;
  total_hops_ = 0;
  gated_blocks_.clear();
  momentary_lufs_ = kSilenceLufs;
  short_term_lufs_ = kSilenceLufs;
  true_peak_linear_ = 0.0;
}

void LoudnessMeter::finish_hop() {
  const double inv_hop = 1.0 / static_cast<double>(hop_frames_);
  double weighted_z = 0.0;
  for (std::uint32_t c = 0; c < channels_; ++c) {
    weighted_z += channel_weights_[c] * (hop_energy_[c] * inv_hop);
    hop_energy_[c] = 0.0;
  }
  hop_sample_count_ = 0;

  recent_hops_[recent_hop_pos_] = weighted_z;
  recent_hop_pos_ = (recent_hop_pos_ + 1U) % kShortTermHops;
  ++total_hops_;

  if (total_hops_ >= kMomentaryHops) {
    double sum_m = 0.0;
    for (std::size_t k = 0; k < kMomentaryHops; ++k) {
      const std::size_t idx = (recent_hop_pos_ + kShortTermHops - 1U - k) % kShortTermHops;
      sum_m += recent_hops_[idx];
    }
    const double z_m = sum_m / static_cast<double>(kMomentaryHops);
    momentary_lufs_ = (z_m > 0.0) ? (-0.691 + 10.0 * std::log10(z_m)) : kSilenceLufs;
    if (z_m > kAbsoluteGateEnergy) {
      gated_blocks_.push_back(z_m);
    }
  }

  if (total_hops_ >= kShortTermHops) {
    double sum_s = 0.0;
    for (double h : recent_hops_) {
      sum_s += h;
    }
    const double z_s = sum_s / static_cast<double>(kShortTermHops);
    short_term_lufs_ = (z_s > 0.0) ? (-0.691 + 10.0 * std::log10(z_s)) : kSilenceLufs;
  }
}

void LoudnessMeter::process_interleaved(std::span<const float> interleaved, std::size_t frames) {
  if (frames == 0 || interleaved.size() < frames * static_cast<std::size_t>(channels_)) {
    return;
  }
  const std::uint32_t ch = channels_;
  for (std::size_t f = 0; f < frames; ++f) {
    const std::size_t base = f * static_cast<std::size_t>(ch);
    for (std::uint32_t c = 0; c < ch; ++c) {
      const float x = sanitize_sample(interleaved[base + c]);
      const float tp = oversamplers_[c].process_peak(x);
      if (static_cast<double>(tp) > true_peak_linear_) {
        true_peak_linear_ = static_cast<double>(tp);
      }
      const double y1 = pre_state_[c].process(static_cast<double>(x), pre_filter_);
      const double y2 = rlb_state_[c].process(y1, rlb_filter_);
      hop_energy_[c] += y2 * y2;
    }
    ++hop_sample_count_;
    if (hop_sample_count_ >= hop_frames_) {
      finish_hop();
    }
  }
}

void LoudnessMeter::process_planar(std::span<const float* const> channel_ptrs,
                                   std::size_t frames) {
  if (frames == 0 || channel_ptrs.size() < static_cast<std::size_t>(channels_)) {
    return;
  }
  const std::uint32_t ch = channels_;
  for (std::uint32_t c = 0; c < ch; ++c) {
    if (channel_ptrs[c] == nullptr) {
      return;
    }
  }
  for (std::size_t f = 0; f < frames; ++f) {
    for (std::uint32_t c = 0; c < ch; ++c) {
      const float x = sanitize_sample(channel_ptrs[c][f]);
      const float tp = oversamplers_[c].process_peak(x);
      if (static_cast<double>(tp) > true_peak_linear_) {
        true_peak_linear_ = static_cast<double>(tp);
      }
      const double y1 = pre_state_[c].process(static_cast<double>(x), pre_filter_);
      const double y2 = rlb_state_[c].process(y1, rlb_filter_);
      hop_energy_[c] += y2 * y2;
    }
    ++hop_sample_count_;
    if (hop_sample_count_ >= hop_frames_) {
      finish_hop();
    }
  }
}

double LoudnessMeter::integrated_lufs() const noexcept {
  if (gated_blocks_.empty()) {
    return kSilenceLufs;
  }
  // 第一阶段：计算通过 -70 LUFS 绝对门的块平均能量，推导 -10 LU 相对门限。
  double abs_sum = 0.0;
  for (double z : gated_blocks_) {
    abs_sum += z;
  }
  const double z_abs_mean = abs_sum / static_cast<double>(gated_blocks_.size());
  if (z_abs_mean <= 0.0) {
    return kSilenceLufs;
  }
  const double gamma_r = -0.691 + 10.0 * std::log10(z_abs_mean) - 10.0;
  const double z_rel_thresh = std::pow(10.0, (gamma_r + 0.691) / 10.0);

  // 第二阶段：仅对超过相对门限的块求平均能量。
  double rel_sum = 0.0;
  std::size_t rel_count = 0;
  for (double z : gated_blocks_) {
    if (z > z_rel_thresh) {
      rel_sum += z;
      ++rel_count;
    }
  }
  if (rel_count == 0 || rel_sum <= 0.0) {
    return kSilenceLufs;
  }
  const double z_final = rel_sum / static_cast<double>(rel_count);
  return -0.691 + 10.0 * std::log10(z_final);
}

double LoudnessMeter::true_peak_dbtp() const noexcept {
  if (true_peak_linear_ <= 0.0) {
    return kSilenceDbtp;
  }
  return 20.0 * std::log10(true_peak_linear_);
}

// ---- TruePeakLimiter -------------------------------------------------------

TruePeakLimiter::TruePeakLimiter(std::uint32_t sample_rate, std::uint32_t channels,
                                 float ceiling_dbtp, float lookahead_ms, float release_ms)
    : sample_rate_(std::max<std::uint32_t>(sample_rate, 1U)),
      channels_(std::max<std::uint32_t>(channels, 1U)) {
  const double clamped_lookahead = std::clamp(static_cast<double>(lookahead_ms), 0.5, 20.0);
  lookahead_frames_ = std::max<std::size_t>(
      4U, static_cast<std::size_t>(
              std::llround(static_cast<double>(sample_rate_) * clamped_lookahead * 0.001)));
  delay_frames_ = lookahead_frames_ - 1U + detail::Oversampler4xChannel::kGroupDelay;

  const double clamped_release = std::clamp(static_cast<double>(release_ms), 5.0, 2000.0);
  const double release_samples = static_cast<double>(sample_rate_) * clamped_release * 0.001;
  release_coeff_ = std::exp(-1.0 / std::max(release_samples, 1.0));

  oversamplers_.resize(channels_);
  delay_line_.assign(delay_frames_ * static_cast<std::size_t>(channels_), 0.0F);
  avg_ring_.assign(lookahead_frames_, 1.0);

  set_ceiling_dbtp(ceiling_dbtp);
  reset();
}

void TruePeakLimiter::set_ceiling_dbtp(float ceiling_dbtp) noexcept {
  if (!std::isfinite(ceiling_dbtp)) {
    ceiling_dbtp = -1.0F;
  }
  ceiling_dbtp_ = std::clamp(ceiling_dbtp, -36.0F, 0.0F);
  ceiling_linear_ = static_cast<float>(std::pow(10.0, static_cast<double>(ceiling_dbtp_) / 20.0));
  // 留 0.03 dB 微小安全裕量，抵消过采样插值在包络缓慢过渡时的微量纹波，确保输出严格 <= ceiling_dbtp。
  target_ceiling_ = ceiling_linear_ * 0.9965F;
}

void TruePeakLimiter::reset() noexcept {
  for (auto& os : oversamplers_) {
    os.reset();
  }
  std::fill(delay_line_.begin(), delay_line_.end(), 0.0F);
  delay_pos_ = 0;
  held_gain_ = 1.0;
  sample_index_ = 0;
  min_deque_.clear();
  std::fill(avg_ring_.begin(), avg_ring_.end(), 1.0);
  avg_pos_ = 0;
  avg_sum_ = static_cast<double>(lookahead_frames_);
}

float TruePeakLimiter::advance_envelope(float linked_true_peak) noexcept {
  const double req_gain =
      (linked_true_peak > target_ceiling_)
          ? (static_cast<double>(target_ceiling_) / static_cast<double>(linked_true_peak))
          : 1.0;

  // 1. 瞬时起音 + 指数释放包络。
  const double released = 1.0 - (1.0 - held_gain_) * release_coeff_;
  held_gain_ = std::min(req_gain, released);

  // 2. 长度为 lookahead_frames_ 的滑窗最小值（单调递增队列，均摊 O(1)）。
  while (!min_deque_.empty() && min_deque_.back().second >= held_gain_) {
    min_deque_.pop_back();
  }
  min_deque_.emplace_back(sample_index_, held_gain_);
  while (!min_deque_.empty() &&
         (sample_index_ - min_deque_.front().first) >= static_cast<std::uint64_t>(lookahead_frames_)) {
    min_deque_.pop_front();
  }
  const double min_gain = min_deque_.empty() ? 1.0 : min_deque_.front().second;
  ++sample_index_;

  // 3. 等长盒式移动平均：在 lookahead_frames_ 内线性平滑下降并在峰值到达时刻保证 gain <= req_gain。
  const double old_val = avg_ring_[avg_pos_];
  avg_ring_[avg_pos_] = min_gain;
  avg_pos_ = (avg_pos_ + 1U) % lookahead_frames_;
  avg_sum_ += min_gain - old_val;
  // 定期防止浮点累加漂移：钳制到 [0, lookahead_frames_]。
  const double smoothed =
      std::clamp(avg_sum_ / static_cast<double>(lookahead_frames_), 0.0, 1.0);
  return static_cast<float>(smoothed);
}

void TruePeakLimiter::process_interleaved(std::span<float> interleaved, std::size_t frames) {
  if (frames == 0 || interleaved.size() < frames * static_cast<std::size_t>(channels_)) {
    return;
  }
  const std::uint32_t ch = channels_;
  const float hard_cap = ceiling_linear_;
  for (std::size_t f = 0; f < frames; ++f) {
    const std::size_t base = f * static_cast<std::size_t>(ch);
    const std::size_t delay_base = delay_pos_ * static_cast<std::size_t>(ch);

    float linked_peak = 0.0F;
    for (std::uint32_t c = 0; c < ch; ++c) {
      const float in_s = sanitize_sample(interleaved[base + c]);
      const float tp = oversamplers_[c].process_peak(in_s);
      if (tp > linked_peak) {
        linked_peak = tp;
      }
      const float delayed = delay_line_[delay_base + c];
      delay_line_[delay_base + c] = in_s;
      interleaved[base + c] = delayed;
    }

    const float gain = advance_envelope(linked_peak);
    for (std::uint32_t c = 0; c < ch; ++c) {
      interleaved[base + c] = std::clamp(interleaved[base + c] * gain, -hard_cap, hard_cap);
    }

    delay_pos_ = (delay_pos_ + 1U) % delay_frames_;
  }
}

void TruePeakLimiter::process_planar(std::span<float* const> channel_ptrs, std::size_t frames) {
  if (frames == 0 || channel_ptrs.size() < static_cast<std::size_t>(channels_)) {
    return;
  }
  const std::uint32_t ch = channels_;
  for (std::uint32_t c = 0; c < ch; ++c) {
    if (channel_ptrs[c] == nullptr) {
      return;
    }
  }
  const float hard_cap = ceiling_linear_;
  for (std::size_t f = 0; f < frames; ++f) {
    const std::size_t delay_base = delay_pos_ * static_cast<std::size_t>(ch);

    float linked_peak = 0.0F;
    for (std::uint32_t c = 0; c < ch; ++c) {
      const float in_s = sanitize_sample(channel_ptrs[c][f]);
      const float tp = oversamplers_[c].process_peak(in_s);
      if (tp > linked_peak) {
        linked_peak = tp;
      }
      const float delayed = delay_line_[delay_base + c];
      delay_line_[delay_base + c] = in_s;
      channel_ptrs[c][f] = delayed;
    }

    const float gain = advance_envelope(linked_peak);
    for (std::uint32_t c = 0; c < ch; ++c) {
      channel_ptrs[c][f] = std::clamp(channel_ptrs[c][f] * gain, -hard_cap, hard_cap);
    }

    delay_pos_ = (delay_pos_ + 1U) % delay_frames_;
  }
}

}  // namespace yacut::core
