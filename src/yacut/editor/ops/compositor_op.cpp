// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <utility>
#include <vector>

#include "yacut/core/layer_geometry.hpp"
#include "yacut/editor/ops/ops.hpp"

namespace yacut::editor {

// CompositorOp：多轨按 layer 顺序合成为最终画布，单次 GPU 多图层 source_over 完成。
core::Task<core::NodeOutputs> eval_compositor(OpContext& ctx, const core::CompositorOp& op,
                                              std::span<const core::EvaluatedInput> inputs,
                                              const core::VideoToken& token) {
  if (token.expired_for_playback()) {
    co_return core::NodeOutputs::skipped();
  }

  std::uint32_t out_w = op.canvas_width;
  std::uint32_t out_h = op.canvas_height;
  if (out_w == 0U || out_h == 0U) {
    // 内部子 CompositorOp（Multi-Outlet 文本局部特效合流）：继承首个有效输入的原生外扩尺寸。
    for (const core::EvaluatedInput& in : inputs) {
      if (in.status == core::ExecStatus::ok && in.frame.valid()) {
        if (const auto* tex = in.frame.as<hal::GpuTexture>();
            tex != nullptr && tex->width > 0U && tex->height > 0U) {
          out_w = tex->width;
          out_h = tex->height;
          break;
        }
      }
    }
  }

  std::uint32_t logical_w = 0U;
  std::uint32_t logical_h = 0U;
  if (const auto tsnap = ctx.runtime.text_snapshot.acquire()) {
    logical_w = tsnap->logical_canvas_width;
    logical_h = tsnap->logical_canvas_height;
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
      core::LayerGeometryOptions geom_opts;
      geom_opts.sizing_mode = desc.sizing_mode;
      geom_opts.tex_scale = desc.tex_scale;
      geom_opts.content_rect = desc.content_rect;
      if (desc.sizing_mode == core::LayerSizingMode::native_size) {
        geom_opts.tex_scale *= ctx.find_clip_tex_scale_factor(desc.clip);
        if (geom_opts.content_rect.is_full()) {
          if (const auto cached_rect = ctx.find_text_content_rect(desc.clip);
              cached_rect.has_value()) {
            geom_opts.content_rect = *cached_rect;
          }
        }
      }
      if (op.canvas_width > 0U && op.canvas_height > 0U) {
        geom_opts.logical_canvas_width = logical_w;
        geom_opts.logical_canvas_height = logical_h;
      }
      layer.transform =
          core::fit_transform_matrix(desc.transform, src_w, src_h, out_w, out_h, geom_opts);
      layer.opacity = static_cast<float>(desc.opacity);
      layer.crop_rect = {
          static_cast<float>(desc.crop.left),
          static_cast<float>(desc.crop.top),
          static_cast<float>(1.0 - desc.crop.right),
          static_cast<float>(1.0 - desc.crop.bottom),
      };
      layer.blend = desc.blend_mode;
    } else {
      layer.transform =
          core::fit_transform_matrix(core::LayerTransform{}, src_w, src_h, out_w, out_h);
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
  if (out_w == 0U || out_h == 0U) {
    co_return core::NodeOutputs::no_material();
  }
  const bool clear_transparent =
      op.clear_transparent.value_or(ctx.runtime.clear_transparent_canvas.load(std::memory_order_acquire));
  const hal::RenderRequest req{
      .layers = std::span<const hal::RenderLayer>(render_layers.data(), render_layers.size()),
      .output = ctx.output_descriptor(out_w, out_h),
      .output_color = ctx.working_color(),
      .pts = token.timeline_ts,
      .epoch = token.context.epoch,
      .clear_transparent = clear_transparent,
  };
  auto rendered = co_await ctx.renderer.compositor_renderer()->render(req, token);
  if (!rendered || !rendered.value().frame.valid()) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }
  co_return core::NodeOutputs::single(std::move(rendered.value().frame));
}

}  // namespace yacut::editor
