// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <memory>
#include <utility>
#include <vector>

#include "yacut/core/coroutine/callback_awaiter.hpp"
#include "yacut/core/coroutine/cancellation.hpp"
#include "yacut/core/coroutine/detached.hpp"
#include "yacut/core/coroutine/frame_allocator.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/coroutine/task.hpp"
#include "yacut/core/coroutine/when_all.hpp"
#include "yacut/core/executor/serial_executor.hpp"
#include "yacut/core/executor/thread_pool_executor.hpp"
#include "support/test_framework.hpp"

namespace {

using yacut::core::CancellationSource;
using yacut::core::Task;
using yacut::core::when_all;

Task<int> add(int lhs, int rhs) { co_return lhs + rhs; }

Task<void> set_flag(bool& flag) {
  flag = true;
  co_return;
}

Task<int> nested_add(int lhs, int rhs) {
  int sum = co_await add(lhs, rhs);
  co_return sum * 2;
}

Task<bool> wait_for_cancel(yacut::core::CancellationToken token) {
  co_await token.when_cancelled();
  co_return token.is_cancelled();
}

Task<int> record(int value, std::vector<int>& log) {
  log.push_back(value);
  co_return value * 10;
}

Task<std::shared_ptr<int>> await_and_return(std::shared_ptr<yacut::core::CallbackAwaiter> gate,
                                            int value) {
  co_await *gate;
  co_return std::make_shared<int>(value);
}

Task<int> run_on_pool(yacut::core::Executor& pool, int value) {
  co_await yacut::core::schedule_on(pool);
  co_return value * 3;
}

}  // namespace

TEST(CoroutineTask, ReturnsValue) {
  EXPECT_EQ(yacut::core::sync_wait(add(2, 3)), 5);
}

TEST(CoroutineTask, IsLazyUntilAwaited) {
  bool flag = false;
  auto task = set_flag(flag);
  EXPECT_FALSE(flag);

  yacut::core::sync_wait(std::move(task));
  EXPECT_TRUE(flag);
}

TEST(CoroutineTask, SpawnStartsImmediately) {
  bool flag = false;
  yacut::core::spawn(set_flag(flag));
  EXPECT_TRUE(flag);
}

TEST(CoroutineTask, DestroyedWithoutAwaitNeverRuns) {
  bool flag = false;
  {
    auto task = set_flag(flag);
    (void)task;
  }
  EXPECT_FALSE(flag);
}

TEST(CoroutineTask, AwaitsNestedTask) {
  EXPECT_EQ(yacut::core::sync_wait(nested_add(4, 5)), 18);
}

TEST(CoroutineTask, CancelledTokenCompletesImmediately) {
  CancellationSource source;
  source.cancel();

  EXPECT_TRUE(yacut::core::sync_wait(wait_for_cancel(source.token())));
}

TEST(CoroutineTask, SuspendThenCancelResumesWaiter) {
  CancellationSource source;
  auto task = wait_for_cancel(source.token());
  auto handle = task.release();

  handle.resume();
  EXPECT_FALSE(handle.done());

  source.cancel();
  EXPECT_TRUE(handle.done());
  EXPECT_TRUE(handle.promise().result());

  handle.destroy();
}

TEST(CoroutineTask, WhenAllCollectsResultsInIndexOrder) {
  std::vector<int> log;
  std::vector<Task<int>> tasks;
  tasks.push_back(record(1, log));
  tasks.push_back(record(2, log));
  tasks.push_back(record(3, log));

  std::vector<int> results = yacut::core::sync_wait(when_all(std::move(tasks)));

  ASSERT_EQ(results.size(), static_cast<std::size_t>(3));
  EXPECT_EQ(results[0], 10);
  EXPECT_EQ(results[1], 20);
  EXPECT_EQ(results[2], 30);
  EXPECT_EQ(log.size(), static_cast<std::size_t>(3));
}

TEST(CoroutineTask, WhenAllWithEmptyInputCompletesImmediately) {
  std::vector<Task<int>> tasks;
  std::vector<int> results = yacut::core::sync_wait(when_all(std::move(tasks)));

  EXPECT_TRUE(results.empty());
}

TEST(CoroutineTask, WhenAllAsyncSymmetricTransferDoesNotLeakFramesOrState) {
  const std::size_t baseline = yacut::core::detail::live_coroutine_frames();

  auto gate0 = std::make_shared<yacut::core::CallbackAwaiter>();
  auto gate1 = std::make_shared<yacut::core::CallbackAwaiter>();
  auto gate2 = std::make_shared<yacut::core::CallbackAwaiter>();

  std::weak_ptr<int> weak0;
  std::weak_ptr<int> weak1;
  std::weak_ptr<int> weak2;

  {
    std::vector<Task<std::shared_ptr<int>>> tasks;
    tasks.push_back(await_and_return(gate0, 11));
    tasks.push_back(await_and_return(gate1, 22));
    tasks.push_back(await_and_return(gate2, 33));

    auto parent = when_all(std::move(tasks));
    auto handle = parent.release();
    handle.resume();
    EXPECT_FALSE(handle.done());

    // 乱序完成；最后一个子协程在无 continuation_executor 时直接对称转移恢复 parent。
    gate2->complete();
    EXPECT_FALSE(handle.done());
    gate0->complete();
    EXPECT_FALSE(handle.done());
    gate1->complete();
    EXPECT_TRUE(handle.done());

    std::vector<std::shared_ptr<int>> results = handle.promise().result();
    handle.destroy();

    ASSERT_EQ(results.size(), static_cast<std::size_t>(3));
    EXPECT_EQ(*results[0], 11);
    EXPECT_EQ(*results[1], 22);
    EXPECT_EQ(*results[2], 33);
    weak0 = results[0];
    weak1 = results[1];
    weak2 = results[2];
  }

  EXPECT_TRUE(weak0.expired());
  EXPECT_TRUE(weak1.expired());
  EXPECT_TRUE(weak2.expired());
  EXPECT_EQ(yacut::core::detail::live_coroutine_frames(), baseline);
}

TEST(CoroutineTask, WhenAllOnCrossExecutorDoesNotLeakFrames) {
  const std::size_t baseline = yacut::core::detail::live_coroutine_frames();
  {
    yacut::core::ThreadPoolExecutor pool(2, "when-all-test");
    yacut::core::SerialExecutor strand(pool);

    for (int round = 0; round < 16; ++round) {
      std::vector<Task<int>> tasks;
      tasks.push_back(run_on_pool(pool, round + 1));
      tasks.push_back(run_on_pool(pool, round + 2));
      tasks.push_back(run_on_pool(pool, round + 3));

      std::vector<int> results =
          yacut::core::sync_wait(yacut::core::when_all_on(strand, std::move(tasks)));
      ASSERT_EQ(results.size(), static_cast<std::size_t>(3));
      EXPECT_EQ(results[0], (round + 1) * 3);
      EXPECT_EQ(results[1], (round + 2) * 3);
      EXPECT_EQ(results[2], (round + 3) * 3);
    }
  }

  EXPECT_EQ(yacut::core::detail::live_coroutine_frames(), baseline);
}
