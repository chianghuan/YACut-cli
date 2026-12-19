// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/dsp/time_stretcher.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numbers>

namespace yacut::core::dsp {
namespace {

constexpr double kUnitSpeedTolerance = 1e-6;
constexpr double kTargetWindowSeconds = 0.040;  // 40ms @ 48kHz = 1920 frames (hop = 960 = 20ms)
constexpr double kTargetSearchSeconds = 0.012;  // 12ms search radius (clamped to hop / 2)
constexpr double kEnergyEpsilon = 1e-12;

inline float sanitize_sample(float v) noexcept { return std::isfinite(v) ? v : 0.0F; }

}  // namespace

TimeStretcher::TimeStretcher(TimeStretcherConfig config)
    : speed_(clamp_speed(config.speed)) {
  configure(config.sample_rate, config.channel_count);
}

double TimeStretcher::clamp_speed(double speed) noexcept {
  if (!std::isfinite(speed) || speed <= 0.0) {
    return 1.0;
  }
  return std::clamp(speed, kMinSpeed, kMaxSpeed);
}

bool TimeStretcher::is_unit_speed(double speed) noexcept {
  return std::fabs(speed - 1.0) <= kUnitSpeedTolerance;
}

void TimeStretcher::configure(std::uint32_t sample_rate, std::uint32_t channel_count) {
  sample_rate_ = sample_rate > 0 ? sample_rate : 48000U;
  channel_count_ = channel_count > 0 ? channel_count : 1U;
  rebuild_tables();
  reset();
}

void TimeStretcher::set_speed(double speed) noexcept { speed_ = clamp_speed(speed); }

bool TimeStretcher::is_passthrough() const noexcept {
  return !has_started_ && is_unit_speed(speed_);
}

void TimeStretcher::rebuild_tables() {
  const auto raw_win = static_cast<std::size_t>(
      std::llround(static_cast<double>(sample_rate_) * kTargetWindowSeconds));
  std::size_t win = std::clamp<std::size_t>(raw_win, 64U, 16384U);
  if ((win & 1U) != 0U) {
    ++win;
  }
  window_size_ = win;
  hop_size_ = window_size_ / 2U;

  const auto raw_search = static_cast<std::size_t>(
      std::llround(static_cast<double>(sample_rate_) * kTargetSearchSeconds));
  search_radius_ = std::clamp<std::size_t>(raw_search, 16U, hop_size_ / 2U);

  // 周期 Hann 窗：w[i] + w[i + hop_size_] == 1.0 精确成立（COLA 恒定叠加）。
  hann_.resize(window_size_);
  const double two_pi_over_w =
      (2.0 * std::numbers::pi_v<double>) / static_cast<double>(window_size_);
  for (std::size_t i = 0; i < window_size_; ++i) {
    hann_[i] = static_cast<float>(0.5 * (1.0 - std::cos(two_pi_over_w * static_cast<double>(i))));
  }

  ref_mono_.assign(hop_size_, 0.0F);
  overlap_tail_.assign(channel_count_, std::vector<float>(hop_size_, 0.0F));
  in_buf_.assign(channel_count_, {});
  in_mono_.clear();
  out_buf_.assign(channel_count_, {});
}

void TimeStretcher::reset() noexcept {
  in_head_ = 0;
  out_head_ = 0;
  analysis_pos_ = 0.0;
  has_started_ = false;
  in_mono_.clear();
  std::fill(ref_mono_.begin(), ref_mono_.end(), 0.0F);
  for (auto& ch : overlap_tail_) {
    std::fill(ch.begin(), ch.end(), 0.0F);
  }
  for (auto& ch : in_buf_) {
    ch.clear();
  }
  for (auto& ch : out_buf_) {
    ch.clear();
  }
}

std::size_t TimeStretcher::available_frames() const noexcept {
  if (out_buf_.empty() || out_head_ >= out_buf_[0].size()) {
    return 0;
  }
  return out_buf_[0].size() - out_head_;
}

void TimeStretcher::push_planar(const float* const* channels, std::size_t frames) {
  if (channels == nullptr || frames == 0 || channel_count_ == 0) {
    return;
  }

  if (is_passthrough()) {
    for (std::uint32_t c = 0; c < channel_count_; ++c) {
      const float* src = channels[c];
      auto& dst = out_buf_[c];
      const std::size_t old_size = dst.size();
      dst.resize(old_size + frames);
      if (src == nullptr) {
        std::fill_n(dst.data() + old_size, frames, 0.0F);
      } else {
        for (std::size_t i = 0; i < frames; ++i) {
          dst[old_size + i] = sanitize_sample(src[i]);
        }
      }
    }
    return;
  }

  const std::size_t old_size = in_buf_[0].size();
  const float inv_channels = 1.0F / static_cast<float>(channel_count_);
  in_mono_.resize(old_size + frames, 0.0F);

  for (std::uint32_t c = 0; c < channel_count_; ++c) {
    const float* src = channels[c];
    auto& dst = in_buf_[c];
    dst.resize(old_size + frames);
    if (src == nullptr) {
      std::fill_n(dst.data() + old_size, frames, 0.0F);
    } else {
      for (std::size_t i = 0; i < frames; ++i) {
        const float s = sanitize_sample(src[i]);
        dst[old_size + i] = s;
        in_mono_[old_size + i] += s * inv_channels;
      }
    }
  }

  process_available();
}

void TimeStretcher::push_interleaved(const float* interleaved, std::size_t frames) {
  if (interleaved == nullptr || frames == 0 || channel_count_ == 0) {
    return;
  }

  if (is_passthrough()) {
    const std::size_t old_size = out_buf_[0].size();
    for (std::uint32_t c = 0; c < channel_count_; ++c) {
      out_buf_[c].resize(old_size + frames);
    }
    for (std::size_t i = 0; i < frames; ++i) {
      const std::size_t base = i * channel_count_;
      for (std::uint32_t c = 0; c < channel_count_; ++c) {
        out_buf_[c][old_size + i] = sanitize_sample(interleaved[base + c]);
      }
    }
    return;
  }

  const std::size_t old_size = in_buf_[0].size();
  const float inv_channels = 1.0F / static_cast<float>(channel_count_);
  in_mono_.resize(old_size + frames);
  for (std::uint32_t c = 0; c < channel_count_; ++c) {
    in_buf_[c].resize(old_size + frames);
  }

  for (std::size_t i = 0; i < frames; ++i) {
    const std::size_t base = i * channel_count_;
    float mono = 0.0F;
    for (std::uint32_t c = 0; c < channel_count_; ++c) {
      const float s = sanitize_sample(interleaved[base + c]);
      in_buf_[c][old_size + i] = s;
      mono += s;
    }
    in_mono_[old_size + i] = mono * inv_channels;
  }

  process_available();
}

std::ptrdiff_t TimeStretcher::find_best_offset(std::size_t nominal_pos, std::size_t min_pos,
                                               std::size_t max_pos) const noexcept {
  if (min_pos >= max_pos) {
    return static_cast<std::ptrdiff_t>(min_pos) - static_cast<std::ptrdiff_t>(nominal_pos);
  }

  double ref_energy = 0.0;
  for (std::size_t i = 0; i < hop_size_; ++i) {
    const double r = static_cast<double>(ref_mono_[i]);
    ref_energy += r * r;
  }
  if (ref_energy < kEnergyEpsilon) {
    return 0;
  }

  const float* mono_data = in_mono_.data() + in_head_;
  const float* ref_data = ref_mono_.data();

  auto eval_score = [&](std::size_t pos) noexcept -> double {
    const float* cand = mono_data + pos;
    double cross = 0.0;
    double cand_energy = 0.0;
    for (std::size_t i = 0; i < hop_size_; ++i) {
      const double c = static_cast<double>(cand[i]);
      cross += static_cast<double>(ref_data[i]) * c;
      cand_energy += c * c;
    }
    if (cand_energy < kEnergyEpsilon) {
      return -2.0;
    }
    return cross / std::sqrt(cand_energy * ref_energy + kEnergyEpsilon);
  };

  // 两阶段搜索：步长 2 粗扫全部候选区间，再对最优点邻域 ±1 精扫，兼顾高频无混叠与低 CPU 开销。
  std::size_t best_pos = nominal_pos;
  double best_score = -std::numeric_limits<double>::infinity();

  for (std::size_t pos = min_pos; pos <= max_pos; pos += 2U) {
    const double score = eval_score(pos);
    if (score > best_score) {
      best_score = score;
      best_pos = pos;
    }
  }
  if ((max_pos - min_pos) % 2U != 0U) {
    const double score = eval_score(max_pos);
    if (score > best_score) {
      best_score = score;
      best_pos = max_pos;
    }
  }

  if (best_pos > min_pos) {
    const double left_score = eval_score(best_pos - 1U);
    if (left_score > best_score) {
      best_score = left_score;
      best_pos = best_pos - 1U;
    }
  }
  if (best_pos < max_pos) {
    const double right_score = eval_score(best_pos + 1U);
    if (right_score > best_score) {
      best_score = right_score;
      best_pos = best_pos + 1U;
    }
  }

  return static_cast<std::ptrdiff_t>(best_pos) - static_cast<std::ptrdiff_t>(nominal_pos);
}

void TimeStretcher::synthesize_hop(std::size_t analysis_pos) {
  const std::size_t src_base = in_head_ + analysis_pos;
  const std::size_t out_old = out_buf_[0].size();

  for (std::uint32_t c = 0; c < channel_count_; ++c) {
    auto& out_ch = out_buf_[c];
    out_ch.resize(out_old + hop_size_);
    const float* in_ch = in_buf_[c].data() + src_base;
    float* tail = overlap_tail_[c].data();

    for (std::size_t i = 0; i < hop_size_; ++i) {
      out_ch[out_old + i] = tail[i] + in_ch[i] * hann_[i];
    }
    for (std::size_t i = 0; i < hop_size_; ++i) {
      tail[i] = in_ch[hop_size_ + i] * hann_[hop_size_ + i];
    }
  }

  const float* next_ref = in_mono_.data() + src_base + hop_size_;
  std::copy_n(next_ref, hop_size_, ref_mono_.data());
}

void TimeStretcher::advance_input_head(std::size_t drop) {
  const std::size_t avail = in_buf_[0].size() - in_head_;
  const std::size_t clamped = std::min(drop, avail);
  if (clamped == 0) {
    return;
  }
  in_head_ += clamped;
  analysis_pos_ -= static_cast<double>(clamped);
  compact_input_if_needed();
}

void TimeStretcher::compact_input_if_needed() {
  if (in_head_ == 0) {
    return;
  }
  if (in_head_ == in_buf_[0].size()) {
    for (auto& ch : in_buf_) {
      ch.clear();
    }
    in_mono_.clear();
    in_head_ = 0;
    return;
  }
  if (in_head_ >= window_size_ * 4U) {
    const auto shift = static_cast<std::ptrdiff_t>(in_head_);
    for (auto& ch : in_buf_) {
      ch.erase(ch.begin(), ch.begin() + shift);
    }
    in_mono_.erase(in_mono_.begin(), in_mono_.begin() + shift);
    in_head_ = 0;
  }
}

void TimeStretcher::compact_output_if_needed() {
  if (out_head_ == 0 || out_buf_.empty()) {
    return;
  }
  if (out_head_ >= out_buf_[0].size()) {
    for (auto& ch : out_buf_) {
      ch.clear();
    }
    out_head_ = 0;
    return;
  }
  if (out_head_ >= window_size_ * 4U) {
    const auto shift = static_cast<std::ptrdiff_t>(out_head_);
    for (auto& ch : out_buf_) {
      ch.erase(ch.begin(), ch.begin() + shift);
    }
    out_head_ = 0;
  }
}

void TimeStretcher::process_available() {
  if (in_buf_.empty()) {
    return;
  }

  if (!has_started_) {
    const std::size_t avail = in_buf_[0].size() - in_head_;
    if (avail < window_size_) {
      return;
    }

    // 首帧直接输出前半窗（零起音衰减），后半窗加 Hann 尾作为下一帧重叠基线。
    const std::size_t out_old = out_buf_[0].size();
    for (std::uint32_t c = 0; c < channel_count_; ++c) {
      auto& out_ch = out_buf_[c];
      out_ch.resize(out_old + hop_size_);
      const float* in_ch = in_buf_[c].data() + in_head_;
      std::copy_n(in_ch, hop_size_, out_ch.data() + out_old);
      float* tail = overlap_tail_[c].data();
      for (std::size_t i = 0; i < hop_size_; ++i) {
        tail[i] = in_ch[hop_size_ + i] * hann_[hop_size_ + i];
      }
    }
    std::copy_n(in_mono_.data() + in_head_ + hop_size_, hop_size_, ref_mono_.data());

    has_started_ = true;
    analysis_pos_ = static_cast<double>(hop_size_) * speed_;
    const std::int64_t drop =
        static_cast<std::int64_t>(std::floor(analysis_pos_)) -
        static_cast<std::int64_t>(search_radius_);
    if (drop > 0) {
      advance_input_head(static_cast<std::size_t>(drop));
    }
  }

  for (;;) {
    const std::size_t avail = in_buf_[0].size() - in_head_;
    const std::int64_t nominal_i64 =
        std::max<std::int64_t>(0, static_cast<std::int64_t>(std::llround(analysis_pos_)));
    const auto nominal = static_cast<std::size_t>(nominal_i64);
    if (avail < nominal + search_radius_ + window_size_) {
      break;
    }

    const std::size_t min_pos =
        (nominal > search_radius_) ? (nominal - search_radius_) : std::size_t{0};
    const std::size_t max_pos = nominal + search_radius_;
    const std::ptrdiff_t delta = find_best_offset(nominal, min_pos, max_pos);
    const auto best_pos =
        static_cast<std::size_t>(static_cast<std::ptrdiff_t>(nominal) + delta);

    synthesize_hop(best_pos);

    analysis_pos_ += static_cast<double>(hop_size_) * speed_;
    const std::int64_t drop =
        static_cast<std::int64_t>(std::floor(analysis_pos_)) -
        static_cast<std::int64_t>(search_radius_);
    if (drop > 0) {
      advance_input_head(static_cast<std::size_t>(drop));
    }
  }
}

void TimeStretcher::flush() {
  if (in_buf_.empty()) {
    return;
  }
  if (is_passthrough()) {
    return;
  }

  std::size_t real_avail = in_buf_[0].size() - in_head_;
  if (real_avail == 0 && !has_started_) {
    return;
  }

  auto ensure_zero_padded = [&](std::size_t needed_from_head) {
    const std::size_t target_size = in_head_ + needed_from_head;
    if (in_buf_[0].size() < target_size) {
      for (auto& ch : in_buf_) {
        ch.resize(target_size, 0.0F);
      }
      in_mono_.resize(target_size, 0.0F);
    }
  };

  if (!has_started_) {
    ensure_zero_padded(window_size_);
    const std::size_t out_old = out_buf_[0].size();
    const std::size_t emit = std::min(hop_size_, real_avail);
    for (std::uint32_t c = 0; c < channel_count_; ++c) {
      auto& out_ch = out_buf_[c];
      out_ch.resize(out_old + emit);
      std::copy_n(in_buf_[c].data() + in_head_, emit, out_ch.data() + out_old);
      float* tail = overlap_tail_[c].data();
      for (std::size_t i = 0; i < hop_size_; ++i) {
        tail[i] = in_buf_[c][in_head_ + hop_size_ + i] * hann_[hop_size_ + i];
      }
    }
    std::copy_n(in_mono_.data() + in_head_ + hop_size_, hop_size_, ref_mono_.data());
    has_started_ = true;
    analysis_pos_ = static_cast<double>(hop_size_) * speed_;
  }

  while (analysis_pos_ < static_cast<double>(real_avail)) {
    const std::int64_t nominal_i64 =
        std::max<std::int64_t>(0, static_cast<std::int64_t>(std::llround(analysis_pos_)));
    const auto nominal = static_cast<std::size_t>(nominal_i64);
    ensure_zero_padded(nominal + window_size_);
    synthesize_hop(nominal);

    analysis_pos_ += static_cast<double>(hop_size_) * speed_;
    const std::int64_t drop =
        static_cast<std::int64_t>(std::floor(analysis_pos_)) -
        static_cast<std::int64_t>(search_radius_);
    if (drop > 0) {
      const auto udrop = static_cast<std::size_t>(drop);
      const std::size_t actual_drop = std::min(udrop, in_buf_[0].size() - in_head_);
      real_avail = (real_avail > actual_drop) ? (real_avail - actual_drop) : 0;
      advance_input_head(actual_drop);
    }
  }

  // 清空输入与重叠状态，保留 out_buf_ 供调用方取完剩余输出。
  in_head_ = 0;
  analysis_pos_ = 0.0;
  has_started_ = false;
  in_mono_.clear();
  std::fill(ref_mono_.begin(), ref_mono_.end(), 0.0F);
  for (auto& ch : overlap_tail_) {
    std::fill(ch.begin(), ch.end(), 0.0F);
  }
  for (auto& ch : in_buf_) {
    ch.clear();
  }
}

std::size_t TimeStretcher::pop_planar(float* const* channels, std::size_t max_frames) {
  if (channels == nullptr || max_frames == 0) {
    return 0;
  }
  const std::size_t avail = available_frames();
  const std::size_t count = std::min(avail, max_frames);
  if (count == 0) {
    return 0;
  }
  for (std::uint32_t c = 0; c < channel_count_; ++c) {
    if (channels[c] != nullptr) {
      std::copy_n(out_buf_[c].data() + out_head_, count, channels[c]);
    }
  }
  out_head_ += count;
  compact_output_if_needed();
  return count;
}

std::size_t TimeStretcher::pop_interleaved(float* interleaved, std::size_t max_frames) {
  if (interleaved == nullptr || max_frames == 0) {
    return 0;
  }
  const std::size_t avail = available_frames();
  const std::size_t count = std::min(avail, max_frames);
  if (count == 0) {
    return 0;
  }
  for (std::size_t i = 0; i < count; ++i) {
    const std::size_t base = i * channel_count_;
    for (std::uint32_t c = 0; c < channel_count_; ++c) {
      interleaved[base + c] = out_buf_[c][out_head_ + i];
    }
  }
  out_head_ += count;
  compact_output_if_needed();
  return count;
}

}  // namespace yacut::core::dsp
