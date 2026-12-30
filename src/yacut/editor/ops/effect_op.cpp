// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <utility>
#include <vector>

#include "yacut/editor/ops/ops.hpp"

namespace yacut::editor {
namespace {

core::NodeOutputs make_effect_fallback_outputs(OpContext& ctx, const core::FrameRef& passthrough,
                                               core::PortIndex expected_outputs) {
  if (expected_outputs <= 1U) {
    return core::NodeOutputs::single(passthrough);
  }
  std::vector<core::FrameRef> ports;
  ports.reserve(expected_outputs);
  ports.push_back(passthrough);
  const core::FrameRef transparent = ctx.make_transparent_fallback_frame();
  for (core::PortIndex p = 1U; p < expected_outputs; ++p) {
    ports.push_back(transparent);
  }
  return core::NodeOutputs::multi(std::move(ports));
}

}  // namespace

core::Task<core::NodeOutputs> eval_effect(OpContext& ctx, const core::EffectOp& op,
                                          std::span<const core::EvaluatedInput> inputs,
                                          const core::VideoToken& token,
                                          core::PortIndex expected_outputs) {
  if (inputs.empty()) {
    co_return core::NodeOutputs::missing();
  }
  if (inputs[0].status != core::ExecStatus::ok || !inputs[0].frame.valid()) {
    co_return inputs[0].status == core::ExecStatus::ok
        ? core::NodeOutputs::missing()
        : core::NodeOutputs::status_only(inputs[0].status, inputs[0].error);
  }
  const core::PortIndex min_outputs = std::max<core::PortIndex>(1U, expected_outputs);
  if (op.bypass || op.package_asset_id == 0) {
    co_return make_effect_fallback_outputs(ctx, inputs[0].frame, min_outputs);
  }

  const auto* tex = inputs[0].frame.as<hal::GpuTexture>();
  if (tex == nullptr || tex->width == 0 || tex->height == 0) {
    co_return make_effect_fallback_outputs(ctx, inputs[0].frame, min_outputs);
  }

  const YafxExecRequest exec_req{
      .package_asset_id = op.package_asset_id,
      .output_width = tex->width,
      .output_height = tex->height,
      .progress = op.progress,
      .duration_sec = op.duration_sec,
      .evaluated_args = op.evaluated_args,
      .input_a = inputs[0].frame,
      .input_b = {},
      .log_tag = "effect",
      .fallback_desc = "pass-through",
  };
  auto rendered = co_await execute_yafx_package_multi(ctx, exec_req, token);
  if (rendered && !rendered.value().empty()) {
    std::vector<core::FrameRef> ports = std::move(rendered.value());
    if (ports.size() < min_outputs) {
      const core::FrameRef transparent = ctx.make_transparent_fallback_frame();
      while (ports.size() < min_outputs) {
        ports.push_back(transparent);
      }
    }
    if (ports.size() == 1U) {
      co_return core::NodeOutputs::single(std::move(ports[0]));
    }
    co_return core::NodeOutputs::multi(std::move(ports));
  }
  if (!rendered && (rendered.error() == core::ErrorCode::cancelled || token.cancelled())) {
    co_return core::NodeOutputs::cancelled();
  }
  // 渲染器不支持或特效包加载失败时平滑透传原帧（多出口补全透明兜底帧），不中断播放与导出。
  co_return make_effect_fallback_outputs(ctx, inputs[0].frame, min_outputs);
}

}  // namespace yacut::editor
