// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/executor/timer_executor.hpp"

#include "thread_name.hpp"

#include <exception>
#include <utility>

namespace yacut::core {
namespace {

// 仅在回调到期未取消时创建的自毁协程，把普通回调投递到底层 Executor 执行。
struct CallbackJob {
  struct promise_type {
    CallbackJob get_return_object() noexcept {
      return CallbackJob{std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_never final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { std::terminate(); }
  };

  std::coroutine_handle<promise_type> handle;
};

CallbackJob make_callback_job(std::function<void()> callback) {
  if (callback) {
    callback();
  }
  co_return;
}

}  // namespace

TimerExecutor::TimerExecutor(Executor& base, std::string thread_name)
    : base_(base),
      mutex_(std::make_shared<std::mutex>()),
      thread_([this, name = std::move(thread_name)]() mutable { run(std::move(name)); }) {}

TimerExecutor::~TimerExecutor() {
  {
    std::lock_guard<std::mutex> lock(*mutex_);
    stopping_ = true;
  }
  cv_.notify_all();
  if (thread_.joinable()) {
    thread_.join();
  }
}

void TimerExecutor::post(std::coroutine_handle<> handle) {
  base_.post(handle);
}

bool TimerExecutor::is_current() const {
  return base_.is_current();
}

TimerExecutor::Handle TimerExecutor::post_after(std::chrono::nanoseconds delay,
                                                std::coroutine_handle<> handle) {
  if (delay < std::chrono::nanoseconds::zero()) {
    delay = std::chrono::nanoseconds::zero();
  }

  auto entry = std::make_shared<detail::TimerEntry>();
  entry->deadline = std::chrono::steady_clock::now() + delay;
  entry->handle = handle;

  {
    std::lock_guard<std::mutex> lock(*mutex_);
    if (stopping_) {
      // 已关停：立即投递，避免协程永远得不到恢复。
      base_.post(handle);
      return {};
    }
    entry->sequence = ++sequence_;
    heap_.push(detail::TimerItem{entry->deadline, entry->sequence, entry});
  }
  cv_.notify_one();

  return Handle{mutex_, std::move(entry)};
}

TimerExecutor::Handle TimerExecutor::schedule_after(std::chrono::nanoseconds delay,
                                                    std::function<void()> callback) {
  if (!callback) {
    return {};
  }
  if (delay < std::chrono::nanoseconds::zero()) {
    delay = std::chrono::nanoseconds::zero();
  }

  auto entry = std::make_shared<detail::TimerEntry>();
  entry->deadline = std::chrono::steady_clock::now() + delay;
  entry->callback = std::move(callback);

  {
    std::lock_guard<std::mutex> lock(*mutex_);
    if (stopping_) {
      return {};
    }
    entry->sequence = ++sequence_;
    heap_.push(detail::TimerItem{entry->deadline, entry->sequence, entry});
  }
  cv_.notify_one();

  return Handle{mutex_, std::move(entry)};
}

TimerExecutor::Awaiter TimerExecutor::sleep_for(std::chrono::nanoseconds delay) {
  if (delay < std::chrono::nanoseconds::zero()) {
    delay = std::chrono::nanoseconds::zero();
  }
  return Awaiter{*this, std::chrono::steady_clock::now() + delay};
}

TimerExecutor::Awaiter TimerExecutor::sleep_until(
    std::chrono::steady_clock::time_point deadline) {
  return Awaiter{*this, deadline};
}

void TimerExecutor::run(std::string thread_name) {
  detail::set_current_thread_name(thread_name);
  std::unique_lock<std::mutex> lock(*mutex_);

  for (;;) {
    if (stopping_) {
      // 关停排空：释放未取消的协程挂起句柄，避免析构时挂起协程永久泄漏；普通定时回调移出锁外析构，
      // 防止回调捕获对象的析构函数调用 Handle::cancel() 造成自死锁。
      std::vector<std::coroutine_handle<>> pending_handles;
      std::vector<std::function<void()>> dropped_callbacks;
      while (!heap_.empty()) {
        detail::TimerItem item = heap_.top();
        heap_.pop();
        if (!item.entry->cancelled && item.entry->handle) {
          pending_handles.push_back(item.entry->handle);
          item.entry->handle = {};
        }
        if (item.entry->callback) {
          dropped_callbacks.push_back(std::move(item.entry->callback));
        }
      }
      lock.unlock();
      dropped_callbacks.clear();
      for (std::coroutine_handle<> h : pending_handles) {
        base_.post(h);
      }
      return;
    }
    if (heap_.empty()) {
      cv_.wait(lock);
      continue;
    }

    const detail::TimerItem item = heap_.top();
    if (item.entry->cancelled) {
      heap_.pop();
      continue;
    }

    const auto now = std::chrono::steady_clock::now();
    if (item.deadline > now) {
      cv_.wait_until(lock, item.deadline);
      continue;
    }

    heap_.pop();
    if (item.entry->cancelled) {
      continue;
    }
    std::coroutine_handle<> handle = item.entry->handle;
    std::function<void()> callback = std::move(item.entry->callback);
    item.entry->handle = {};
    lock.unlock();
    // 只在底层执行器上恢复，保证节点状态归属不变。
    if (callback) {
      CallbackJob job = make_callback_job(std::move(callback));
      base_.post(job.handle);
    } else if (handle) {
      base_.post(handle);
    }
    lock.lock();
  }
}

}  // namespace yacut::core
