// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "yacut/core/coroutine/detached.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/coroutine/task.hpp"
#include "yacut/core/executor/executor.hpp"
#include "yacut/core/executor/inline_executor.hpp"
#include "yacut/core/executor/thread_pool_executor.hpp"
#include "support/coroutine_test_support.hpp"
#include "support/test_framework.hpp"

namespace {

using yacut::core::InlineExecutor;
using yacut::core::schedule_on;
using yacut::core::Task;
using yacut::core::ThreadPoolExecutor;
using yacut::test::wait_on;

Task<std::thread::id> where_am_i(ThreadPoolExecutor& pool, bool& on_pool) {
  co_await schedule_on(pool);
  on_pool = pool.is_current();
  co_return std::this_thread::get_id();
}

Task<std::thread::id> where_am_i_inline(InlineExecutor& executor, bool& on_executor) {
  co_await schedule_on(executor);
  on_executor = executor.is_current();
  co_return std::this_thread::get_id();
}

Task<void> increment(std::atomic<int>& counter, std::mutex& mutex, std::condition_variable& cv) {
  {
    std::lock_guard<std::mutex> lock(mutex);
    counter.fetch_add(1, std::memory_order_relaxed);
  }
  cv.notify_all();
  co_return;
}

Task<void> set_flag(bool& flag) {
  flag = true;
  co_return;
}

}  // namespace

TEST(InlineExecutor, RunsOnCallingThread) {
  InlineExecutor executor;
  bool on_executor = false;

  const std::thread::id id =
      yacut::core::sync_wait(where_am_i_inline(executor, on_executor));

  EXPECT_TRUE(on_executor);
  EXPECT_TRUE(id == std::this_thread::get_id());
}

TEST(InlineExecutor, ReportsCurrentOnAnyThread) {
  const InlineExecutor executor;
  EXPECT_TRUE(executor.is_current());
}

TEST(DetachedDispatch, IsLazyUntilPosted) {
  InlineExecutor executor;
  bool flag = false;
  const std::size_t frames_before = yacut::core::detail::live_coroutine_frames();

  auto detached = set_flag(flag).to_dispatch();
  EXPECT_FALSE(flag);
  EXPECT_EQ(yacut::core::detail::live_coroutine_frames(), frames_before + 2);

  executor.post(detached.handle);
  EXPECT_TRUE(flag);
  EXPECT_EQ(yacut::core::detail::live_coroutine_frames(), frames_before);
}

TEST(ThreadPoolExecutor, RunsTaskOnWorkerThread) {
  ThreadPoolExecutor pool(2);
  bool on_pool = false;

  const std::thread::id id = wait_on(pool, where_am_i(pool, on_pool));

  EXPECT_TRUE(on_pool);
  EXPECT_TRUE(id != std::this_thread::get_id());
  EXPECT_FALSE(pool.is_current());
  EXPECT_EQ(pool.thread_count(), static_cast<std::size_t>(2));
}

TEST(ThreadPoolExecutor, RunsAllPostedCoroutines) {
  std::atomic<int> completed{0};
  std::mutex mutex;
  std::condition_variable cv;
  // pool 先析构并 join，之后才能销毁协程引用的同步对象。
  ThreadPoolExecutor pool(2);

  for (int index = 0; index < 32; ++index) {
    yacut::core::dispatch_on(pool, increment(completed, mutex, cv));
  }

  bool finished = false;
  {
    std::unique_lock<std::mutex> lock(mutex);
    finished = cv.wait_for(lock, std::chrono::seconds(5), [&completed] {
      return completed.load(std::memory_order_relaxed) == 32;
    });
  }

  EXPECT_TRUE(finished);
  EXPECT_EQ(completed.load(std::memory_order_relaxed), 32);
}
