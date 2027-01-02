// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/executor/serial_executor.hpp"

#include <exception>
#include <utility>

namespace yacut::core {

namespace {

// 只用来"被投递"的协程：初始挂起，被底层执行器 resume 时执行 drain，
// 结束时自毁（final_suspend = suspend_never），不需要外部持有句柄。
struct DrainCoroutine {
  struct promise_type {
    std::shared_ptr<detail::SerialExecutorState> state;

    DrainCoroutine get_return_object() noexcept {
      return DrainCoroutine{std::coroutine_handle<promise_type>::from_promise(*this)};
    }

    std::suspend_always initial_suspend() noexcept { return {}; }

    std::suspend_never final_suspend() noexcept { return {}; }

    void return_void() noexcept {}

    void unhandled_exception() noexcept { std::terminate(); }
  };

  std::coroutine_handle<promise_type> handle;
};

// 逐个取出并恢复，直到队列为空；期间保持 scheduled 为 true，
// 使新投递的任务合并到本轮 drain，不会并发开第二条 drain。
// 队列首次变空时若注册了 on_drain_idle，在 scheduled 置 false 前调用一次；
// 若回调期间有新任务入队，则继续排空并重置空闲标记。
void drain(detail::SerialExecutorState& state) {
  bool did_idle_flush = false;
  for (;;) {
    std::coroutine_handle<> handle;
    std::function<void()> idle_cb;
    {
      std::lock_guard<std::mutex> lock(state.mutex);
      if (!state.queue.empty()) {
        handle = state.queue.front();
        state.queue.pop_front();
        did_idle_flush = false;
      } else if (!did_idle_flush && state.on_drain_idle) {
        idle_cb = state.on_drain_idle;
        did_idle_flush = true;
      } else {
        state.scheduled = false;
        return;
      }
    }
    if (handle) {
      handle.resume();
    } else if (idle_cb) {
      idle_cb();
    }
  }
}

DrainCoroutine drain_job(std::shared_ptr<detail::SerialExecutorState> state) {
  const detail::SerialExecutorState* previous = detail::current_strand;
  detail::current_strand = state.get();
  drain(*state);
  detail::current_strand = previous;
  co_return;
}

}  // namespace

SerialExecutor::SerialExecutor(Executor& base) noexcept
    : base_(base), state_(std::make_shared<detail::SerialExecutorState>()) {}

void SerialExecutor::post(std::coroutine_handle<> handle) {
  bool needs_schedule = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->queue.push_back(handle);
    if (!state_->scheduled) {
      state_->scheduled = true;
      needs_schedule = true;
    }
  }

  if (!needs_schedule) {
    return;
  }

  DrainCoroutine job = drain_job(state_);
  base_.post(job.handle);
}

bool SerialExecutor::is_current() const {
  return detail::current_strand == state_.get();
}

void SerialExecutor::set_on_drain_idle(std::function<void()> cb) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->on_drain_idle = std::move(cb);
}

}  // namespace yacut::core
