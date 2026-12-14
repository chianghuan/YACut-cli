// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 基于音频硬件输出采样数的播放主时钟（AudioMediaClock）。
//
// 原理：
// - 音频设备回调每消费 N 帧有效混音样本，调用 on_frames_consumed(N, device_latency)
//   更新原子采样计数与最新回调时间戳（无锁、无分配，可安全在设备回调线程执行）；
// - 视频侧（PreviewSink / 过期早停）通过统一 IMediaClock::snapshot() 查询：
//     playhead = anchor_playhead + ((played_samples / sample_rate) + clamped_wall_interp) * speed
//                - device_latency
//   天然对齐到声音真实从耳机/扬声器出来的时刻（自动补偿蓝牙耳机等硬件延迟）。
// - 未启动或无音频输出时可切回 WallMediaClock，或把 anchor 暂停冻结。

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>

#include "yacut/core/runtime/media_clock.hpp"

namespace yacut::core {

class AudioMediaClock final : public IMediaClock {
 public:
  using TimePoint = std::chrono::steady_clock::time_point;
  using NowFn = std::function<TimePoint()>;

  explicit AudioMediaClock(std::uint32_t sample_rate = 48000, NowFn now = {});

  // 控制面重锚（play / pause / seek / stop / set_speed）：
  // 会把已消费采样计数清零，从新的 anchor_playhead 开始累计。
  void reset_anchor(std::chrono::nanoseconds playhead, double speed, std::uint64_t epoch,
                    bool running, std::uint32_t sample_rate = 0) noexcept;

  // 音频设备回调线程调用（非阻塞）：上报本次实际播放的有效帧数及当前硬件输出延迟。
  void on_frames_consumed(std::size_t frames, std::chrono::nanoseconds device_latency) noexcept;

  MediaClockSnapshot snapshot() const noexcept override;

  std::uint64_t consumed_frames() const noexcept;

 private:
  TimePoint current_time() const noexcept;
  void flush_pending_locked() const noexcept;

  NowFn now_;
  mutable std::mutex mutex_;
  std::int64_t anchor_playhead_ns_ = 0;
  double speed_ = 1.0;
  std::uint64_t epoch_ = 0;
  bool running_ = false;
  std::uint32_t sample_rate_ = 48000;

  mutable std::uint64_t consumed_frames_ = 0;
  std::int64_t device_latency_ns_ = 0;
  std::int64_t last_callback_wall_ns_ = 0;

  // 实时回调 try_lock 竞争时的无锁暂存，保证绝不阻塞实时音频线程且不丢任何样本计数。
  mutable std::atomic<std::uint64_t> pending_frames_{0};
};

}  // namespace yacut::core
