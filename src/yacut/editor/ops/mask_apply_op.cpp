// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <cstdint>
#include <span>
#include <utility>

#include "yacut/core/layer_geometry.hpp"
#include "yacut/editor/ops/ops.hpp"

namespace yacut::editor {
namespace {

bool is_transparent_eos_status(core::ExecStatus status) noexcept {
  return status == core::ExecStatus::no_material || status == core::ExecStatus::end_of_stream;
}

hal::MaskMode to_hal_mask_mode(core::MaskMode mode) noexcept {
  switch (mode) {
    case core::MaskMode::alpha:
      return hal::MaskMode::alpha;
    case core::MaskMode::inv_alpha:
      return hal::MaskMode::inv_alpha;
    case core::MaskMode::luma:
      return hal::MaskMode::luma;
    case core::MaskMode::inv_luma:
      return hal::MaskMode::inv_luma;
  }
  return hal::MaskMode::alpha;
}

bool is_identity_canvas_layer(const core::CompositorLayerDesc& desc) noexcept {
  if (desc.is_transition_output) {
    return true;
  }
  return desc.transform == core::LayerTransform{} && desc.crop == core::LayerCrop{} &&
         desc.opacity >= 1.0 && desc.sizing_mode == core::LayerSizingMode::fit_canvas;
}

hal::RenderLayer build_mask_render_layer(OpContext& ctx, const core::FrameRef& frame,
                                         const core::CompositorLayerDesc& desc,
                                         std::uint32_t out_w, std::uint32_t out_h,
                                         std::uint32_t logical_w,
                                         std::uint32_t logical_h) noexcept {
  hal::RenderLayer layer{};
  layer.texture = frame;
  const auto* src_tex = frame.as<hal::GpuTexture>();
  const std::uint32_t src_w = src_tex != nullptr ? src_tex->width : 0U;
  const std::uint32_t src_h = src_tex != nullptr ? src_tex->height : 0U;

  if (desc.is_transition_output) {
    layer.transform = core::fit_transform_matrix(core::LayerTransform{}, src_w, src_h, out_w, out_h);
    layer.opacity = 1.0F;
    layer.crop_rect = {0.0F, 0.0F, 1.0F, 1.0F};
    layer.blend = hal::BlendMode::source_over;
    return layer;
  }

  core::LayerGeometryOptions geom_opts;
  geom_opts.sizing_mode = desc.sizing_mode;
  geom_opts.tex_scale = desc.tex_scale;
  geom_opts.content_rect = desc.content_rect;
  if (desc.sizing_mode == core::LayerSizingMode::native_size && desc.clip != 0) {
    geom_opts.tex_scale *= ctx.find_clip_tex_scale_factor(desc.clip);
    if (geom_opts.content_rect.is_full()) {
      if (const auto cached_rect = ctx.find_text_content_rect(desc.clip); cached_rect.has_value()) {
        geom_opts.content_rect = *cached_rect;
      }
    }
  }
  if (out_w > 0U && out_h > 0U) {
    geom_opts.logical_canvas_width = logical_w;
    geom_opts.logical_canvas_height = logical_h;
  }

  layer.transform =
      core::fit_transform_matrix(desc.transform, src_w, src_h, out_w, out_h, geom_opts);
  layer.opacity = desc.crop.empty_area()
                      ? 0.0F
                      : std::clamp(static_cast<float>(desc.opacity), 0.0F, 1.0F);
  layer.crop_rect = {
      static_cast<float>(desc.crop.left),
      static_cast<float>(desc.crop.top),
      static_cast<float>(1.0 - desc.crop.right),
      static_cast<float>(1.0 - desc.crop.bottom),
  };
  layer.blend = hal::BlendMode::source_over;
  return layer;
}

core::Task<core::NodeOutputs> normalize_content_to_canvas(
    OpContext& ctx, const core::FrameRef& content_frame, const core::CompositorLayerDesc& desc,
    std::uint32_t out_w, std::uint32_t out_h, std::uint32_t logical_w, std::uint32_t logical_h,
    const core::VideoToken& token) {
  const auto* content_tex = content_frame.as<hal::GpuTexture>();
  if (content_tex == nullptr) {
    // 兼容非 GpuTexture 的抽象标记帧（如单测拓扑执行器自定义载荷）。
    co_return core::NodeOutputs::single(content_frame);
  }
  if (content_tex->width == out_w && content_tex->height == out_h &&
      is_identity_canvas_layer(desc)) {
    co_return core::NodeOutputs::single(content_frame);
  }
  hal::RenderLayer layer =
      build_mask_render_layer(ctx, content_frame, desc, out_w, out_h, logical_w, logical_h);
  const hal::RenderRequest req{
      .layers = std::span<const hal::RenderLayer>(&layer, 1),
      .output = ctx.output_descriptor(out_w, out_h),
      .output_color = ctx.working_color(),
      .pts = token.timeline_ts,
      .epoch = token.context.epoch,
      .clear_transparent = true,
  };
  auto rendered = co_await ctx.renderer.compositor_renderer()->render(req, token);
  if (!rendered) {
    if (rendered.error() == core::ErrorCode::cancelled || token.cancelled()) {
      co_return core::NodeOutputs::cancelled();
    }
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }
  if (!rendered.value().frame.valid()) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }
  co_return core::NodeOutputs::single(std::move(rendered.value().frame));
}

}  // namespace

core::Task<core::NodeOutputs> eval_mask_apply(OpContext& ctx, const core::MaskApplyOp& op,
                                              std::span<const core::EvaluatedInput> inputs,
                                              const core::VideoToken& token) {
  if (token.cancelled()) {
    co_return core::NodeOutputs::cancelled();
  }
  if (token.expired_for_playback()) {
    co_return core::NodeOutputs::skipped();
  }
  if (inputs.empty()) {
    co_return core::NodeOutputs::missing();
  }

  // 2.3 空帧 / EOS 退化规则：content 为 no_material 或 end_of_stream 时零 GPU 提交直接返回 no_material。
  if (is_transparent_eos_status(inputs[0].status)) {
    co_return core::NodeOutputs::no_material();
  }
  if (inputs[0].status != core::ExecStatus::ok || !inputs[0].frame.valid()) {
    co_return inputs[0].status == core::ExecStatus::ok
        ? core::NodeOutputs::missing()
        : core::NodeOutputs::status_only(inputs[0].status, inputs[0].error);
  }
  if (!op.content_layer.is_transition_output &&
      (op.content_layer.opacity <= 0.0 || op.content_layer.crop.empty_area())) {
    co_return core::NodeOutputs::no_material();
  }

  const auto* content_tex = inputs[0].frame.as<hal::GpuTexture>();
  std::uint32_t out_w = op.canvas_width;
  std::uint32_t out_h = op.canvas_height;
  if (out_w == 0U || out_h == 0U) {
    if (content_tex != nullptr) {
      out_w = content_tex->width;
      out_h = content_tex->height;
    }
  }
  if (out_w == 0U || out_h == 0U) {
    co_return core::NodeOutputs::no_material();
  }

  std::uint32_t logical_w = op.logical_canvas_width;
  std::uint32_t logical_h = op.logical_canvas_height;
  if (logical_w == 0U || logical_h == 0U) {
    if (const auto tsnap = ctx.runtime.text_snapshot.acquire()) {
      logical_w = tsnap->logical_canvas_width;
      logical_h = tsnap->logical_canvas_height;
    }
  }

  const bool has_matte_port = inputs.size() >= 2U;
  const bool matte_eos_or_empty =
      !has_matte_port || is_transparent_eos_status(inputs[1].status) ||
      (!op.matte_layer.is_transition_output &&
       (op.matte_layer.opacity <= 0.0 || op.matte_layer.crop.empty_area()));

  if (has_matte_port && !is_transparent_eos_status(inputs[1].status) &&
      (inputs[1].status != core::ExecStatus::ok || !inputs[1].frame.valid())) {
    co_return inputs[1].status == core::ExecStatus::ok
        ? core::NodeOutputs::missing()
        : core::NodeOutputs::status_only(inputs[1].status, inputs[1].error);
  }

  if (matte_eos_or_empty) {
    if (op.mode == core::MaskMode::alpha || op.mode == core::MaskMode::luma) {
      co_return core::NodeOutputs::no_material();
    }
    co_return co_await normalize_content_to_canvas(
        ctx, inputs[0].frame, op.content_layer, out_w, out_h, logical_w, logical_h, token);
  }

  hal::IMaskRenderer* mask_renderer = ctx.renderer.mask_renderer();
  if (mask_renderer == nullptr) {
    co_return co_await normalize_content_to_canvas(
        ctx, inputs[0].frame, op.content_layer, out_w, out_h, logical_w, logical_h, token);
  }

  const hal::MaskApplyRequest req{
      .content = build_mask_render_layer(ctx, inputs[0].frame, op.content_layer, out_w, out_h,
                                         logical_w, logical_h),
      .matte = build_mask_render_layer(ctx, inputs[1].frame, op.matte_layer, out_w, out_h,
                                       logical_w, logical_h),
      .mode = to_hal_mask_mode(op.mode),
      .output = ctx.output_descriptor(out_w, out_h),
      .output_color = ctx.working_color(),
      .pts = token.timeline_ts,
      .epoch = token.context.epoch,
  };
  auto rendered = co_await mask_renderer->render(req, token);
  if (!rendered) {
    if (rendered.error() == core::ErrorCode::cancelled || token.cancelled()) {
      co_return core::NodeOutputs::cancelled();
    }
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }
  if (!rendered.value().frame.valid()) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }
  co_return core::NodeOutputs::single(std::move(rendered.value().frame));
}

}  // namespace yacut::editor
