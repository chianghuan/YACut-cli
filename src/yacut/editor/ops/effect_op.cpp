// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/ops/ops.hpp"

namespace yacut::editor {
namespace {

// 单输入直通：特效与遮罩的具体 Shader 尚未接入，保持帧原样传递以维持图结构完整。
core::Task<core::NodeOutputs> pass_through(std::span<const core::EvaluatedInput> inputs) {
  if (inputs.empty()) {
    co_return core::NodeOutputs::missing();
  }
  if (inputs[0].status == core::ExecStatus::ok) {
    co_return core::NodeOutputs::single(inputs[0].frame);
  }
  co_return core::NodeOutputs::status_only(inputs[0].status, inputs[0].error);
}

}  // namespace

core::Task<core::NodeOutputs> eval_effect(OpContext& ctx, const core::EffectOp& op,
                                          std::span<const core::EvaluatedInput> inputs,
                                          const core::VideoToken& token) {
  if (inputs.empty()) {
    co_return core::NodeOutputs::missing();
  }
  if (inputs[0].status != core::ExecStatus::ok || !inputs[0].frame.valid()) {
    co_return inputs[0].status == core::ExecStatus::ok
        ? core::NodeOutputs::missing()
        : core::NodeOutputs::status_only(inputs[0].status, inputs[0].error);
  }
  if (op.bypass || op.package_asset_id == 0) {
    co_return core::NodeOutputs::single(inputs[0].frame);
  }

  const auto* tex = inputs[0].frame.as<hal::GpuTexture>();
  if (tex == nullptr || tex->width == 0 || tex->height == 0) {
    co_return core::NodeOutputs::single(inputs[0].frame);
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
  auto rendered = co_await execute_yafx_package(ctx, exec_req, token);
  if (rendered) {
    co_return core::NodeOutputs::single(std::move(rendered.value()));
  }
  if (rendered.error() == core::ErrorCode::cancelled || token.cancelled()) {
    co_return core::NodeOutputs::cancelled();
  }
  // 渲染器不支持或特效包加载失败时平滑透传原帧，不中断播放与导出。
  co_return core::NodeOutputs::single(inputs[0].frame);
}

core::Task<core::NodeOutputs> eval_mask_apply(OpContext&, const core::MaskApplyOp&,
                                              std::span<const core::EvaluatedInput> inputs,
                                              const core::VideoToken&) {
  return pass_through(inputs);
}

}  // namespace yacut::editor
