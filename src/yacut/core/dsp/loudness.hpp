// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 零外部依赖 C++20 响度计量与真峰值砖墙限幅器：
// - LoudnessMeter: ITU-R BS.1770-4 / EBU R128 K-weighting（48kHz 精确系数 + 任意采样率双线性变换）、
//   400ms / 75% 重叠（100ms 步进）声道加权门控综合响度（-70 LUFS 绝对门 + -10 LU 相对门）、
//   瞬时（400ms）与短期（3s）响度，以及 4x 多相 FIR 过采样真峰值（dBTP）检测。
// - TruePeakLimiter: 4x 过采样前瞻砖墙限幅器（可配峰值上限默认 -1.0 dBTP、平滑起音/释放包络、
//   NaN/Inf 安全、有界前瞻延迟、reset() 复位）。

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <span>
#include <vector>

#include "yacut/core/audio_layout.hpp"
#include "yacut/export.hpp"

namespace yacut::core {

inline constexpr double kSilenceLufs = -std::numeric_limits<double>::infinity();
inline constexpr double kSilenceDbtp = -std::numeric_limits<double>::infinity();

namespace detail {

struct BiquadCoeffs {
  double b0 = 1.0;
  double b1 = 0.0;
  double b2 = 0.0;
  double a1 = 0.0;
  double a2 = 0.0;
};

struct BiquadState {
  double z1 = 0.0;
  double z2 = 0.0;

  void reset() noexcept {
    z1 = 0.0;
    z2 = 0.0;
  }

  double process(double x, const BiquadCoeffs& c) noexcept {
    const double y = c.b0 * x + z1;
    z1 = c.b1 * x - c.a1 * y + z2;
    z2 = c.b2 * x - c.a2 * y;
    return y;
  }
};

// 4x 多相 FIR 过采样器（48 抽头 = 4 相 × 12 抽头，群延迟 5 样本）。
struct YACUT_API Oversampler4xChannel {
  static constexpr std::size_t kTaps = 12;
  static constexpr std::size_t kGroupDelay = 5;

  std::array<float, kTaps> history{};
  std::size_t write_pos = 0;

  void reset() noexcept {
    history.fill(0.0F);
    write_pos = 0;
  }

  // 输入 1 个已清洗有限样本，返回该中心样本附近 4 个过采样相位中的最大绝对幅值。
  float process_peak(float x) noexcept;
};

}  // namespace detail

class YACUT_API LoudnessMeter final {
 public:
  LoudnessMeter(std::uint32_t sample_rate, ChannelLayout layout);
  LoudnessMeter(std::uint32_t sample_rate, std::uint32_t channels);

  void reset() noexcept;

  // 输入交错 float32 PCM（interleaved.size() >= frames * channels）。
  void process_interleaved(std::span<const float> interleaved, std::size_t frames);

  // 输入平面 float32 PCM（channel_ptrs.size() >= channels，每声道至少 frames 样本）。
  void process_planar(std::span<const float* const> channel_ptrs, std::size_t frames);

  double integrated_lufs() const noexcept;
  double momentary_lufs() const noexcept { return momentary_lufs_; }
  double short_term_lufs() const noexcept { return short_term_lufs_; }
  double true_peak_linear() const noexcept { return true_peak_linear_; }
  double true_peak_dbtp() const noexcept;

  std::uint32_t sample_rate() const noexcept { return sample_rate_; }
  std::uint32_t channels() const noexcept { return channels_; }
  ChannelLayout layout() const noexcept { return layout_; }
  std::size_t gated_block_count() const noexcept { return gated_blocks_.size(); }

 private:
  void init_filters_and_weights();
  void finish_hop();

  std::uint32_t sample_rate_ = 48000;
  std::uint32_t channels_ = 2;
  ChannelLayout layout_{};

  detail::BiquadCoeffs pre_filter_{};
  detail::BiquadCoeffs rlb_filter_{};

  std::vector<detail::BiquadState> pre_state_;
  std::vector<detail::BiquadState> rlb_state_;
  std::vector<detail::Oversampler4xChannel> oversamplers_;
  std::vector<double> channel_weights_;

  std::size_t hop_frames_ = 4800;
  std::size_t hop_sample_count_ = 0;
  std::vector<double> hop_energy_;

  // 最近 30 个 100ms 步进（覆盖 400ms 瞬时窗与 3.0s 短期窗）。
  static constexpr std::size_t kMomentaryHops = 4;
  static constexpr std::size_t kShortTermHops = 30;
  std::array<double, kShortTermHops> recent_hops_{};
  std::size_t recent_hop_pos_ = 0;
  std::size_t total_hops_ = 0;

  // 通过 -70 LUFS 绝对门的 400ms 块加权均方能量，用于精确计算 -10 LU 相对门综合响度。
  std::vector<double> gated_blocks_;

  double momentary_lufs_ = kSilenceLufs;
  double short_term_lufs_ = kSilenceLufs;
  double true_peak_linear_ = 0.0;
};

class YACUT_API TruePeakLimiter final {
 public:
  TruePeakLimiter(std::uint32_t sample_rate, std::uint32_t channels, float ceiling_dbtp = -1.0F,
                  float lookahead_ms = 5.0F, float release_ms = 50.0F);

  void reset() noexcept;

  void set_ceiling_dbtp(float ceiling_dbtp) noexcept;
  float ceiling_dbtp() const noexcept { return ceiling_dbtp_; }
  float ceiling_linear() const noexcept { return ceiling_linear_; }

  std::uint32_t sample_rate() const noexcept { return sample_rate_; }
  std::uint32_t channels() const noexcept { return channels_; }
  std::size_t latency_frames() const noexcept { return delay_frames_; }

  // 原地处理交错 float32 PCM（interleaved.size() >= frames * channels）。
  void process_interleaved(std::span<float> interleaved, std::size_t frames);

  // 原地处理平面 float32 PCM（channel_ptrs.size() >= channels，每声道至少 frames 样本）。
  void process_planar(std::span<float* const> channel_ptrs, std::size_t frames);

 private:
  float advance_envelope(float linked_true_peak) noexcept;

  std::uint32_t sample_rate_ = 48000;
  std::uint32_t channels_ = 2;
  float ceiling_dbtp_ = -1.0F;
  float ceiling_linear_ = 0.8912509F;
  float target_ceiling_ = 0.8894684F;

  std::size_t lookahead_frames_ = 240;
  std::size_t delay_frames_ = 244;  // lookahead_frames_ - 1 + Oversampler4xChannel::kGroupDelay
  double release_coeff_ = 0.9995;

  // 4x 真峰值检测状态（每声道）。
  std::vector<detail::Oversampler4xChannel> oversamplers_;

  // 音频前瞻延迟环缓（按帧交错存储：delay_frames_ * channels_）。
  std::vector<float> delay_line_;
  std::size_t delay_pos_ = 0;

  // 两级砖墙包络：指数释放 -> 滑窗最小值（单调队列 O(1) 均摊）-> 等长盒式平滑均值。
  double held_gain_ = 1.0;
  std::uint64_t sample_index_ = 0;
  std::deque<std::pair<std::uint64_t, double>> min_deque_;
  std::vector<double> avg_ring_;
  std::size_t avg_pos_ = 0;
  double avg_sum_ = 0.0;
};

}  // namespace yacut::core
