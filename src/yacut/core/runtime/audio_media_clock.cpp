// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/runtime/audio_media_clock.hpp"

#include <algorithm>
#include <utility>

namespace yacut::core {
namespace {

// 回调间隙的墙钟插值上限：平滑两次硬件回调之间的视频查时（如 10~20ms 间隔），
// 同时防止音频设备意外卡死时视频无限向前外插。
constexpr std::chrono::nanoseconds kMaxWallInterpolation = std::chrono::milliseconds(50);

std::int64_t to_steady_ns(std::chrono::steady_clock::time_point tp) noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(tp.time_since_epoch()).count();
}

}  // namespace

AudioMediaClock::AudioMediaClock(std::uint32_t sample_rate, NowFn now)
    : now_(std::move(now)), sample_rate_(sample_rate > 0 ? sample_rate : 48000) {
  if (!now_) {
    now_ = [] { return std::chrono::steady_clock::now(); };
  }
  last_callback_wall_ns_ = to_steady_ns(current_time());
}

AudioMediaClock::TimePoint AudioMediaClock::current_time() const noexcept { return now_(); }

void AudioMediaClock::flush_pending_locked() const noexcept {
  const std::uint64_t extra = pending_frames_.exchange(0, std::memory_order_acq_rel);
  if (extra > 0) {
    consumed_frames_ += extra;
  }
}

std::uint64_t AudioMediaClock::consumed_frames() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  flush_pending_locked();
  return consumed_frames_;
}

void AudioMediaClock::reset_anchor(std::chrono::nanoseconds playhead, double speed,
                                   std::uint64_t epoch, bool running,
                                   std::uint32_t sample_rate) noexcept {
  const std::int64_t now_ns = to_steady_ns(current_time());
  std::lock_guard<std::mutex> lock(mutex_);
  if (sample_rate > 0) {
    sample_rate_ = sample_rate;
  }
  anchor_playhead_ns_ = playhead.count();
  speed_ = speed > 0.0 ? speed : 1.0;
  epoch_ = epoch;
  consumed_frames_ = 0;
  pending_frames_.store(0, std::memory_order_release);
  last_callback_wall_ns_ = now_ns;
  running_ = running;
}

void AudioMediaClock::on_frames_consumed(std::size_t frames,
                                         std::chrono::nanoseconds device_latency) noexcept {
  const std::int64_t now_ns = frames > 0 ? to_steady_ns(current_time()) : 0;
  std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
  if (!lock.owns_lock()) {
    // 绝不阻塞实时音频线程；样本数暂存至原子累加器，由下一次回调或 snapshot() 无损并入。
    if (frames > 0) {
      pending_frames_.fetch_add(frames, std::memory_order_relaxed);
    }
    return;
  }
  flush_pending_locked();
  if (frames > 0) {
    consumed_frames_ += frames;
    last_callback_wall_ns_ = now_ns;
  }
  device_latency_ns_ = std::max<std::int64_t>(0, device_latency.count());
}

MediaClockSnapshot AudioMediaClock::snapshot() const noexcept {
  const std::int64_t now_ns = to_steady_ns(current_time());
  std::lock_guard<std::mutex> lock(mutex_);
  flush_pending_locked();

  std::int64_t audio_ns = 0;
  if (sample_rate_ > 0 && consumed_frames_ > 0) {
    const long double played_ns = static_cast<long double>(consumed_frames_) * 1'000'000'000.0L /
                                  static_cast<long double>(sample_rate_);
    audio_ns = static_cast<std::int64_t>(played_ns);
  }

  std::int64_t interp_ns = 0;
  if (running_ && now_ns > last_callback_wall_ns_) {
    interp_ns = std::min<std::int64_t>(now_ns - last_callback_wall_ns_, kMaxWallInterpolation.count());
  }

  // 扣除硬件输出延迟（不低于 anchor，避免刚开播时时间线倒退为负值）。
  const std::int64_t effective_elapsed =
      std::max<std::int64_t>(0, audio_ns + interp_ns - device_latency_ns_);
  const auto scaled = static_cast<std::int64_t>(static_cast<long double>(effective_elapsed) * speed_);
  return MediaClockSnapshot{std::chrono::nanoseconds{anchor_playhead_ns_ + scaled}, speed_, epoch_,
                            running_};
}

}  // namespace yacut::core
