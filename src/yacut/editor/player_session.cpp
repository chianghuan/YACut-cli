// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/player_internal.hpp"

#include <thread>
#include <utility>

namespace yacut::editor::detail {

PlayerSession::PlayerSession(EditorRuntime& rt, hal::VideoSurface& surf,
                             std::weak_ptr<ControlChannel> ctrl,
                             std::shared_ptr<EditorPipeline> shared_pipeline)
    : surface(&surf),
      transport(rt.control),
      graph(std::move(shared_pipeline)),
      control(std::move(ctrl)) {}

std::size_t PlayerSession::total_in_flight_locked() const noexcept {
  return video_tokens_in_flight + refresh_in_flight + prewarm_in_flight +
         (audio_in_flight ? 1U : 0U);
}

bool PlayerSession::wait_all_drained(std::chrono::milliseconds timeout) {
  std::unique_lock<std::mutex> lock(in_flight_mutex);
  return in_flight_cv.wait_for(lock, timeout,
                               [this] { return total_in_flight_locked() == 0; });
}

void PlayerSession::wait_all_drained_forever() {
  std::unique_lock<std::mutex> lock(in_flight_mutex);
  in_flight_cv.wait(lock, [this] { return total_in_flight_locked() == 0; });
}

void PlayerSession::cancel_pending_prewarm() noexcept {
  std::lock_guard<std::mutex> lock(in_flight_mutex);
  pending_prewarm.reset();
}

bool PlayerSession::enqueue_prewarm(PendingPrewarm next) {
  std::lock_guard<std::mutex> lock(in_flight_mutex);
  const bool prev_include_now =
      pending_prewarm.has_value() && pending_prewarm->include_now_clips;
  next.include_now_clips = next.include_now_clips || prev_include_now;
  pending_prewarm = next;
  if (!prewarm_running) {
    prewarm_running = true;
    return true;
  }
  return false;
}

std::optional<PlayerSession::PendingPrewarm> PlayerSession::take_next_prewarm() noexcept {
  std::lock_guard<std::mutex> lock(in_flight_mutex);
  if (!pending_prewarm.has_value()) {
    prewarm_running = false;
    return std::nullopt;
  }
  std::optional<PendingPrewarm> next = pending_prewarm;
  pending_prewarm.reset();
  return next;
}

bool PlayerSession::consume_failed() noexcept {
  std::lock_guard<std::mutex> lock(in_flight_mutex);
  return std::exchange(failed, false);
}

bool PlayerSession::is_audio_in_flight() noexcept {
  std::lock_guard<std::mutex> lock(in_flight_mutex);
  return audio_in_flight;
}

bool PlayerSession::should_force_present(std::size_t max_skips) noexcept {
  std::lock_guard<std::mutex> lock(in_flight_mutex);
  return consecutive_skipped >= max_skips;
}

void PlayerSession::reset_consecutive_skipped() noexcept {
  std::lock_guard<std::mutex> lock(in_flight_mutex);
  consecutive_skipped = 0;
}

// 只能在 total_in_flight == 0 之后调用：先按模式拆管线或仅卸下预览汇点，再通知输出面解绑呈现资源。
void PlayerSession::teardown_after_drain(bool call_surface_detach,
                                         bool preserve_shared_pipeline) noexcept {
  if (graph != nullptr) {
    if (preserve_shared_pipeline) {
      graph->video().detach_sink();
      if (graph->audio() != nullptr) {
        graph->audio()->detach_sink();
      }
    } else {
      graph->shutdown();
    }
    graph.reset();
  }
  if (call_surface_detach && surface != nullptr) {
    surface->detach_renderer();
  }
  surface = nullptr;
}

InFlightGuard::InFlightGuard(std::shared_ptr<PlayerSession> session, InFlightKind kind) noexcept
    : session_(std::move(session)), kind_(kind) {
  if (!session_) {
    return;
  }
  std::lock_guard<std::mutex> lock(session_->in_flight_mutex);
  switch (kind_) {
    case InFlightKind::video_token:
      ++session_->video_tokens_in_flight;
      break;
    case InFlightKind::refresh:
      ++session_->refresh_in_flight;
      break;
    case InFlightKind::audio_block:
      session_->audio_in_flight = true;
      break;
    case InFlightKind::prewarm:
      ++session_->prewarm_in_flight;
      break;
  }
}

InFlightGuard::InFlightGuard(InFlightGuard&& other) noexcept
    : session_(std::move(other.session_)), kind_(other.kind_) {}

InFlightGuard& InFlightGuard::operator=(InFlightGuard&& other) noexcept {
  if (this != &other) {
    release();
    session_ = std::move(other.session_);
    kind_ = other.kind_;
  }
  return *this;
}

InFlightGuard::~InFlightGuard() { release(); }

void InFlightGuard::release() noexcept {
  if (!session_) {
    return;
  }
  // 持有局部强引用直至解锁并通知完成，保证 in_flight_mutex / in_flight_cv 全程存活。
  std::shared_ptr<PlayerSession> session = std::move(session_);
  {
    std::lock_guard<std::mutex> lock(session->in_flight_mutex);
    switch (kind_) {
      case InFlightKind::video_token:
        if (session->video_tokens_in_flight > 0) {
          --session->video_tokens_in_flight;
        }
        break;
      case InFlightKind::refresh:
        if (session->refresh_in_flight > 0) {
          --session->refresh_in_flight;
        }
        break;
      case InFlightKind::audio_block:
        session->audio_in_flight = false;
        break;
      case InFlightKind::prewarm:
        if (session->prewarm_in_flight > 0) {
          --session->prewarm_in_flight;
        }
        break;
    }
  }
  session->in_flight_cv.notify_all();
}

// 极端驱动/内核卡死兜底：独立于线程池的后台回收线程，等在途协程真正归零后按序拆除图、
// 输出面与运行时；正常路径不会创建任何收尸线程。
void retire_orphaned_session(OrphanedSession orphan) {
  std::thread([state = std::move(orphan)]() mutable {
    if (state.session) {
      state.session->wait_all_drained_forever();
      state.session->teardown_after_drain(state.owns_surface, state.preserve_shared_pipeline);
      state.session.reset();
    }
    state.surface_owner.reset();
    state.runtime.reset();
  }).detach();
}

core::Task<void> run_prewarm_loop(std::shared_ptr<PlayerSession> session, InFlightGuard guard) {
  for (;;) {
    std::optional<PlayerSession::PendingPrewarm> next = session->take_next_prewarm();
    if (!next.has_value()) {
      break;
    }
    if (next->ctx.cancelled() || session->graph == nullptr) {
      continue;
    }
    static_cast<void>(co_await session->graph->video().prewarm_async(
        next->ctx, next->playhead, next->direction, next->keyframe_scrub_mode,
        next->include_now_clips, next->speed));
  }
  session.reset();
  guard.release();
  co_return;
}

core::Task<void> run_token(std::shared_ptr<PlayerSession> session, InFlightGuard guard,
                           VideoToken token, core::TokenAdmission::Slot slot) {
  VideoResult result = co_await session->graph->video().execute(token);
  slot.release();

  if (result.status == ExecStatus::ok || result.status == ExecStatus::skipped ||
      result.status == ExecStatus::failed) {
    std::lock_guard<std::mutex> lock(session->in_flight_mutex);
    if (result.status == ExecStatus::ok) {
      session->consecutive_skipped = 0;
    } else if (result.status == ExecStatus::skipped) {
      ++session->consecutive_skipped;
    } else if (result.status == ExecStatus::failed) {
      session->failed = true;
    }
  }

  std::shared_ptr<ControlChannel> ctrl = session->control.lock();
  session.reset();
  guard.release();
  if (ctrl) {
    ctrl->request_refill();
  }
  co_return;
}

core::Task<void> run_refresh(std::shared_ptr<PlayerSession> session, InFlightGuard guard,
                             VideoToken token, std::shared_ptr<RefreshCompletion> completion) {
  VideoResult result = co_await session->graph->video().execute(token);
  {
    std::lock_guard<std::mutex> lock(completion->mutex);
    completion->result = std::move(result);
    completion->done = true;
  }
  completion->signal.notify_all();
  session.reset();
  guard.release();
  co_return;
}

core::Task<void> run_audio_block(std::shared_ptr<PlayerSession> session, InFlightGuard guard,
                                 core::AudioRequest request) {
  // 实时预览中音频块异常不终止整体播放（由 AudioTrackStage 降级静音或由 PlaybackClock 平滑切回墙钟）。
  // request 由本协程按值持有且此后不再使用，move 交给管线，避免整包 AudioRequest 拷贝。
  const core::AudioResult result = co_await session->graph->audio()->execute(std::move(request));
  std::shared_ptr<ControlChannel> ctrl = session->control.lock();
  session.reset();
  guard.release();
  // 写完一块后立刻触发下一轮水位检查，尽快把 SPSC 环缓填满到目标水位。
  if (result.status == ExecStatus::ok && ctrl) {
    ctrl->request_refill();
  }
  co_return;
}

}  // namespace yacut::editor::detail
