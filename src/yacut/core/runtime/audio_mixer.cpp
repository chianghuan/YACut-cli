// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/runtime/audio_mixer.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <utility>

#include "yacut/core/coroutine/when_all.hpp"
#include "yacut/core/runtime/run_on.hpp"

namespace yacut::core {
namespace {

bool track_active_in_audio(const AudioRequest& request, TrackId track) noexcept {
  if (request.clip_plan) {
    return std::find(request.active_tracks.begin(), request.active_tracks.end(), track) !=
           request.active_tracks.end();
  }
  if (request.active_tracks.empty()) {
    return true;
  }
  return std::find(request.active_tracks.begin(), request.active_tracks.end(), track) !=
         request.active_tracks.end();
}

AudioRequest sub_request_for(const AudioRequest& request, TrackId track) {
  AudioRequest sub = request;
  sub.active_tracks.assign(1, track);
  if (request.clip_plan) {
    sub.clips.clear();
    for (const AudioClipRequest& clip : request.clips) {
      if (clip.track == track) {
        sub.clips.push_back(clip);
      }
    }
  }
  return sub;
}

float soft_limit_sample(float x) noexcept {
  if (!std::isfinite(x)) {
    return 0.0F;
  }
  constexpr float kKnee = 0.95F;
  constexpr float kHeadroom = 0.05F;
  const float abs_x = std::fabs(x);
  if (abs_x <= kKnee) {
    return x;
  }
  const float limited = kKnee + kHeadroom * std::tanh((abs_x - kKnee) / kHeadroom);
  return std::clamp(std::copysign(limited, x), -1.0F, 1.0F);
}

}  // namespace

AudioMixer::AudioMixer(std::string_view name, Executor& executor)
    : name_(name), executor_(executor) {}

Task<AudioResult> AudioMixer::mix(AudioRequest request, std::vector<TrackId> tracks,
                                TrackPullFn pull_track) {
  // 先按值取出轻量 TokenContext 再移动 request，避免 run_on 实参求值顺序造成 use-after-move。
  const TokenContext context = request.context;
  return run_on<AudioResult>(
      executor_, context, name_, metrics(),
      [this, req = std::move(request), track_list = std::move(tracks),
       pull = std::move(pull_track)]() mutable -> Task<AudioResult> {
        co_return co_await mix_on_executor(req, track_list, pull);
      });
}

Task<AudioResult> AudioMixer::mix_on_executor(const AudioRequest& request,
                                              const std::vector<TrackId>& tracks,
                                              const TrackPullFn& pull_track) {
  if (!request.output_format.valid() || request.range.empty()) {
    co_return AudioResult::failed(ExecError::invalid_state);
  }
  if (request.cancelled()) {
    co_return AudioResult::cancelled();
  }

  AudioBlock mixed = AudioBlock::silence(request.output_format, request.range.frames);

  // 全局静音时仍返回等长静音块，跳过上游解码与混音开销。
  if (request.master_muted || request.master_gain <= 0.0F) {
    if (limiter_ != nullptr) {
      limiter_->reset();
    }
    mixed_blocks_.fetch_add(1U, std::memory_order_relaxed);
    co_return AudioResult::success(std::move(mixed), request.range);
  }

  std::vector<Task<AudioResult>> tasks;
  tasks.reserve(tracks.size());

  for (TrackId track : tracks) {
    if (!track_active_in_audio(request, track)) {
      continue;
    }
    if (!pull_track) {
      co_return AudioResult::failed(ExecError::invalid_state);
    }
    tasks.push_back(pull_track(track, sub_request_for(request, track)));
  }

  if (!tasks.empty()) {
    PhaseTimer upstream(metrics());
    std::vector<AudioResult> results = co_await when_all_on(executor_, std::move(tasks));
    upstream.record(WaitPhase::upstream, name_, request.context);
    if (request.cancelled()) {
      co_return AudioResult::cancelled();
    }

    const std::uint32_t channels = request.output_format.channel_count;
    const std::size_t frames = static_cast<std::size_t>(request.range.frames);

    for (const AudioResult& track_result : results) {
      if (track_result.status == ExecStatus::failed) {
        co_return AudioResult::failed(track_result.error);
      }
      if (track_result.status != ExecStatus::ok || !track_result.samples.valid()) {
        continue;
      }
      if (track_result.samples.format.channel_count != channels ||
          static_cast<std::size_t>(track_result.samples.frames) != frames) {
        co_return AudioResult::failed(ExecError::execution_failed);
      }
      for (std::uint32_t c = 0; c < channels; ++c) {
        float* dst = mixed.channel_data(c);
        const float* src = track_result.samples.channel_data(c);
        for (std::size_t i = 0; i < frames; ++i) {
          dst[i] += src[i];
        }
      }
    }
  }

  // 主增益与限幅：可选 4x 过采样真峰值砖墙限幅器，否则使用零延迟软拐点峰值限幅。
  const float gain = request.master_gain;
  if (true_peak_limiter_enabled_.load(std::memory_order_acquire)) {
    for (float& sample : mixed.samples) {
      const float scaled = sample * gain;
      sample = std::isfinite(scaled) ? scaled : 0.0F;
    }
    const std::uint32_t sample_rate = request.output_format.sample_rate;
    const std::uint32_t channels = request.output_format.channel_count;
    const float ceiling = true_peak_ceiling_dbtp_.load(std::memory_order_acquire);
    if (limiter_ == nullptr || limiter_->sample_rate() != sample_rate ||
        limiter_->channels() != channels) {
      limiter_ = std::make_unique<TruePeakLimiter>(sample_rate, channels, ceiling);
      limiter_reset_requested_.store(false, std::memory_order_release);
    } else {
      if (limiter_->ceiling_dbtp() != ceiling) {
        limiter_->set_ceiling_dbtp(ceiling);
      }
      if (limiter_reset_requested_.exchange(false, std::memory_order_acq_rel)) {
        limiter_->reset();
      }
    }
    limiter_channel_ptrs_.resize(channels);
    for (std::uint32_t c = 0; c < channels; ++c) {
      limiter_channel_ptrs_[c] = mixed.channel_data(c);
    }
    limiter_->process_planar(limiter_channel_ptrs_,
                             static_cast<std::size_t>(request.range.frames));
  } else {
    for (float& sample : mixed.samples) {
      sample = soft_limit_sample(sample * gain);
    }
  }

  mixed_blocks_.fetch_add(1U, std::memory_order_relaxed);
  co_return AudioResult::success(std::move(mixed), request.range);
}

}  // namespace yacut::core
