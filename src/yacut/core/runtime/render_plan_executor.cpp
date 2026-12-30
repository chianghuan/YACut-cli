// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/runtime/render_plan_executor.hpp"

#include <coroutine>
#include <cstdio>
#include <mutex>
#include <utility>
#include <vector>

#include "yacut/core/coroutine/when_all.hpp"
#include "yacut/core/debug_trace.hpp"
#include "yacut/core/runtime/run_on.hpp"

namespace yacut::core {
namespace {

struct EvalWaiter {
  std::coroutine_handle<> handle{};
  Executor* executor = nullptr;
};

struct NodeEvalSlot {
  enum class State : std::uint8_t {
    idle = 0,
    in_flight,
    done,
  };

  std::mutex mutex;
  State state = State::idle;
  NodeOutputs outputs;
  std::vector<EvalWaiter> waiters;
};

struct FrameEvalContext {
  FrameEvalContext(const RenderPlan& p, const VideoToken& t, IRenderNodeEvaluator& eval,
                   const Metrics* m)
      : plan(p), token(t), evaluator(eval), metrics(m), slots(p.nodes.size()) {}

  const RenderPlan& plan;
  VideoToken token;
  IRenderNodeEvaluator& evaluator;
  const Metrics* metrics = nullptr;
  std::vector<NodeEvalSlot> slots;
};

// 等待同帧内另一个正在计算同一 NodeId 的协程完成，完成后切回 resume_executor。
class SlotWaitAwaiter {
 public:
  SlotWaitAwaiter(NodeEvalSlot& slot, Executor& resume_executor) noexcept
      : slot_(slot), resume_executor_(resume_executor) {}

  bool await_ready() const noexcept { return false; }

  bool await_suspend(std::coroutine_handle<> handle) {
    std::lock_guard<std::mutex> lock(slot_.mutex);
    if (slot_.state == NodeEvalSlot::State::done) {
      return false;
    }
    slot_.waiters.push_back(EvalWaiter{handle, &resume_executor_});
    return true;
  }

  void await_resume() const noexcept {}

 private:
  NodeEvalSlot& slot_;
  Executor& resume_executor_;
};

void finish_slot_and_wake(NodeEvalSlot& slot, NodeOutputs outputs) {
  std::vector<EvalWaiter> waiters_to_wake;
  {
    std::lock_guard<std::mutex> lock(slot.mutex);
    slot.outputs = std::move(outputs);
    slot.state = NodeEvalSlot::State::done;
    waiters_to_wake.swap(slot.waiters);
  }
  for (const EvalWaiter& w : waiters_to_wake) {
    if (w.executor != nullptr && w.handle) {
      w.executor->post(w.handle);
    }
  }
}

// RAII 守卫：若持有 in_flight 槽位的协程在正常发布前异常退出或提前销毁，
// 自动将槽位标记为 failed 并唤醒所有等待者，防止扇出协程永久挂死。
class InFlightSlotGuard {
 public:
  explicit InFlightSlotGuard(NodeEvalSlot& slot) noexcept : slot_(&slot) {}

  InFlightSlotGuard(const InFlightSlotGuard&) = delete;
  InFlightSlotGuard& operator=(const InFlightSlotGuard&) = delete;

  void commit(NodeOutputs outputs) {
    if (slot_ != nullptr) {
      NodeEvalSlot* target = std::exchange(slot_, nullptr);
      finish_slot_and_wake(*target, std::move(outputs));
    }
  }

  ~InFlightSlotGuard() {
    if (slot_ != nullptr) {
      finish_slot_and_wake(*slot_, NodeOutputs::failed(ExecError::execution_failed));
    }
  }

 private:
  NodeEvalSlot* slot_ = nullptr;
};

std::string_view op_metric_name(const RenderOp& op) noexcept try {
  return std::visit(
      [](const auto& value) -> std::string_view {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, ClipDecodeOp>) return "render.decode";
        if constexpr (std::is_same_v<T, ImageLoadOp>) return "render.image";
        if constexpr (std::is_same_v<T, TextRenderOp>) return "render.text";
        if constexpr (std::is_same_v<T, GeneratorOp>) return "render.generator";
        if constexpr (std::is_same_v<T, ColorNormalizeOp>) return "render.color";
        if constexpr (std::is_same_v<T, EffectOp>) return "render.effect";
        if constexpr (std::is_same_v<T, TransitionOp>) return "render.transition";
        if constexpr (std::is_same_v<T, MaskApplyOp>) return "render.mask";
        if constexpr (std::is_same_v<T, CompositorOp>) return "render.compose";
      },
      op);
} catch (...) {
  return "render.unknown";
}

EvaluatedInput extract_port(const NodeOutputs& outputs, PortIndex port) {
  EvaluatedInput in;
  in.status = outputs.status;
  in.error = outputs.error;
  if (outputs.status == ExecStatus::ok) {
    if (port < outputs.ports.size()) {
      in.frame = outputs.ports[port];
    } else {
      in.status = ExecStatus::failed;
      in.error = ExecError::invalid_state;
    }
  }
  return in;
}

Task<EvaluatedInput> eval_port(std::shared_ptr<FrameEvalContext> ctx, PortRef ref,
                               Executor& caller_executor) {
  if (ctx->token.cancelled()) {
    co_return EvaluatedInput{ExecStatus::cancelled, ExecError::none, {}};
  }
  if (ref.node >= ctx->plan.nodes.size()) {
    co_return EvaluatedInput{ExecStatus::failed, ExecError::invalid_state, {}};
  }

  NodeEvalSlot& slot = ctx->slots[ref.node];
  bool become_owner = false;
  {
    std::lock_guard<std::mutex> lock(slot.mutex);
    if (slot.state == NodeEvalSlot::State::done) {
      co_return extract_port(slot.outputs, ref.port);
    }
    if (slot.state == NodeEvalSlot::State::idle) {
      slot.state = NodeEvalSlot::State::in_flight;
      become_owner = true;
    }
  }

  if (!become_owner) {
    co_await SlotWaitAwaiter(slot, caller_executor);
    co_return extract_port(slot.outputs, ref.port);
  }

  InFlightSlotGuard slot_guard(slot);

  const RenderNode& node = ctx->plan.nodes[ref.node];
  Executor& target_exec = ctx->evaluator.executor_for(node);
  NodeOutputs produced = NodeOutputs::cancelled();

  if (!ctx->token.cancelled()) {
    std::vector<EvaluatedInput> inputs;
    inputs.reserve(node.inputs.size());
    if (node.inputs.size() == 1) {
      inputs.push_back(co_await await_on(
          target_exec, eval_port(ctx, node.inputs[0], target_exec)));
    } else if (node.inputs.size() > 1) {
      std::vector<Task<EvaluatedInput>> upstream_tasks;
      upstream_tasks.reserve(node.inputs.size());
      for (const PortRef& in_ref : node.inputs) {
        upstream_tasks.push_back(eval_port(ctx, in_ref, target_exec));
      }
      inputs = co_await when_all_on(target_exec, std::move(upstream_tasks));
    }

    if (ctx->token.cancelled()) {
      produced = NodeOutputs::cancelled();
    } else {
      produced = co_await run_on<NodeOutputs>(
          target_exec, ctx->token, op_metric_name(node.op), ctx->metrics,
          [ctx, node_ptr = &node, inputs_vec = std::move(inputs)]() {
            return ctx->evaluator.evaluate(*node_ptr, inputs_vec, ctx->token);
          });
    }
  }

  // 发布结果并唤醒所有挂起在本节点上的扇出等待者（无论成功/失败/取消必唤醒，杜绝挂死）。
  slot_guard.commit(std::move(produced));

  co_return extract_port(slot.outputs, ref.port);
}

}  // namespace

Task<VideoResult> execute_render_plan(const RenderPlan& plan, VideoToken token,
                                      IRenderNodeEvaluator& evaluator, Executor& caller_executor,
                                      const Metrics* metrics) {
  if (token.cancelled()) {
    co_return VideoResult::cancelled();
  }
  if (trace_pts_enabled()) {
    std::fprintf(stderr, "[pts] token tl=%.3fs epoch=%llu kind=%s t=%.1f\n",
                 static_cast<double>(token.timeline_ts.count()) / 1e9,
                 static_cast<unsigned long long>(token.context.epoch),
                 token.scrub.active ? "scrub" : "play", trace_elapsed_ms());
  }
  if (plan.empty()) {
    co_return VideoResult::no_material();
  }
  if (!validate_render_plan(plan)) {
    co_return VideoResult::failed(ExecError::invalid_state);
  }

  auto ctx = std::make_shared<FrameEvalContext>(plan, token, evaluator, metrics);
  EvaluatedInput root_out =
      co_await await_on(caller_executor, eval_port(ctx, PortRef{plan.root, 0}, caller_executor));
  if (token.cancelled()) {
    co_return VideoResult::cancelled();
  }
  switch (root_out.status) {
    case ExecStatus::ok:
      co_return VideoResult::success(std::move(root_out.frame));
    case ExecStatus::missing:
      co_return VideoResult::missing();
    case ExecStatus::no_material:
      co_return VideoResult::no_material();
    case ExecStatus::skipped:
      co_return VideoResult::skipped();
    case ExecStatus::cancelled:
      co_return VideoResult::cancelled();
    case ExecStatus::end_of_stream:
      co_return VideoResult::end_of_stream();
    case ExecStatus::end_of_file:
      co_return VideoResult::end_of_file();
    case ExecStatus::failed:
      co_return VideoResult::failed(root_out.error);
  }
  co_return VideoResult::failed(ExecError::execution_failed);
}

}  // namespace yacut::core
