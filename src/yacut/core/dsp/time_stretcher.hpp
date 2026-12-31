// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 基于 Signalsmith Stretch（MIT，STFT 频域相位声码器）的流式多声道音频变速不变调处理器。
//
// 特性：
// - 支持 0.1x ~ 8.0x 任意倍率变速、任意声道数（跨声道能量联合相位锁定，保持立体声像一致）与任意采样率；
// - Pimpl 隔离第三方头文件，不污染公共头与编译依赖；
// - 双精度分数样本累加器（零长时累积漂移）+ 精确 STFT 延迟补偿（inputLatency 预热 + outputLatency 丢弃 + flush 尾清）；
// - speed == 1.0 且无移调/共振峰变换时走零开销直通路径；
// - NaN/Inf 输入清洗与输出安全，seek/切源时支持确定性 reset()。

#include <cstddef>
#include <cstdint>
#include <memory>

namespace yacut::core::dsp {

enum class TimeStretcherQuality : std::uint8_t {
  default_quality = 0,   // 高质量预设（presetDefault），适合离线导出
  realtime_cheaper = 1,  // 低延迟/低 CPU 预设（presetCheaper），适合实时预览与移动端
};

struct TimeStretcherConfig {
  std::uint32_t sample_rate = 48000;
  std::uint32_t channel_count = 2;
  double speed = 1.0;
  TimeStretcherQuality quality_mode = TimeStretcherQuality::default_quality;
  double pitch_semitones = 0.0;
  double formant_factor = 1.0;
};

class TimeStretcher {
 public:
  static constexpr double kMinSpeed = 0.1;
  static constexpr double kMaxSpeed = 8.0;

  explicit TimeStretcher(TimeStretcherConfig config = {});
  ~TimeStretcher();

  TimeStretcher(TimeStretcher&&) noexcept;
  TimeStretcher& operator=(TimeStretcher&&) noexcept;
  TimeStretcher(const TimeStretcher&) = delete;
  TimeStretcher& operator=(const TimeStretcher&) = delete;

  // 重新配置采样率与声道数（保持当前 quality_mode，内部自动 reset）。
  void configure(std::uint32_t sample_rate, std::uint32_t channel_count);

  // 重新配置采样率、声道数与质量预设（内部自动 reset）。
  void configure(std::uint32_t sample_rate, std::uint32_t channel_count,
                 TimeStretcherQuality quality_mode);

  // 设置播放倍速（钳制在 [kMinSpeed, kMaxSpeed]；非有限值回退 1.0）。
  void set_speed(double speed) noexcept;
  double speed() const noexcept;

  // 预留：移调（半音，默认 0.0）与共振峰缩放因子（默认 1.0，> 0）。
  void set_pitch_semitones(double semitones) noexcept;
  double pitch_semitones() const noexcept;
  void set_formant_factor(double factor) noexcept;
  double formant_factor() const noexcept;

  TimeStretcherQuality quality_mode() const noexcept;
  std::uint32_t sample_rate() const noexcept;
  std::uint32_t channel_count() const noexcept;
  bool is_passthrough() const noexcept;

  // 清空全部内部缓冲与 STFT 状态（用于 seek / 不连续跳转 / 片段切换）。
  void reset() noexcept;

  // 推入平面 float32 样本：channels[c] 至少包含 frames 个样本。
  void push_planar(const float* const* channels, std::size_t frames);

  // 推入交错 float32 样本：interleaved 至少包含 frames * channel_count 个样本。
  void push_interleaved(const float* interleaved, std::size_t frames);

  // 流结束时刷出剩余缓冲样本（精确补零并吐出 STFT 尾部，保持输入输出 1:1 对齐）。
  void flush();

  // 当前可供 pop 的输出帧数。
  std::size_t available_frames() const noexcept;

  // 弹出最多 max_frames 帧平面 float32 输出，返回实际弹出帧数。
  std::size_t pop_planar(float* const* channels, std::size_t max_frames);

  // 弹出最多 max_frames 帧交错 float32 输出，返回实际弹出帧数。
  std::size_t pop_interleaved(float* interleaved, std::size_t max_frames);

  // STFT 块长、步长与分析/合成延迟（便于调用方估算预取余量）。
  std::size_t input_latency() const noexcept;
  std::size_t output_latency() const noexcept;
  std::size_t window_size() const noexcept;
  std::size_t hop_size() const noexcept;
  std::size_t search_radius() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace yacut::core::dsp
