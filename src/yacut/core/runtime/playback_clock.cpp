// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/runtime/playback_clock.hpp"

#include <algorithm>
#include <utility>

namespace yacut::core {
namespace {

// 回调间隙的墙钟插值上限：平滑两次硬件回调之间的视频查时，同时防音频断流无限外插。
constexpr std::int64_t kMaxAudioWallInterpolationNs = 50'000'000;

std::int64_t to_steady_ns(std::chrono::steady_clock::time_point tp) noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(tp.time_since_epoch()).count();
}

}  // namespace

PlaybackClock::PlaybackClock(PlaybackClockConfig config, NowFn now)
    : now_(std::move(now)),
      startup_grace_ns_(std::max<std::int64_t>(
          0, std::chrono::duration_cast<std::chrono::nanoseconds>(config.audio_startup_grace)
                 .count())),
      stall_threshold_ns_(std::max<std::int64_t>(
          1, std::chrono::duration_cast<std::chrono::nanoseconds>(config.audio_stall_threshold)
                 .count())),
      sample_rate_(config.sample_rate > 0 ? config.sample_rate : 48000) {
  if (!now_) {
    now_ = [] { return std::chrono::steady_clock::now(); };
  }
  const std::int64_t now_ns = to_steady_ns(current_time());
  reset_wall_ns_ = now_ns;
  audio_last_tick_wall_ns_ = now_ns;
  fallback_anchor_wall_ns_ = now_ns;
}

PlaybackClock::TimePoint PlaybackClock::current_time() const noexcept { return now_(); }

void PlaybackClock::flush_pending_locked() const noexcept {
  const std::uint64_t extra_frames = pending_frames_.exchange(0, std::memory_order_relaxed);
  const std::int64_t tick_ns = pending_tick_wall_ns_.exchange(0, std::memory_order_relaxed);
  const std::int64_t lat_ns = pending_device_latency_ns_.exchange(-1, std::memory_order_relaxed);
  if (extra_frames > 0) {
    consumed_frames_ += extra_frames;
    audio_ever_ticked_ = true;
    if (tick_ns > audio_last_tick_wall_ns_) {
      audio_last_tick_wall_ns_ = tick_ns;
    }
  }
  if (lat_ns >= 0) {
    device_latency_ns_ = lat_ns;
  }
}

std::uint64_t PlaybackClock::audio_consumed_frames() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  flush_pending_locked();
  return consumed_frames_;
}

std::int64_t PlaybackClock::eval_wall_locked(std::int64_t now_ns) const noexcept {
  const std::int64_t elapsed_ns = now_ns > reset_wall_ns_ ? (now_ns - reset_wall_ns_) : 0;
  const auto scaled =
      static_cast<std::int64_t>(static_cast<long double>(elapsed_ns) * speed_);
  return anchor_playhead_ns_ + scaled;
}

std::int64_t PlaybackClock::eval_audio_locked(std::int64_t now_ns) const noexcept {
  std::int64_t audio_ns = 0;
  if (sample_rate_ > 0 && consumed_frames_ > 0) {
    const long double played_ns = static_cast<long double>(consumed_frames_) * 1'000'000'000.0L /
                                  static_cast<long double>(sample_rate_);
    audio_ns = static_cast<std::int64_t>(played_ns);
  }
  std::int64_t interp_ns = 0;
  if (running_ && now_ns > audio_last_tick_wall_ns_) {
    interp_ns = std::min<std::int64_t>(now_ns - audio_last_tick_wall_ns_,
                                       kMaxAudioWallInterpolationNs);
  }
  const std::int64_t effective_elapsed =
      std::max<std::int64_t>(0, audio_ns + interp_ns - device_latency_ns_);
  const auto scaled =
      static_cast<std::int64_t>(static_cast<long double>(effective_elapsed) * speed_);
  return anchor_playhead_ns_ + scaled;
}

void PlaybackClock::reset(std::chrono::nanoseconds playhead, double speed, std::uint64_t epoch,
                          bool running, TimePoint at, bool audio_expected,
                          std::uint32_t sample_rate) noexcept {
  const double effective_speed = speed > 0.0 ? speed : 1.0;
  const std::int64_t at_ns = to_steady_ns(at);
  const std::int64_t playhead_ns = playhead.count();

  std::lock_guard<std::mutex> lock(mutex_);
  fallback_active_ = false;
  fallback_anchor_playhead_ns_ = playhead_ns;
  fallback_anchor_wall_ns_ = at_ns;

  if (sample_rate > 0) {
    sample_rate_ = sample_rate;
  }
  anchor_playhead_ns_ = playhead_ns;
  reset_wall_ns_ = at_ns;
  speed_ = effective_speed;
  epoch_ = epoch;
  consumed_frames_ = 0;
  pending_frames_.store(0, std::memory_order_relaxed);
  pending_tick_wall_ns_.store(0, std::memory_order_relaxed);
  pending_device_latency_ns_.store(-1, std::memory_order_relaxed);
  audio_ever_ticked_ = false;
  audio_last_tick_wall_ns_ = at_ns;
  audio_expected_ = running && audio_expected;
  last_reported_ns_ = playhead_ns;
  running_ = running;
}

void PlaybackClock::reset(std::chrono::nanoseconds playhead, double speed, std::uint64_t epoch,
                          bool running, bool audio_expected, std::uint32_t sample_rate) noexcept {
  reset(playhead, speed, epoch, running, current_time(), audio_expected, sample_rate);
}

void PlaybackClock::on_audio_consumed(std::size_t frames,
                                      std::chrono::nanoseconds device_latency) noexcept {
  const std::int64_t now_ns = frames > 0 ? to_steady_ns(current_time()) : 0;
  const std::int64_t lat_ns = std::max<std::int64_t>(0, device_latency.count());
  std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
  if (!lock.owns_lock()) {
    // 绝不阻塞实时音频线程；样本数与时间戳暂存至原子槽，由下次回调或查时无损并入。
    if (frames > 0) {
      pending_frames_.fetch_add(frames, std::memory_order_relaxed);
      pending_tick_wall_ns_.store(now_ns, std::memory_order_relaxed);
    }
    pending_device_latency_ns_.store(lat_ns, std::memory_order_relaxed);
    return;
  }
  flush_pending_locked();
  if (frames > 0) {
    consumed_frames_ += frames;
    audio_last_tick_wall_ns_ = now_ns;
    audio_ever_ticked_ = true;
  }
  device_latency_ns_ = lat_ns;
}

std::int64_t PlaybackClock::clamp_monotonic_locked(std::int64_t candidate_ns) const noexcept {
  if (candidate_ns > last_reported_ns_) {
    last_reported_ns_ = candidate_ns;
  }
  return last_reported_ns_;
}

std::int64_t PlaybackClock::latch_or_eval_fallback_locked(std::int64_t now_ns,
                                                          std::int64_t seed_playhead_ns,
                                                          double speed) const noexcept {
  if (!fallback_active_) {
    fallback_anchor_playhead_ns_ = std::max(seed_playhead_ns, last_reported_ns_);
    fallback_anchor_wall_ns_ = now_ns;
    fallback_active_ = true;
  }
  const std::int64_t elapsed_ns =
      now_ns > fallback_anchor_wall_ns_ ? (now_ns - fallback_anchor_wall_ns_) : 0;
  const auto scaled =
      static_cast<std::int64_t>(static_cast<long double>(elapsed_ns) * speed);
  return fallback_anchor_playhead_ns_ + scaled;
}

PlaybackClockMode PlaybackClock::mode() const noexcept {
  const std::int64_t now_ns = to_steady_ns(current_time());
  std::lock_guard<std::mutex> lock(mutex_);
  flush_pending_locked();
  if (!running_ || !audio_expected_) {
    return PlaybackClockMode::wall;
  }
  if (fallback_active_) {
    return PlaybackClockMode::audio_fallback;
  }
  if (!audio_ever_ticked_) {
    return (now_ns - reset_wall_ns_) >= startup_grace_ns_ ? PlaybackClockMode::audio_fallback
                                                          : PlaybackClockMode::audio_starting;
  }
  if ((now_ns - audio_last_tick_wall_ns_) > stall_threshold_ns_) {
    return PlaybackClockMode::audio_fallback;
  }
  return PlaybackClockMode::audio_master;
}

MediaClockSnapshot PlaybackClock::snapshot() const noexcept {
  const std::int64_t now_ns = to_steady_ns(current_time());
  std::lock_guard<std::mutex> lock(mutex_);
  flush_pending_locked();

  if (!running_) {
    return MediaClockSnapshot{std::chrono::nanoseconds{anchor_playhead_ns_}, speed_, epoch_, false};
  }

  if (!audio_expected_) {
    const std::int64_t wall_ns = eval_wall_locked(now_ns);
    return MediaClockSnapshot{std::chrono::nanoseconds{clamp_monotonic_locked(wall_ns)}, speed_,
                              epoch_, true};
  }

  if (fallback_active_) {
    const std::int64_t fb = latch_or_eval_fallback_locked(now_ns, anchor_playhead_ns_, speed_);
    return MediaClockSnapshot{std::chrono::nanoseconds{clamp_monotonic_locked(fb)}, speed_, epoch_,
                              true};
  }

  if (!audio_ever_ticked_) {
    if ((now_ns - reset_wall_ns_) < startup_grace_ns_) {
      return MediaClockSnapshot{
          std::chrono::nanoseconds{clamp_monotonic_locked(anchor_playhead_ns_)}, speed_, epoch_,
          true};
    }
    const std::int64_t fb = latch_or_eval_fallback_locked(now_ns, anchor_playhead_ns_, speed_);
    return MediaClockSnapshot{std::chrono::nanoseconds{clamp_monotonic_locked(fb)}, speed_, epoch_,
                              true};
  }

  if ((now_ns - audio_last_tick_wall_ns_) > stall_threshold_ns_) {
    const std::int64_t audio_ns = eval_audio_locked(now_ns);
    const std::int64_t fb = latch_or_eval_fallback_locked(now_ns, audio_ns, speed_);
    return MediaClockSnapshot{std::chrono::nanoseconds{clamp_monotonic_locked(fb)}, speed_, epoch_,
                              true};
  }

  const std::int64_t audio_ns = eval_audio_locked(now_ns);
  return MediaClockSnapshot{std::chrono::nanoseconds{clamp_monotonic_locked(audio_ns)}, speed_,
                            epoch_, true};
}

}  // namespace yacut::core
