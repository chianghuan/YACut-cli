// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <utility>
#include <vector>

#include "yacut/editor/ops/ops.hpp"

namespace yacut::editor {

// CompositorOp：多轨按 layer 顺序合成为最终画布，单次 GPU 多图层 source_over 完成。
core::Task<core::NodeOutputs> eval_compositor(OpContext& ctx, const core::CompositorOp& op,
                                              std::span<const core::EvaluatedInput> inputs,
                                              const core::VideoToken& token) {
  if (token.expired_for_playback()) {
    co_return core::NodeOutputs::skipped();
  }
  std::vector<hal::RenderLayer> render_layers;
  render_layers.reserve(inputs.size());
  bool all_transparent_eos = !inputs.empty();
  for (std::size_t i = 0; i < inputs.size(); ++i) {
    if (inputs[i].status != core::ExecStatus::ok || !inputs[i].frame.valid()) {
      if (inputs[i].status != core::ExecStatus::end_of_stream &&
          inputs[i].status != core::ExecStatus::no_material) {
        all_transparent_eos = false;
      }
      continue;
    }
    hal::RenderLayer layer;
    layer.texture = inputs[i].frame;
    const auto* src_tex = inputs[i].frame.as<hal::GpuTexture>();
    const std::uint32_t src_w = src_tex != nullptr ? src_tex->width : 0U;
    const std::uint32_t src_h = src_tex != nullptr ? src_tex->height : 0U;
    if (i < op.layers.size()) {
      const core::CompositorLayerDesc& desc = op.layers[i];
      if (desc.opacity <= 0.0 || desc.crop.empty_area()) {
        // 全透明或全裁空视为确定性透明输出，不触发缺帧保底，直接跳过绘制。
        continue;
      }
      layer.transform = fit_transform_matrix(desc.transform, src_w, src_h, op.canvas_width,
                                             op.canvas_height);
      layer.opacity = static_cast<float>(desc.opacity);
      layer.crop_rect = {
          static_cast<float>(desc.crop.left),
          static_cast<float>(desc.crop.top),
          static_cast<float>(1.0 - desc.crop.right),
          static_cast<float>(1.0 - desc.crop.bottom),
      };
      layer.blend = desc.blend_mode;
    } else {
      layer.transform = fit_transform_matrix(core::LayerTransform{}, src_w, src_h, op.canvas_width,
                                             op.canvas_height);
      layer.opacity = 1.0F;
      layer.blend = hal::BlendMode::source_over;
    }
    render_layers.push_back(std::move(layer));
  }
  if (render_layers.empty() && !all_transparent_eos) {
    // 存在非确定性缺帧（如 Keyframe Scrub 未命中、片头缺口、解码失败）：
    // 返回 missing 让预览保持上一帧，绝不误清屏闪黑。
    co_return core::NodeOutputs::missing();
  }
  const hal::RenderRequest req{
      .layers = std::span<const hal::RenderLayer>(render_layers.data(), render_layers.size()),
      .output = ctx.output_descriptor(op.canvas_width, op.canvas_height),
      .output_color = ctx.working_color(),
      .pts = token.timeline_ts,
      .epoch = token.context.epoch,
      .clear_transparent = ctx.runtime.clear_transparent_canvas.load(std::memory_order_acquire),
  };
  auto rendered = co_await ctx.renderer.compositor_renderer()->render(req, token);
  if (!rendered || !rendered.value().frame.valid()) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }
  co_return core::NodeOutputs::single(std::move(rendered.value().frame));
}

}  // namespace yacut::editor
