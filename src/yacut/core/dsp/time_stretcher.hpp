// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 纯 C++20 零依赖流式多声道 WSOLA（Waveform Similarity Overlap-Add）音频变速不变调处理器。
//
// 特性：
// - 支持 0.25x ~ 4.0x 任意倍率变速、任意声道数（全声道共享最佳偏移，保持立体声/环绕声相位一致）与任意采样率；
// - 周期 Hann 窗（50% 重叠严格满足 COLA 恒定叠加）+ 归一化互相关（NCC）搜索最佳拼接偏移；
// - speed == 1.0 时走零开销直通路径；
// - 严格有界内存、NaN/Inf 输入清洗与输出安全，seek/切源时支持 O(1) reset()。

#include <cstddef>
#include <cstdint>
#include <vector>

namespace yacut::core::dsp {

struct TimeStretcherConfig {
  std::uint32_t sample_rate = 48000;
  std::uint32_t channel_count = 2;
  double speed = 1.0;
};

class TimeStretcher {
 public:
  static constexpr double kMinSpeed = 0.25;
  static constexpr double kMaxSpeed = 4.0;

  explicit TimeStretcher(TimeStretcherConfig config = {});

  // 重新配置采样率与声道数（内部自动 reset）。
  void configure(std::uint32_t sample_rate, std::uint32_t channel_count);

  // 设置播放倍速（钳制在 [kMinSpeed, kMaxSpeed]；非有限值回退 1.0）。
  void set_speed(double speed) noexcept;
  double speed() const noexcept { return speed_; }

  std::uint32_t sample_rate() const noexcept { return sample_rate_; }
  std::uint32_t channel_count() const noexcept { return channel_count_; }
  bool is_passthrough() const noexcept;

  // 清空全部内部缓冲与重叠状态（用于 seek / 不连续跳转 / 片段切换）。
  void reset() noexcept;

  // 推入平面 float32 样本：channels[c] 至少包含 frames 个样本。
  void push_planar(const float* const* channels, std::size_t frames);

  // 推入交错 float32 样本：interleaved 至少包含 frames * channel_count 个样本。
  void push_interleaved(const float* interleaved, std::size_t frames);

  // 流结束时刷出剩余缓冲样本。
  void flush();

  // 当前可供 pop 的输出帧数。
  std::size_t available_frames() const noexcept;

  // 弹出最多 max_frames 帧平面 float32 输出，返回实际弹出帧数。
  std::size_t pop_planar(float* const* channels, std::size_t max_frames);

  // 弹出最多 max_frames 帧交错 float32 输出，返回实际弹出帧数。
  std::size_t pop_interleaved(float* interleaved, std::size_t max_frames);

  // WSOLA 窗长与合成步长（便于调用方估算预取余量）。
  std::size_t window_size() const noexcept { return window_size_; }
  std::size_t hop_size() const noexcept { return hop_size_; }
  std::size_t search_radius() const noexcept { return search_radius_; }

 private:
  static double clamp_speed(double speed) noexcept;
  static bool is_unit_speed(double speed) noexcept;

  void rebuild_tables();
  void process_available();
  std::ptrdiff_t find_best_offset(std::size_t nominal_pos, std::size_t min_pos,
                                  std::size_t max_pos) const noexcept;
  void synthesize_hop(std::size_t analysis_pos);
  void advance_input_head(std::size_t drop);
  void compact_input_if_needed();
  void compact_output_if_needed();

  std::uint32_t sample_rate_ = 48000;
  std::uint32_t channel_count_ = 2;
  double speed_ = 1.0;

  std::size_t window_size_ = 1920;
  std::size_t hop_size_ = 960;
  std::size_t search_radius_ = 480;

  std::vector<float> hann_;
  std::vector<float> ref_mono_;
  std::vector<std::vector<float>> overlap_tail_;

  std::vector<std::vector<float>> in_buf_;
  std::vector<float> in_mono_;
  std::size_t in_head_ = 0;

  std::vector<std::vector<float>> out_buf_;
  std::size_t out_head_ = 0;

  double analysis_pos_ = 0.0;
  bool has_started_ = false;
};

}  // namespace yacut::core::dsp
