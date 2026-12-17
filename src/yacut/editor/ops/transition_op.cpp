// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <array>
#include <utility>

#include "yacut/editor/ops/ops.hpp"

namespace yacut::editor {
namespace {

// 交叠转场的双层叠化：A 满不透明铺底，B 按 progress 淡入，全程停留在 GPU 零回读路径。
// 画布尺寸由 TransitionOp 携带（与 CompositorOp 同源），不用素材尺寸兜底。
core::Task<core::NodeOutputs> dissolve(OpContext& ctx, std::span<const core::EvaluatedInput> inputs,
                                       float progress, std::uint32_t canvas_width,
                                       std::uint32_t canvas_height,
                                       const core::VideoToken& token) {
  const auto* tex_a = inputs[0].frame.as<hal::GpuTexture>();
  const auto* tex_b = inputs[1].frame.as<hal::GpuTexture>();
  if (tex_a == nullptr || tex_b == nullptr || canvas_width == 0 || canvas_height == 0) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }
  std::array<hal::RenderLayer, 2> layers{};
  layers[0].texture = inputs[0].frame;
  layers[0].transform = fit_transform_matrix(core::LayerTransform{}, tex_a->width, tex_a->height,
                                             canvas_width, canvas_height);
  layers[0].opacity = 1.0F;
  layers[0].blend = hal::BlendMode::source_over;
  layers[1].texture = inputs[1].frame;
  layers[1].transform = fit_transform_matrix(core::LayerTransform{}, tex_b->width, tex_b->height,
                                             canvas_width, canvas_height);
  layers[1].opacity = std::clamp(progress, 0.0F, 1.0F);
  layers[1].blend = hal::BlendMode::source_over;

  const hal::RenderRequest req{
      .layers = std::span<const hal::RenderLayer>(layers.data(), layers.size()),
      .output = ctx.output_descriptor(canvas_width, canvas_height),
      .output_color = ctx.working_color(),
      .pts = token.timeline_ts,
      .epoch = token.context.epoch,
  };
  auto rendered = co_await ctx.renderer.compositor_renderer()->render(req, token);
  if (!rendered || !rendered.value().frame.valid()) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }
  co_return core::NodeOutputs::single(std::move(rendered.value().frame));
}

}  // namespace

namespace {

bool is_transparent_eos(core::ExecStatus status) noexcept {
  return status == core::ExecStatus::end_of_stream || status == core::ExecStatus::no_material;
}

core::Task<core::NodeOutputs> render_single_dissolve(OpContext& ctx, const core::FrameRef& frame,
                                                     float opacity, std::uint32_t canvas_width,
                                                     std::uint32_t canvas_height,
                                                     const core::VideoToken& token) {
  const auto* tex = frame.as<hal::GpuTexture>();
  if (tex == nullptr || canvas_width == 0 || canvas_height == 0) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }
  hal::RenderLayer layer{};
  layer.texture = frame;
  layer.transform = fit_transform_matrix(core::LayerTransform{}, tex->width, tex->height,
                                         canvas_width, canvas_height);
  layer.opacity = std::clamp(opacity, 0.0F, 1.0F);
  layer.blend = hal::BlendMode::source_over;
  const hal::RenderRequest req{
      .layers = std::span<const hal::RenderLayer>(&layer, 1),
      .output = ctx.output_descriptor(canvas_width, canvas_height),
      .output_color = ctx.working_color(),
      .pts = token.timeline_ts,
      .epoch = token.context.epoch,
      .clear_transparent = true,
  };
  auto rendered = co_await ctx.renderer.compositor_renderer()->render(req, token);
  if (!rendered || !rendered.value().frame.valid()) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }
  co_return core::NodeOutputs::single(std::move(rendered.value().frame));
}

}  // namespace

// TransitionOp：2/3/4 输入交叠转场，按 progress 在两端之间叠化。
core::Task<core::NodeOutputs> eval_transition(OpContext& ctx, const core::TransitionOp& op,
                                              std::span<const core::EvaluatedInput> inputs,
                                              const core::VideoToken& token) {
  if (inputs.empty()) {
    co_return core::NodeOutputs::missing();
  }
  if (inputs.size() == 1 || op.progress <= 0.0F) {
    co_return inputs[0].status == core::ExecStatus::ok
        ? core::NodeOutputs::single(inputs[0].frame)
        : core::NodeOutputs::status_only(inputs[0].status, inputs[0].error);
  }
  if (op.progress >= 1.0F) {
    co_return inputs[1].status == core::ExecStatus::ok
        ? core::NodeOutputs::single(inputs[1].frame)
        : core::NodeOutputs::status_only(inputs[1].status, inputs[1].error);
  }
  const bool a_ok = (inputs[0].status == core::ExecStatus::ok && inputs[0].frame.valid());
  const bool b_ok = (inputs[1].status == core::ExecStatus::ok && inputs[1].frame.valid());
  const bool a_eos = is_transparent_eos(inputs[0].status);
  const bool b_eos = is_transparent_eos(inputs[1].status);
  if (a_eos && b_eos) {
    co_return core::NodeOutputs::status_only(core::ExecStatus::end_of_stream);
  }
  if (a_ok && b_eos) {
    co_return co_await render_single_dissolve(ctx, inputs[0].frame, 1.0F - op.progress,
                                              op.canvas_width, op.canvas_height, token);
  }
  if (a_eos && b_ok) {
    co_return co_await render_single_dissolve(ctx, inputs[1].frame, op.progress,
                                              op.canvas_width, op.canvas_height, token);
  }
  if (!a_ok || !b_ok) {
    co_return core::NodeOutputs::missing();
  }
  co_return co_await dissolve(ctx, inputs, op.progress, op.canvas_width, op.canvas_height,
                              token);
}

}  // namespace yacut::editor
