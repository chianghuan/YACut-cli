// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// run_on：协程执行治理组合子。
//
// 为管线各异步执行单元提供统一基础设施：
//   1. 切线程前第 1 道硬取消门（零开销短路）；
//   2. co_await schedule_on(executor)（已在目标执行器上时零开销直通）；
//   3. 排队醒来后第 2 道硬取消门；
//   4. PhaseTimer wall 耗时埋点（未挂载 metrics 时零时钟开销）；
//   5. co_await await_on(executor, fn())（内部异步飘线程后自动兜底拉回目标 strand）；
//   6. 出站前第 3 道硬取消门（防止旧代次结果泄露）。
//
// 适用对象：ClipDecoder、render_plan_executor、PreviewSink/ExportSink、AudioTrackDecoder、AudioMixer、AudioSink。

#include <string_view>
#include <utility>

#include "yacut/core/coroutine/task.hpp"
#include "yacut/core/executor/executor.hpp"
#include "yacut/core/trace/metrics.hpp"

namespace yacut::core {

namespace detail {

// 真正的协程体仅按值保存轻量 POD TokenContext（零 vector/堆拷贝，且协程挂起后绝不悬垂）。
template <class Result, class ContextT, class Fn>
Task<Result> run_on_impl(Executor& executor, ContextT context, std::string_view metric_name,
                         const Metrics* metrics, Fn fn) {
  if (context.cancelled()) {
    co_return Result::cancelled();
  }

  co_await schedule_on(executor);
  if (context.cancelled()) {
    co_return Result::cancelled();
  }

  PhaseTimer wall(metrics);
  Result result = co_await await_on(executor, fn());
  wall.record(WaitPhase::wall, metric_name, context);
  if (context.cancelled()) {
    co_return Result::cancelled();
  }
  co_return result;
}

}  // namespace detail

// 注意：fn 必须按值传入（不可用万能引用 Fn&&），确保调用方传入的临时 lambda
// 被移动保存在协程帧内；本函数为非协程薄转发，立即提取 token.context（或直接接受 TokenContext）
// 按值传入协程体，避免对外部 token/request 的悬垂引用或实参求值顺序陷阱。
template <class Result, class TokenT, class Fn>
Task<Result> run_on(Executor& executor, const TokenT& token, std::string_view metric_name,
                    const Metrics* metrics, Fn fn) {
  if constexpr (requires { token.context; }) {
    return detail::run_on_impl<Result>(executor, token.context, metric_name, metrics,
                                       std::move(fn));
  } else {
    return detail::run_on_impl<Result>(executor, token, metric_name, metrics, std::move(fn));
  }
}

}  // namespace yacut::core
