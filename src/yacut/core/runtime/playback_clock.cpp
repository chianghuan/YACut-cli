// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/runtime/playback_clock.hpp"

#include <algorithm>
#include <utility>

namespace yacut::core {
namespace {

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
      wall_(now_),
      audio_(config.sample_rate, now_) {
  if (!now_) {
    now_ = [] { return std::chrono::steady_clock::now(); };
  }
  const std::int64_t now_ns = to_steady_ns(current_time());
  reset_wall_ns_ = now_ns;
  audio_last_tick_wall_ns_ = now_ns;
  fallback_anchor_wall_ns_ = now_ns;
}

PlaybackClock::TimePoint PlaybackClock::current_time() const noexcept { return now_(); }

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

  wall_.update(playhead, effective_speed, epoch, running, at);
  audio_.reset_anchor(playhead, effective_speed, epoch, running, sample_rate);

  anchor_playhead_ns_ = playhead_ns;
  reset_wall_ns_ = at_ns;
  speed_ = effective_speed;
  epoch_ = epoch;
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
  audio_.on_frames_consumed(frames, device_latency);
  if (frames > 0) {
    const std::int64_t now_ns = to_steady_ns(current_time());
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (lock.owns_lock()) {
      audio_last_tick_wall_ns_ = now_ns;
      audio_ever_ticked_ = true;
    }
  }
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

  if (!running_) {
    return MediaClockSnapshot{std::chrono::nanoseconds{anchor_playhead_ns_}, speed_, epoch_, false};
  }

  if (!audio_expected_) {
    MediaClockSnapshot snap = wall_.snapshot();
    snap.playhead = std::chrono::nanoseconds{clamp_monotonic_locked(snap.playhead.count())};
    return snap;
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
    const MediaClockSnapshot audio_snap = audio_.snapshot();
    const std::int64_t fb =
        latch_or_eval_fallback_locked(now_ns, audio_snap.playhead.count(), speed_);
    return MediaClockSnapshot{std::chrono::nanoseconds{clamp_monotonic_locked(fb)}, speed_, epoch_,
                              true};
  }

  MediaClockSnapshot audio_snap = audio_.snapshot();
  audio_snap.playhead = std::chrono::nanoseconds{clamp_monotonic_locked(audio_snap.playhead.count())};
  return audio_snap;
}

}  // namespace yacut::core
