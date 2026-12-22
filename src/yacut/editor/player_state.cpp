// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/player_internal.hpp"

#include <utility>

namespace yacut::editor::detail {

void ScrubMailbox::record_sample(Clock::time_point sample_now, std::chrono::nanoseconds clamped,
                                 ScrubOptions opts) {
  pending = true;
  target = clamped;
  options = opts;
  history.push_back(ScrubSample{sample_now, clamped});
  // 保留最近 ~150ms 的真实 UI 采样窗口，用于独立于解码耗时稳定估算拖动速度。
  while (history.size() > 2 &&
         (sample_now - history[1].at) > std::chrono::milliseconds(150)) {
    history.pop_front();
  }
  if (history.size() > 64) {
    history.pop_front();
  }
}

std::optional<ScrubStepInput> ScrubMailbox::take_pending() noexcept {
  if (!pending) {
    return std::nullopt;
  }
  ScrubStepInput step;
  step.target = target;
  step.options = options;
  if (history.size() >= 2) {
    const ScrubSample& first = history.front();
    const ScrubSample& last = history.back();
    step.ui_window_dt =
        std::chrono::duration_cast<std::chrono::nanoseconds>(last.at - first.at);
    step.ui_window_span = last.position >= first.position ? (last.position - first.position)
                                                          : (first.position - last.position);
    if (step.ui_window_dt >= std::chrono::milliseconds(40)) {
      step.ui_velocity = static_cast<double>(step.ui_window_span.count()) /
                         static_cast<double>(step.ui_window_dt.count());
    }
  }
  pending = false;
  return step;
}

std::optional<std::chrono::nanoseconds> ScrubMailbox::take_pending_target_and_clear() noexcept {
  std::optional<std::chrono::nanoseconds> result;
  if (pending) {
    result = target;
    pending = false;
  }
  history.clear();
  return result;
}

void ScrubMailbox::clear() noexcept {
  pending = false;
  history.clear();
}

void ControlChannel::request_refill() noexcept {
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (quit) {
      return;
    }
    refill_requested = true;
  }
  signal.notify_all();
}

void PublishedState::set_duration(std::chrono::nanoseconds dur) noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  duration_ns_ = dur.count();
  published_.duration = dur;
}

void PublishedState::update_duration_only(std::chrono::nanoseconds dur) noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  duration_ns_ = dur.count();
}

void PublishedState::set_volume(float volume) noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  master_volume_ = volume < 0.0F ? 0.0F : volume;
}

void PublishedState::set_mute(bool mute) noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  master_muted_ = mute;
}

PublishedState::MixParams PublishedState::mix_params() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return MixParams{master_volume_, master_muted_};
}

void PublishedState::set_loop(bool enabled) noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  loop_ = enabled;
}

bool PublishedState::loop_enabled() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return loop_;
}

void PublishedState::set_silent_audio_fallback(bool enabled) noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  silent_audio_fallback_ = enabled;
}

bool PublishedState::silent_audio_fallback() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return silent_audio_fallback_;
}

std::chrono::nanoseconds PublishedState::duration() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return std::chrono::nanoseconds{duration_ns_};
}

core::TransportSnapshot PublishedState::snapshot() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return published_;
}

void PublishedState::set_progress_callback(YACutPlayer::ProgressCallback callback) {
  std::lock_guard<std::mutex> lock(mutex_);
  progress_callback_ = std::move(callback);
  has_last_progress_ = false;
}

void PublishedState::publish_and_notify(const core::TransportSnapshot& state) {
  YACutPlayer::ProgressCallback callback;
  bool should_notify = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    published_ = state;
    if (progress_callback_) {
      const bool changed = !has_last_progress_ ||
                           last_progress_.playhead != state.playhead ||
                           last_progress_.duration != state.duration ||
                           last_progress_.state != state.state;
      if (changed) {
        last_progress_ = state;
        has_last_progress_ = true;
        callback = progress_callback_;
        should_notify = true;
      }
    }
  }
  if (should_notify && callback) {
    callback(state);
  }
}

void PublishedState::set_runtime_event_callback(RuntimeEventCallback callback) {
  std::lock_guard<std::mutex> lock(mutex_);
  runtime_event_callback_ = std::move(callback);
}

void PublishedState::notify_runtime_event(const RuntimeEvent& event) {
  RuntimeEventCallback callback;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    callback = runtime_event_callback_;
  }
  if (callback) {
    callback(event);
  }
}

void AudioOutputState::stop_output() noexcept {
  eos.store(false, std::memory_order_release);
  in_runtime_fallback = false;
  if (started && device != nullptr) {
    device->stop();
    started = false;
  }
}

void AudioOutputState::close_device() noexcept {
  in_runtime_fallback = false;
  if (device_open && device != nullptr) {
    device->close();
    device_open = false;
  }
}

void AudioOutputState::release_device() noexcept {
  owner.reset();
  device = nullptr;
  device_open = false;
  in_runtime_fallback = false;
  channels = 0;
}

}  // namespace yacut::editor::detail
