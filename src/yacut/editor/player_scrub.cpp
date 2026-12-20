// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/player_internal.hpp"

#include <algorithm>
#include <cstdio>

#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/debug_trace.hpp"

namespace yacut::editor {

using detail::Clock;
using detail::ScrubStepInput;
using detail::Status;

void YACutPlayer::Impl::clear_scrub_state() noexcept {
  scrubbing_ = false;
  std::lock_guard<std::mutex> lock(control_->mutex);
  control_->scrub.clear();
}

Status YACutPlayer::Impl::do_begin_scrub() {
  if (content_.duration <= std::chrono::nanoseconds::zero()) {
    return core::ErrorCode::not_ready;
  }
  const bool was_playing = playing_;
  if (playing_) {
    static_cast<void>(do_pause());
  }
  has_suspended_session_ = false;
  {
    std::lock_guard<std::mutex> lock(control_->mutex);
    control_->scrub.clear();
  }
  if (!scrubbing_) {
    const Clock::time_point now = Clock::now();
    core::TransportSnapshot state = core::sync_wait(transport_.snapshot(now));
    const std::chrono::nanoseconds clamped =
        std::clamp(state.playhead, std::chrono::nanoseconds::zero(), content_.duration);
    // 若从播放态进入 Scrub，必须抬高硬取消下限并排空残留在 PreviewSink / AudioPipeline 中的旧播放任务，
    // 避免它们在暂停时钟下阻塞后续 scrub_advance 的 drain。
    if (was_playing) {
      core::Expected<core::TransportSnapshot> settled =
          core::sync_wait(transport_.seek(clamped, admission_, now));
      if (!settled) {
        return settled.error();
      }
      state = settled.value();
      if (const Status drained = sync_clock_and_drain(state, now); !drained.ok()) {
        return drained;
      }
    }
    last_scrub_target_ = clamped;
    scrubbing_ = true;
  }
  return {};
}

Status YACutPlayer::Impl::do_scrub_step(const ScrubStepInput& step) {
  if (content_.duration <= std::chrono::nanoseconds::zero()) {
    return core::ErrorCode::not_ready;
  }
  const std::chrono::nanoseconds target =
      std::clamp(step.target, std::chrono::nanoseconds::zero(), content_.duration);
  const Clock::time_point now = Clock::now();
  // 时间线轴（playhead）方向：与片段是否倒放无关，源轴方向由解码侧换算。
  const std::int64_t timeline_direction = (target >= last_scrub_target_) ? 1 : -1;

  // auto_velocity：不再按速度降级到关键帧精度。长 GOP 素材下每步注入的是 GOP 关键帧，
  // 实测造成 ±一个 GOP（4.17s）的画面跳变（草稿 10 拖动测试：155 步偏差 2.9~3.7s），
  // 代价远大于收益，因此自动模式始终用 exact；需要关键帧精度时由调用方显式指定。
  const core::SeekAccuracy accuracy =
      (step.options.accuracy == ScrubAccuracy::keyframe) ? core::SeekAccuracy::keyframe
                                                         : core::SeekAccuracy::exact;

  if (core::trace_scrub_enabled()) {
    std::fprintf(stderr,
                 "[scrub-step] target_tl=%.3fs dir=%lld ui_vel=%.2fx win_span=%.0fms "
                 "win_dt=%.0fms mode=%s\n",
                 static_cast<double>(target.count()) / 1e9,
                 static_cast<long long>(timeline_direction), step.ui_velocity,
                 static_cast<double>(step.ui_window_span.count()) / 1e6,
                 static_cast<double>(step.ui_window_dt.count()) / 1e6,
                 accuracy == core::SeekAccuracy::keyframe ? "KEYFRAME" : "EXACT");
  }

  core::ScrubHint hint;
  hint.active = true;
  hint.accuracy = accuracy;
  hint.timeline_direction = timeline_direction;

  core::Expected<core::TransportSnapshot> advanced =
      core::sync_wait(transport_.scrub_advance(target, now));
  if (!advanced) {
    return advanced.error();
  }
  const core::TransportSnapshot state = advanced.value();
  if (const Status drained = sync_clock_and_drain(state, now); !drained.ok()) {
    return drained;
  }

  session_->graph->video().set_scrub_hint(hint);
  dispatch_prewarm(target, timeline_direction >= 0 ? 1 : -1,
                   /*keyframe_scrub_mode=*/(accuracy == core::SeekAccuracy::keyframe),
                   /*include_now_clips=*/false);
  if (const Status synced = sync_epoch(state.epoch, target); !synced.ok()) {
    return synced;
  }

  const Clock::time_point refresh_begin = Clock::now();
  const Status presented = refresh_frame(state, target, hint);
  last_scrub_target_ = target;
  if (core::trace_scrub_enabled()) {
    std::fprintf(stderr, "[scrub-done] t=%.1f tl=%.3f dir=%lld acc=%s ms=%.1f ok=%d\n",
                 core::trace_elapsed_ms(), static_cast<double>(target.count()) / 1e9,
                 static_cast<long long>(timeline_direction),
                 accuracy == core::SeekAccuracy::keyframe ? "KEYFRAME" : "EXACT",
                 std::chrono::duration<double, std::milli>(Clock::now() - refresh_begin).count(),
                 presented.ok() ? 1 : 0);
  }
  return presented;
}

Status YACutPlayer::Impl::do_end_scrub(bool has_final_position,
                                       std::chrono::nanoseconds final_position) {
  std::optional<std::chrono::nanoseconds> pending_target;
  {
    std::lock_guard<std::mutex> lock(control_->mutex);
    pending_target = control_->scrub.take_pending_target_and_clear();
  }
  const bool had_pending = pending_target.has_value();
  const bool was_scrubbing = scrubbing_;
  scrubbing_ = false;
  has_suspended_session_ = false;

  if (!was_scrubbing && !has_final_position && !had_pending) {
    return {};
  }
  if (content_.duration <= std::chrono::nanoseconds::zero()) {
    return core::ErrorCode::not_ready;
  }

  const std::chrono::nanoseconds raw_target =
      has_final_position ? final_position : pending_target.value_or(last_scrub_target_);
  const std::chrono::nanoseconds target =
      std::clamp(raw_target, std::chrono::nanoseconds::zero(), content_.duration);

  const Clock::time_point now = Clock::now();
  // settle + 精确落定：推进硬取消下限作废过程帧，确保最终上屏的是精确帧，并保持暂停态。
  static_cast<void>(core::sync_wait(transport_.scrub_settle(admission_, now)));
  core::Expected<core::TransportSnapshot> seeked =
      core::sync_wait(transport_.seek(target, admission_, now));
  if (!seeked) {
    return seeked.error();
  }
  const core::TransportSnapshot state = seeked.value();
  if (const Status synced = drain_and_sync_epoch(state, target, now); !synced.ok()) {
    return synced;
  }
  return refresh_frame(state, target);
}

}  // namespace yacut::editor
