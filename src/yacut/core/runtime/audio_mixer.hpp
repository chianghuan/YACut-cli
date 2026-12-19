// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 多轨音频混音器（经 core::run_on 切到混音执行器运行）：
// 并行拉取各活动音频轨，按 planar float32 累加混音、施加主增益并防削波。
// 空白区间或静音轨道仍输出等长静音，保证实时播放与离线导出输出长度严格一致。

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/core/coroutine/task.hpp"
#include "yacut/core/dsp/loudness.hpp"
#include "yacut/core/executor/executor.hpp"
#include "yacut/core/runtime/audio_request.hpp"
#include "yacut/core/trace/metrics.hpp"

namespace yacut::core {

class AudioMixer final {
 public:
  using TrackPullFn = std::function<Task<AudioResult>(TrackId, AudioRequest)>;

  AudioMixer(std::string_view name, Executor& executor);

  AudioMixer(const AudioMixer&) = delete;
  AudioMixer& operator=(const AudioMixer&) = delete;

  std::string_view name() const noexcept { return name_; }
  Executor& executor() const noexcept { return executor_; }

  void set_metrics(Metrics* metrics) noexcept { metrics_ = metrics; }
  Metrics* metrics() const noexcept { return metrics_; }

  // 可选 4x 过采样真峰值砖墙限幅器（默认关闭以保持零延迟软拐点限幅契约；开启后替代软限幅）。
  void enable_true_peak_limiter(float ceiling_dbtp = -1.0F) noexcept {
    true_peak_ceiling_dbtp_.store(ceiling_dbtp, std::memory_order_release);
    true_peak_limiter_enabled_.store(true, std::memory_order_release);
  }
  void disable_true_peak_limiter() noexcept {
    true_peak_limiter_enabled_.store(false, std::memory_order_release);
  }
  bool true_peak_limiter_enabled() const noexcept {
    return true_peak_limiter_enabled_.load(std::memory_order_acquire);
  }
  float true_peak_ceiling_dbtp() const noexcept {
    return true_peak_ceiling_dbtp_.load(std::memory_order_acquire);
  }
  void reset_limiter() noexcept {
    limiter_reset_requested_.store(true, std::memory_order_release);
  }

  std::size_t mixed_blocks() const noexcept {
    return mixed_blocks_.load(std::memory_order_relaxed);
  }

  // 经 run_on 切至 executor_，并行拉取活动轨道并累加混音。
  // request 按值持有：转发 lambda 会活过调用语句，引用捕获会在协程挂起期悬垂。
  Task<AudioResult> mix(AudioRequest request, std::vector<TrackId> tracks,
                        TrackPullFn pull_track);

 private:
  Task<AudioResult> mix_on_executor(const AudioRequest& request,
                                    const std::vector<TrackId>& tracks,
                                    const TrackPullFn& pull_track);

  std::string name_;
  Executor& executor_;
  Metrics* metrics_ = nullptr;
  std::atomic<std::size_t> mixed_blocks_{0};
  std::atomic<bool> true_peak_limiter_enabled_{false};
  std::atomic<float> true_peak_ceiling_dbtp_{-1.0F};
  std::atomic<bool> limiter_reset_requested_{false};
  std::unique_ptr<TruePeakLimiter> limiter_;
  std::vector<float*> limiter_channel_ptrs_;
};

}  // namespace yacut::core
