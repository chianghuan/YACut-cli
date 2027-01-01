// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/player_internal.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

#include "yacut/core/coroutine/sync_wait.hpp"

namespace yacut::editor {

using detail::Clock;
using detail::InFlightGuard;
using detail::InFlightKind;
using detail::kAudioBlockFrames;
using detail::kAudioPrerollBlocks;
using detail::PublishedState;
using detail::run_audio_block;
using detail::Status;

Status YACutPlayer::Impl::open_audio_output() {
  if (audio_.device == nullptr || session_->graph->audio() == nullptr) {
    return {};
  }
  const core::AudioFormat fmt = session_->graph->audio()->format();
  const Status opened =
      audio_.device->open(hal::AudioOutputConfig{fmt.sample_rate, fmt.channel_count});
  if (!opened.ok()) {
    if (!audio_.allow_silent_fallback) {
      return opened;
    }
    // 无声卡或音频设备打开失败时自动降级为纯墙钟静音播放：卸载实时音频汇点，不阻断画面预览。
    session_->graph->audio()->detach_sink();
    audio_.release_device();
    published_state_.set_silent_audio_fallback(true);
    emit_runtime_event(RuntimeEvent{RuntimeEventKind::audio_fallback_silent, opened});
    return {};
  }
  audio_.device_open = true;
  audio_.channels = fmt.channel_count;
  return {};
}

// 音频设备硬件回调（严格无锁、无分配、无协程）：只读 SPSC 环缓并更新主时钟。
void YACutPlayer::Impl::audio_fill_callback(void* user,
                                            std::span<float> interleaved_out) noexcept {
  auto* self = static_cast<Impl*>(user);
  if (self == nullptr || !self->session_ || self->session_->graph == nullptr ||
      self->session_->graph->audio() == nullptr ||
      self->session_->graph->audio()->ring() == nullptr) {
    std::fill(interleaved_out.begin(), interleaved_out.end(), 0.0F);
    return;
  }
  self->audio_.callback_ticks.fetch_add(1U, std::memory_order_release);
  const std::size_t consumed =
      self->session_->graph->audio()->ring()->read_or_silence(interleaved_out);
  const std::uint32_t channels = self->audio_.channels;
  const std::size_t requested_frames =
      channels > 0 ? (interleaved_out.size() / static_cast<std::size_t>(channels)) : 0;
  // 流尾排空阶段（audio_.eos==true）：环缓读空后补发的静音正把硬件缓冲中最后那段
  // device_latency 的真声音推出扬声器，按硬件实际拉走帧数推进时钟至时间线终点。
  const std::size_t clock_frames =
      self->audio_.eos.load(std::memory_order_acquire)
          ? std::max(consumed, requested_frames)
          : consumed;
  const std::chrono::nanoseconds latency =
      self->audio_.device != nullptr ? self->audio_.device->device_latency()
                                     : std::chrono::nanoseconds::zero();
  self->session_->clock.on_audio_consumed(clock_frames, latency);
}

bool YACutPlayer::Impl::audio_enabled() const noexcept {
  return audio_.device_open && audio_.device != nullptr && session_ &&
         session_->graph != nullptr && session_->graph->audio() != nullptr &&
         session_->graph->audio()->ring() != nullptr &&
         session_->graph->audio()->has_tracks();
}

void YACutPlayer::Impl::stop_audio_output() noexcept { audio_.stop_output(); }

core::AudioRequest YACutPlayer::Impl::build_audio_request(
    AudioPipeline& audio, std::int64_t start_sample, std::int64_t frames,
    const core::TransportSnapshot& state) const {
  const PublishedState::MixParams mix = published_state_.mix_params();
  return audio.make_request(core::SampleRange{start_sample, frames}, state.epoch,
                            transport_.cancel_view(), state.speed, mix.volume, mix.muted);
}

void YACutPlayer::Impl::start_audio_output_or_fallback(const core::TransportSnapshot& state,
                                                       Clock::time_point start_at,
                                                       std::uint32_t sample_rate) {
  session_->clock.reset(state.playhead, state.speed, state.epoch, /*running=*/true, start_at,
                        /*audio_expected=*/true, sample_rate);
  if (audio_.started) {
    return;
  }
  audio_.in_runtime_fallback = false;
  const Status started = audio_.device->start(&Impl::audio_fill_callback, this);
  if (started.ok()) {
    audio_.started = true;
    published_state_.set_silent_audio_fallback(false);
    return;
  }
  // 音频设备启动失败时立即切回纯墙钟，不白等启动宽限期。
  audio_.in_runtime_fallback = true;
  audio_.fallback_tick_snapshot = audio_.callback_ticks.load(std::memory_order_acquire);
  published_state_.set_silent_audio_fallback(true);
  session_->clock.reset(state.playhead, state.speed, state.epoch, /*running=*/true, start_at,
                        /*audio_expected=*/false, sample_rate);
  emit_runtime_event(RuntimeEvent{RuntimeEventKind::audio_fallback_silent, started});
}

void YACutPlayer::Impl::preroll_and_start_audio(const core::TransportSnapshot& state) {
  if (!audio_enabled()) {
    return;
  }
  AudioPipeline& audio = *session_->graph->audio();
  const core::AudioFormat fmt = audio.format();
  const std::int64_t total_samples = core::time_to_sample(content_.duration, fmt.sample_rate);
  audio_.next_sample = core::time_to_sample(state.playhead, fmt.sample_rate);
  audio_.eos.store(false, std::memory_order_release);
  audio.ring()->reset(state.epoch);

  const double speed = state.speed > 0.0 ? state.speed : 1.0;
  for (std::size_t i = 0; i < kAudioPrerollBlocks; ++i) {
    if (audio_.next_sample >= total_samples ||
        audio.ring()->writable_frames() < static_cast<std::size_t>(kAudioBlockFrames)) {
      break;
    }
    const std::int64_t remaining_tl = total_samples - audio_.next_sample;
    const std::int64_t max_out =
        speed == 1.0
            ? remaining_tl
            : std::max<std::int64_t>(
                  1, static_cast<std::int64_t>(std::ceil(static_cast<double>(remaining_tl) / speed)));
    const std::int64_t frames = std::min(kAudioBlockFrames, max_out);
    core::AudioRequest req = build_audio_request(audio, audio_.next_sample, frames, state);
    const core::AudioResult res = core::sync_wait(audio.execute(req));
    if (!res.ok()) {
      break;
    }
    const std::int64_t tl_advance =
        speed == 1.0
            ? frames
            : std::min(remaining_tl,
                       std::max<std::int64_t>(
                           1, static_cast<std::int64_t>(
                                  std::llround(static_cast<double>(frames) * speed))));
    audio_.next_sample += tl_advance;
  }
  audio_.eos.store(audio_.next_sample >= total_samples, std::memory_order_release);

  start_audio_output_or_fallback(state, Clock::now(), fmt.sample_rate);
}

void YACutPlayer::Impl::pump_audio_async(const core::TransportSnapshot& state) {
  if (!audio_enabled() || session_->is_audio_in_flight()) {
    return;
  }

  AudioPipeline& audio = *session_->graph->audio();
  const core::AudioFormat fmt = audio.format();
  const std::int64_t total_samples = core::time_to_sample(content_.duration, fmt.sample_rate);
  if (audio_.next_sample >= total_samples) {
    audio_.eos.store(true, std::memory_order_release);
    return;
  }
  if (audio.ring()->writable_frames() < static_cast<std::size_t>(kAudioBlockFrames)) {
    return;
  }

  const double speed = state.speed > 0.0 ? state.speed : 1.0;
  const std::int64_t remaining_tl = total_samples - audio_.next_sample;
  const std::int64_t max_out =
      speed == 1.0
          ? remaining_tl
          : std::max<std::int64_t>(
                1, static_cast<std::int64_t>(std::ceil(static_cast<double>(remaining_tl) / speed)));
  const std::int64_t frames = std::min(kAudioBlockFrames, max_out);
  core::AudioRequest req = build_audio_request(audio, audio_.next_sample, frames, state);
  const std::int64_t tl_advance =
      speed == 1.0
          ? frames
          : std::min(remaining_tl,
                     std::max<std::int64_t>(
                         1, static_cast<std::int64_t>(
                                std::llround(static_cast<double>(frames) * speed))));
  audio_.next_sample += tl_advance;
  if (audio_.next_sample >= total_samples) {
    audio_.eos.store(true, std::memory_order_release);
  }

  InFlightGuard guard(session_, InFlightKind::audio_block);
  core::dispatch_on(runtime_->audio,
                    run_audio_block(session_, std::move(guard), std::move(req)));
}

void YACutPlayer::Impl::check_audio_clock_fallback() {
  if (!audio_enabled() || !audio_.started || !session_) {
    return;
  }
  const core::PlaybackClockMode clock_mode = session_->clock.mode();
  if (!audio_.in_runtime_fallback && clock_mode == core::PlaybackClockMode::audio_fallback) {
    audio_.in_runtime_fallback = true;
    audio_.fallback_tick_snapshot = audio_.callback_ticks.load(std::memory_order_acquire);
    published_state_.set_silent_audio_fallback(true);
    emit_runtime_event(RuntimeEvent{RuntimeEventKind::audio_fallback_silent,
                                    core::Status{core::ErrorCode::audio_failed}});
  } else if (audio_.in_runtime_fallback) {
    const std::uint64_t ticks = audio_.callback_ticks.load(std::memory_order_acquire);
    if (ticks > audio_.fallback_tick_snapshot) {
      // 音频硬件回调恢复拉流：以当前播头平滑重锚主时钟并解除 fallback 锁存，避免下拍重入降级态。
      const core::MediaClockSnapshot cur = session_->clock.snapshot();
      const core::AudioFormat fmt = session_->graph->audio()->format();
      const std::chrono::nanoseconds anchor =
          std::clamp(cur.playhead, std::chrono::nanoseconds::zero(), content_.duration);
      session_->clock.reset(anchor, cur.speed, cur.epoch, /*running=*/true, Clock::now(),
                            /*audio_expected=*/true, fmt.sample_rate);
      audio_.in_runtime_fallback = false;
      published_state_.set_silent_audio_fallback(false);
      emit_runtime_event(RuntimeEvent{RuntimeEventKind::audio_recovered, core::Status{}});
    }
  }
}

}  // namespace yacut::editor
