// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <utility>
#include <vector>

#include "yacut/core/coroutine/cancellation.hpp"
#include "yacut/core/coroutine/detached.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/coroutine/task.hpp"
#include "yacut/core/coroutine/when_all.hpp"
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
