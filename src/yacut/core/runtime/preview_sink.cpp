// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/runtime/preview_sink.hpp"

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

#include "yacut/core/coroutine/callback_awaiter.hpp"
#include "yacut/core/coroutine/detached.hpp"
#include "yacut/core/runtime/run_on.hpp"

namespace yacut::core {

namespace {

// 诊断开关（与 frame_graph_executor 同一环境变量）：打印实际上屏时刻以对账。
bool trace_pts_enabled() noexcept {
  static const bool enabled = [] {
    const char* env = std::getenv("YACUT_TRACE_PTS");
    return env != nullptr && env[0] != '\0' && env[0] != '0';
  }();
  return enabled;
}

double trace_ms() noexcept {
  static const auto origin = std::chrono::steady_clock::now();
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - origin)
      .count();
}

// token id → 该 token 实际使用的源素材帧时刻（诊断日志用，见 YACUT_TRACE_PTS）。
std::mutex& dbg_pts_mutex() noexcept {
  static std::mutex mutex;
  return mutex;
}

std::map<std::uint64_t, std::chrono::nanoseconds>& dbg_pts_map() noexcept {
  static std::map<std::uint64_t, std::chrono::nanoseconds> table;
  return table;
}

constexpr std::chrono::steady_clock::time_point kNoDeadline{};
// 提前到达时的直接上屏容差：提前不超过 1ms 视为准点，避免频繁超短定时唤醒。
constexpr std::chrono::nanoseconds kEarlyPresentTolerance = std::chrono::milliseconds(1);
// 单次异步定时等待的最长切片：醒来后重查主时钟，既能及时吸收未来音频主时钟的
// 微小漂移，也避免长睡导致外部状态感知迟钝。
constexpr std::chrono::nanoseconds kMaxWaitSlice = std::chrono::milliseconds(15);
// 上屏耗时提前量补偿上限：防止偶发卡顿把后续呈现时间算偏。
constexpr std::chrono::nanoseconds kMaxLatencyCompensation = std::chrono::milliseconds(10);

Task<void> run_drive_on_strand(std::function<void()> fn) {
  fn();
  co_return;
}

}  // namespace

// DBG-FLYWIRE：解码侧记录、呈现侧查询。定位完删除。
void dbg_record_source_pts(std::uint64_t token_id, std::chrono::nanoseconds pts) noexcept {
  std::lock_guard<std::mutex> lock(dbg_pts_mutex());
  auto& table = dbg_pts_map();
  table[token_id] = pts;
  while (table.size() > 512) {
    table.erase(table.begin());
  }
}

std::optional<std::chrono::nanoseconds> dbg_lookup_source_pts(std::uint64_t token_id) noexcept {
  std::lock_guard<std::mutex> lock(dbg_pts_mutex());
  auto& table = dbg_pts_map();
  const auto it = table.find(token_id);
  if (it == table.end()) {
    return std::nullopt;
  }
  return it->second;
}

struct PreviewSink::PendingItem {
  VideoToken token;
  FrameRef frame;
  std::shared_ptr<CallbackAwaiter> done;
  VideoResult outcome;
};

struct PreviewSink::PacerState {
  mutable std::mutex mutex;
  std::condition_variable drive_done_cv;
  std::string name;
  PreviewSink* owner = nullptr;
  std::map<TokenId, std::shared_ptr<PendingItem>> pending;
  TimerExecutor::Handle timer_handle;
  std::uint64_t timer_generation = 0;
  std::size_t active_callbacks = 0;
  bool driving = false;
  bool aborted = false;
};

PreviewSink::PreviewSink(std::string_view name, Executor& executor, IFramePresenter& presenter,
                         NowFn now, TimerExecutor* timer)
    : name_(name),
      executor_(executor),
      presenter_(presenter),
      now_(std::move(now)),
      timer_(timer),
      state_(std::make_shared<PacerState>()) {
  if (!now_) {
    now_ = [] { return std::chrono::steady_clock::now(); };
  }
  state_->name = name_;
  state_->owner = this;
}

PreviewSink::~PreviewSink() {
  abort();
  std::unique_lock<std::mutex> lock(state_->mutex);
  state_->owner = nullptr;
  state_->drive_done_cv.wait(lock, [this] { return state_->active_callbacks == 0; });
}

bool PreviewSink::late(const VideoToken& token) const {
  return token.context.deadline != kNoDeadline && now_() > token.context.deadline;
}

std::size_t PreviewSink::pending_count() const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->pending.size();
}

void PreviewSink::abort() noexcept {
  std::vector<std::shared_ptr<PendingItem>> cancelled_items;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->aborted = true;
    ++state_->timer_generation;
    state_->timer_handle.cancel();
    cancelled_items.reserve(state_->pending.size());
    for (auto& [id, item] : state_->pending) {
      cancelled_items.push_back(std::move(item));
    }
    state_->pending.clear();
  }
  for (const auto& item : cancelled_items) {
    item->outcome = VideoResult::cancelled();
    item->done->complete();
  }
}

void PreviewSink::notify_clock_changed() noexcept {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->aborted || state_->owner == nullptr) {
      return;
    }
    ++state_->timer_generation;
    state_->timer_handle.cancel();
    if (state_->pending.empty()) {
      return;
    }
  }
  schedule_drive_on_executor();
}

void PreviewSink::schedule_drive_on_executor() noexcept {
  std::weak_ptr<PacerState> weak = state_;
  dispatch_on(executor_, run_drive_on_strand([weak]() {
                if (auto state = weak.lock()) {
                  PreviewSink* owner = nullptr;
                  {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    if (state->aborted || state->owner == nullptr) {
                      return;
                    }
                    ++state->active_callbacks;
                    owner = state->owner;
                  }
                  owner->drive_paced();
                  {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    if (state->active_callbacks > 0) {
                      --state->active_callbacks;
                    }
                    if (state->active_callbacks == 0) {
                      state->drive_done_cv.notify_all();
                    }
                  }
                }
              }));
}

void PreviewSink::drive_paced() {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->aborted || state_->driving) {
      return;
    }
    state_->driving = true;
  }

  for (;;) {
    std::shared_ptr<PendingItem> front;
    bool aborted = false;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      aborted = state_->aborted;
      if (aborted || state_->pending.empty()) {
        ++state_->timer_generation;
        state_->timer_handle.cancel();
        state_->driving = false;
        return;
      }
      front = state_->pending.begin()->second;
    }

    const VideoToken& token = front->token;
    const IMediaClock* clock = token.context.clock;
    const MediaClockSnapshot snap = clock->snapshot();

    // 1. 代次失效、外部取消或主时钟已切到其他代次：立即弹出取消并释放槽位。
    if (token.cancelled() || snap.epoch != token.context.epoch) {
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->pending.erase(token.context.id);
      }
      front->outcome = VideoResult::cancelled();
      front->done->complete();
      continue;
    }

    // 2. 暂停态：保留队列中已预渲染的未来帧但不上屏，取消定时器静默等待；
    //    resume 后由 notify_clock_changed() 唤醒零延迟续播；
    //    seek/stop 会递增 epoch 并唤醒走上面分支清空释放槽位。
    if (!snap.running) {
      std::lock_guard<std::mutex> lock(state_->mutex);
      ++state_->timer_generation;
      state_->timer_handle.cancel();
      state_->driving = false;
      return;
    }

    // 3. 维护同代次单调游标；乱序晚到的更旧序号帧直接跳过，不倒回画面。
    if (!has_presented_in_epoch_ || presented_epoch_ != token.context.epoch) {
      presented_epoch_ = token.context.epoch;
      has_presented_in_epoch_ = false;
    } else if (token.context.id <= last_presented_id_) {
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->pending.erase(token.context.id);
      }
      ++skipped_;
      front->outcome = VideoResult::skipped();
      front->done->complete();
      continue;
    }

    // 4. 严重迟到：直接跳过上屏，释放槽位让流水线快进追赶主时钟。
    if (token.context.late_drop_threshold.count() > 0 &&
        (snap.playhead - token.timeline_ts) > token.context.late_drop_threshold) {
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->pending.erase(token.context.id);
      }
      ++skipped_;
      front->outcome = VideoResult::skipped();
      front->done->complete();
      continue;
    }

    // 5. 提前到达：仅对队头挂短切片异步定时器；醒来后重查主时钟以兼容漂移/变速/暂停。
    const std::chrono::nanoseconds compensation =
        std::min(present_latency_, kMaxLatencyCompensation);
    const std::chrono::nanoseconds lead = token.timeline_ts - (snap.playhead + compensation);
    if (lead > kEarlyPresentTolerance && timer_ != nullptr) {
      const double speed = snap.speed > 0.0 ? snap.speed : 1.0;
      const auto scaled_wait = std::chrono::nanoseconds{static_cast<std::int64_t>(
          static_cast<long double>(lead.count()) / speed)};
      const std::chrono::nanoseconds wait =
          std::clamp(scaled_wait, kEarlyPresentTolerance, kMaxWaitSlice);

      std::lock_guard<std::mutex> lock(state_->mutex);
      if (state_->aborted) {
        state_->driving = false;
        return;
      }
      const std::uint64_t gen = ++state_->timer_generation;
      state_->timer_handle.cancel();
      std::weak_ptr<PacerState> weak = state_;
      state_->timer_handle = timer_->schedule_after(wait, [weak, gen]() {
        if (auto state = weak.lock()) {
          PreviewSink* owner = nullptr;
          {
            std::lock_guard<std::mutex> inner(state->mutex);
            if (state->aborted || state->owner == nullptr || state->timer_generation != gen) {
              return;
            }
            ++state->active_callbacks;
            owner = state->owner;
          }
          owner->drive_paced();
          {
            std::lock_guard<std::mutex> inner(state->mutex);
            if (state->active_callbacks > 0) {
              --state->active_callbacks;
            }
            if (state->active_callbacks == 0) {
              state->drive_done_cv.notify_all();
            }
          }
        }
      });
      state_->driving = false;
      return;
    }

    // 6. 准点到达：弹出队头并同步上屏，然后唤醒对应协程释放槽位，继续评估下一帧。
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      state_->pending.erase(token.context.id);
      ++state_->timer_generation;
      state_->timer_handle.cancel();
    }

    const std::chrono::steady_clock::time_point present_started = now_();
    PhaseTimer present(metrics());
    const Status presented = presenter_.present(token, front->frame);
    present.record(WaitPhase::present, name_, token.context);
    if (trace_pts_enabled()) {
      const std::optional<std::chrono::nanoseconds> src =
          dbg_lookup_source_pts(token.context.id);
      std::fprintf(stderr,
                   "[pts] present tl=%.3fs epoch=%llu ok=%d t=%.1f ph=%.3fs src=%.3fs\n",
                   static_cast<double>(token.timeline_ts.count()) / 1e9,
                   static_cast<unsigned long long>(token.context.epoch),
                   presented.ok() ? 1 : 0, trace_ms(),
                   static_cast<double>(snap.playhead.count()) / 1e9,
                   src.has_value() ? static_cast<double>(src->count()) / 1e9 : -1.0);
    }

    if (!presented.ok()) {
      front->outcome = VideoResult::failed(ExecError::execution_failed);
    } else {
      present_latency_ =
          std::chrono::duration_cast<std::chrono::nanoseconds>(now_() - present_started);
      presented_epoch_ = token.context.epoch;
      last_presented_id_ = token.context.id;
      has_presented_in_epoch_ = true;
      ++presented_;
      front->outcome = VideoResult::success(std::move(front->frame));
    }
    front->done->complete();
  }
}

Task<VideoResult> PreviewSink::consume(const VideoToken& token, VideoResult upstream) {
  // 通过 PacerState 保活 metric_name 视图，避免 ~PreviewSink() 先返回后 run_on 尾段 UAF。
  std::shared_ptr<PacerState> state = state_;
  const std::string_view metric_name = state->name;
  return run_on<VideoResult>(
      executor_, token, metric_name, metrics(),
      [this, state = std::move(state), tok = token,
       res = std::move(upstream)]() mutable -> Task<VideoResult> {
        {
          std::lock_guard<std::mutex> lock(state->mutex);
          if (state->aborted || state->owner == nullptr) {
            co_return VideoResult::cancelled();
          }
        }
        const std::chrono::steady_clock::time_point started = now_();
        co_return co_await consume_on_executor(tok, std::move(res), started);
      });
}

Task<VideoResult> PreviewSink::consume_on_executor(
    const VideoToken& token, VideoResult upstream, std::chrono::steady_clock::time_point started) {
  if (upstream.status != ExecStatus::ok) {
    if (upstream.status == ExecStatus::skipped) {
      ++skipped_;
    }
    co_return upstream;
  }
  if (!upstream.frame.valid()) {
    co_return VideoResult::missing();
  }

  // 等上游期间被 seek 作废或超时：都不呈现。
  if (token.cancelled()) {
    co_return VideoResult::cancelled();
  }
  if (late(token)) {
    ++skipped_;
    co_return VideoResult::skipped();
  }

  // 直通模式：无主时钟或显式立即呈现（如暂停态单帧 seek 刷新）。
  if (token.context.clock == nullptr || token.context.immediate_present) {
    PhaseTimer present(metrics());
    const Status presented = presenter_.present(token, upstream.frame);
    present.record(WaitPhase::present, name_, token.context);
    if (!presented.ok()) {
      co_return VideoResult::failed(ExecError::execution_failed);
    }

    present_latency_ = std::chrono::duration_cast<std::chrono::nanoseconds>(now_() - started);
    ++presented_;
    co_return upstream;
  }

  // 流水线节律模式：入有序待呈队列，由主时钟节律唤醒消费。
  auto item = std::make_shared<PendingItem>();
  item->token = token;
  item->frame = std::move(upstream.frame);
  item->done = std::make_shared<CallbackAwaiter>(&executor_);

  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->aborted) {
      co_return VideoResult::cancelled();
    }
    const auto [it, inserted] = state_->pending.try_emplace(token.context.id, item);
    if (!inserted) {
      co_return VideoResult::failed(ExecError::invalid_state);
    }
  }

  drive_paced();
  co_await *item->done;
  co_return std::move(item->outcome);
}

}  // namespace yacut::core
