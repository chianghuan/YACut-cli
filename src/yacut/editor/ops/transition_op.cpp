// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yacut/editor/ops/ops.hpp"

namespace yacut::editor {
namespace {

constexpr std::size_t kMaxPassesPerEffect = 16U;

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

// 多分辨率 A/B 归一化：若输入纹理尺寸与画布不一致，经 compositor_renderer 按 aspect_fit
// 归一化到 (canvas_width, canvas_height)，确保自定义 Shader 中 v_uv ∈ [0, 1] 严格对齐画布且零畸变。
core::Task<core::Expected<core::FrameRef>> normalize_to_canvas(
    OpContext& ctx, const core::FrameRef& frame, std::uint32_t canvas_width,
    std::uint32_t canvas_height, const core::VideoToken& token) {
  const auto* tex = frame.as<hal::GpuTexture>();
  if (tex == nullptr || canvas_width == 0 || canvas_height == 0) {
    co_return core::ErrorCode::invalid_argument;
  }
  if (tex->width == canvas_width && tex->height == canvas_height) {
    co_return frame;
  }
  hal::RenderLayer layer{};
  layer.texture = frame;
  layer.transform = fit_transform_matrix(core::LayerTransform{}, tex->width, tex->height,
                                         canvas_width, canvas_height);
  layer.opacity = 1.0F;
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
  if (!rendered) {
    co_return rendered.error();
  }
  if (!rendered.value().frame.valid()) {
    co_return core::ErrorCode::render_failed;
  }
  co_return std::move(rendered.value().frame);
}

hal::SamplerFilter to_hal_filter(effect::SamplerFilter filter) noexcept {
  switch (filter) {
    case effect::SamplerFilter::nearest:
      return hal::SamplerFilter::nearest;
    case effect::SamplerFilter::linear:
    default:
      return hal::SamplerFilter::linear;
  }
}

hal::SamplerAddress to_hal_address(effect::SamplerAddress address) noexcept {
  switch (address) {
    case effect::SamplerAddress::repeat:
      return hal::SamplerAddress::repeat;
    case effect::SamplerAddress::mirrored_repeat:
      return hal::SamplerAddress::mirrored_repeat;
    case effect::SamplerAddress::clamp_to_edge:
    default:
      return hal::SamplerAddress::clamp_to_edge;
  }
}

std::optional<hal::BuiltinTextureKind> parse_builtin_texture_kind(std::string_view ref) noexcept {
  constexpr std::string_view kPrefix = "builtin:";
  if (ref.starts_with(kPrefix)) {
    ref.remove_prefix(kPrefix.size());
  }
  if (ref == "black") {
    return hal::BuiltinTextureKind::black;
  }
  if (ref == "white") {
    return hal::BuiltinTextureKind::white;
  }
  if (ref == "transparent") {
    return hal::BuiltinTextureKind::transparent;
  }
  return std::nullopt;
}

struct ResolvedPackageAssetSlot {
  std::string_view rel_path;
  effect::TextureColorMode color_mode = effect::TextureColorMode::data;
};

ResolvedPackageAssetSlot resolve_package_asset_slot(
    const effect::EffectPackage& pkg, const effect::PassTextureBinding& tb) noexcept {
  std::string_view ref = tb.resource_ref;
  constexpr std::string_view kPkgPrefix = "pkg:";
  if (ref.starts_with(kPkgPrefix)) {
    ref.remove_prefix(kPkgPrefix.size());
  }
  for (const effect::EffectTextureSlot& slot : pkg.manifest.textures) {
    if (slot.source != effect::TextureSource::package_asset) {
      continue;
    }
    if (slot.path == ref && (slot.binding == tb.binding || slot.name == tb.name)) {
      return {slot.path, slot.color_mode};
    }
  }
  for (const effect::EffectTextureSlot& slot : pkg.manifest.textures) {
    if (slot.source != effect::TextureSource::package_asset) {
      continue;
    }
    if (slot.path == ref || slot.name == ref) {
      return {slot.path, slot.color_mode};
    }
  }
  return {ref, effect::TextureColorMode::data};
}

// 执行 .yafx 自定义转场（支持 Phase 3 单 Pass 与 Phase 5 声明式 Multi-Pass）。
// 仅在 token 被取消时返回 ErrorCode::cancelled；其它错误由调用方优雅降级为 cross_dissolve。
core::Task<core::Expected<core::FrameRef>> render_custom_transition(
    OpContext& ctx, const core::TransitionOp& op, std::span<const core::EvaluatedInput> inputs,
    const core::VideoToken& token) {
  hal::ICustomShaderRenderer* custom = ctx.renderer.custom_shader_renderer();
  if (custom == nullptr) {
    std::fprintf(stderr,
                 "[transition] warning: custom_shader_renderer unavailable for asset=%llu; "
                 "falling back to cross_dissolve\n",
                 static_cast<unsigned long long>(op.package_asset_id));
    co_return core::ErrorCode::unsupported_format;
  }
  if (op.canvas_width == 0 || op.canvas_height == 0) {
    co_return core::ErrorCode::invalid_argument;
  }

  std::shared_ptr<const effect::EffectPackage> pkg =
      ctx.resolve_effect_package(op.package_asset_id);
  if (!pkg) {
    std::fprintf(stderr,
                 "[transition] warning: effect package asset=%llu not found; "
                 "falling back to cross_dissolve\n",
                 static_cast<unsigned long long>(op.package_asset_id));
    co_return core::ErrorCode::invalid_argument;
  }

  if (ctx.effect_evaluator == nullptr) {
    std::fprintf(stderr,
                 "[transition] warning: effect_evaluator is null for package='%s'; "
                 "falling back to cross_dissolve\n",
                 pkg->manifest.id.c_str());
    co_return core::ErrorCode::invalid_argument;
  }

  auto norm_a =
      co_await normalize_to_canvas(ctx, inputs[0].frame, op.canvas_width, op.canvas_height, token);
  if (!norm_a) {
    if (norm_a.error() == core::ErrorCode::cancelled || token.cancelled()) {
      co_return core::ErrorCode::cancelled;
    }
    std::fprintf(stderr,
                 "[transition] warning: failed to normalize input_a for package='%s'; "
                 "falling back to cross_dissolve\n",
                 pkg->manifest.id.c_str());
    co_return norm_a.error();
  }

  auto norm_b =
      co_await normalize_to_canvas(ctx, inputs[1].frame, op.canvas_width, op.canvas_height, token);
  if (!norm_b) {
    if (norm_b.error() == core::ErrorCode::cancelled || token.cancelled()) {
      co_return core::ErrorCode::cancelled;
    }
    std::fprintf(stderr,
                 "[transition] warning: failed to normalize input_b for package='%s'; "
                 "falling back to cross_dissolve\n",
                 pkg->manifest.id.c_str());
    co_return norm_b.error();
  }

  const effect::SystemUniforms sys{
      .progress = std::clamp(op.progress, 0.0F, 1.0F),
      .duration_sec = static_cast<float>(op.duration_sec),
      .width = static_cast<float>(op.canvas_width),
      .height = static_cast<float>(op.canvas_height),
  };

  effect::EvaluatedArgs eval_args;
  eval_args.reserve(op.evaluated_args.size());
  for (const core::NamedEvaluatedParam& param : op.evaluated_args) {
    eval_args.push_back(effect::NamedEvaluatedArg{param.name, param.value});
  }

  const hal::ColorInfo working_color = ctx.working_color();
  const bool working_is_linear = (working_color.transfer == hal::TransferFunction::linear);
  auto plan_res = ctx.effect_evaluator->evaluate(*pkg, sys, eval_args, working_is_linear);
  if (!plan_res || plan_res.value().passes.empty()) {
    std::fprintf(stderr,
                 "[transition] warning: evaluator failed or produced 0 passes for package='%s'; "
                 "falling back to cross_dissolve\n",
                 pkg->manifest.id.c_str());
    co_return plan_res ? core::ErrorCode::render_failed : plan_res.error();
  }

  const effect::EffectEvalPlan& eval_plan = plan_res.value();
  if (eval_plan.passes.size() > kMaxPassesPerEffect) {
    std::fprintf(stderr,
                 "[transition] warning: pass count %zu exceeds limit %zu for package='%s'; "
                 "falling back to cross_dissolve\n",
                 eval_plan.passes.size(), kMaxPassesPerEffect, pkg->manifest.id.c_str());
    co_return core::ErrorCode::invalid_argument;
  }

  std::unordered_map<std::string, core::FrameRef> intermediate_rts;
  core::FrameRef last_output;

  for (const effect::PassDispatch& pass : eval_plan.passes) {
    if (token.cancelled()) {
      co_return core::ErrorCode::cancelled;
    }

    const bool is_final = pass.output.empty() || pass.output == "final";
    const float clamped_scale = is_final ? 1.0F : std::clamp(pass.scale, 0.0625F, 1.0F);
    const std::uint32_t pass_w = std::max<std::uint32_t>(
        1U, static_cast<std::uint32_t>(std::lround(static_cast<double>(op.canvas_width) *
                                                   static_cast<double>(clamped_scale))));
    const std::uint32_t pass_h = std::max<std::uint32_t>(
        1U, static_cast<std::uint32_t>(std::lround(static_cast<double>(op.canvas_height) *
                                                   static_cast<double>(clamped_scale))));
    const hal::TextureDescriptor out_desc = ctx.output_descriptor(pass_w, pass_h);

    auto prog = ctx.effect_gpu_cache().get_or_load_program(*pkg, pass.shader_name, out_desc.format);
    if (!prog || prog.value() == hal::kInvalidShaderProgram) {
      std::fprintf(stderr,
                   "[transition] warning: failed to load shader '%s' for package='%s'; "
                   "falling back to cross_dissolve\n",
                   pass.shader_name.c_str(), pkg->manifest.id.c_str());
      co_return prog ? core::ErrorCode::render_failed : prog.error();
    }

    std::vector<hal::ShaderTextureBinding> hal_bindings;
    hal_bindings.reserve(pass.textures.size());
    for (const effect::PassTextureBinding& tb : pass.textures) {
      core::FrameRef tex_frame;
      switch (tb.source) {
        case effect::TextureSource::input_a:
          tex_frame = norm_a.value();
          break;
        case effect::TextureSource::input_b:
          tex_frame = norm_b.value();
          break;
        case effect::TextureSource::package_asset: {
          const ResolvedPackageAssetSlot resolved = resolve_package_asset_slot(*pkg, tb);
          auto loaded_tex = ctx.effect_gpu_cache().get_or_load_asset_texture(
              *pkg, resolved.rel_path, resolved.color_mode, working_color);
          if (!loaded_tex || !loaded_tex.value().valid()) {
            std::fprintf(stderr,
                         "[transition] warning: failed to load package asset '%s' for "
                         "package='%s'; falling back to cross_dissolve\n",
                         tb.resource_ref.c_str(), pkg->manifest.id.c_str());
            co_return loaded_tex ? core::ErrorCode::render_failed : loaded_tex.error();
          }
          tex_frame = std::move(loaded_tex.value());
          break;
        }
        case effect::TextureSource::builtin: {
          const std::optional<hal::BuiltinTextureKind> kind =
              parse_builtin_texture_kind(tb.resource_ref);
          if (!kind.has_value()) {
            std::fprintf(stderr,
                         "[transition] warning: unknown builtin texture '%s' for package='%s'; "
                         "falling back to cross_dissolve\n",
                         tb.resource_ref.c_str(), pkg->manifest.id.c_str());
            co_return core::ErrorCode::invalid_argument;
          }
          auto builtin_tex = ctx.effect_gpu_cache().get_builtin_texture(*kind);
          if (!builtin_tex || !builtin_tex.value().valid()) {
            std::fprintf(stderr,
                         "[transition] warning: failed to acquire builtin texture '%s' for "
                         "package='%s'; falling back to cross_dissolve\n",
                         tb.resource_ref.c_str(), pkg->manifest.id.c_str());
            co_return builtin_tex ? core::ErrorCode::render_failed : builtin_tex.error();
          }
          tex_frame = std::move(builtin_tex.value());
          break;
        }
        case effect::TextureSource::prev_pass: {
          if (tb.resource_ref.empty()) {
            tex_frame = last_output;
          } else if (const auto it = intermediate_rts.find(tb.resource_ref);
                     it != intermediate_rts.end()) {
            tex_frame = it->second;
          }
          if (!tex_frame.valid()) {
            std::fprintf(stderr,
                         "[transition] warning: missing intermediate RT '%s' for package='%s'; "
                         "falling back to cross_dissolve\n",
                         tb.resource_ref.c_str(), pkg->manifest.id.c_str());
            co_return core::ErrorCode::invalid_argument;
          }
          break;
        }
      }

      hal_bindings.push_back(hal::ShaderTextureBinding{
          .binding = tb.binding,
          .texture = std::move(tex_frame),
          .filter = to_hal_filter(tb.filter),
          .address = to_hal_address(tb.address),
      });
    }

    const hal::CustomShaderRequest req{
        .program = prog.value(),
        .textures =
            std::span<const hal::ShaderTextureBinding>(hal_bindings.data(), hal_bindings.size()),
        .uniform_bytes =
            std::span<const std::byte>(pass.uniform_bytes.data(), pass.uniform_bytes.size()),
        .output = out_desc,
        .output_color = working_color,
        .pts = token.timeline_ts,
        .epoch = token.context.epoch,
    };

    auto rendered = co_await custom->render(req, token);
    if (!rendered) {
      if (rendered.error() == core::ErrorCode::cancelled || token.cancelled()) {
        co_return core::ErrorCode::cancelled;
      }
      std::fprintf(stderr,
                   "[transition] warning: custom shader render failed for package='%s'; "
                   "falling back to cross_dissolve\n",
                   pkg->manifest.id.c_str());
      co_return rendered.error();
    }
    if (!rendered.value().frame.valid()) {
      std::fprintf(stderr,
                   "[transition] warning: custom shader returned invalid frame for package='%s'; "
                   "falling back to cross_dissolve\n",
                   pkg->manifest.id.c_str());
      co_return core::ErrorCode::render_failed;
    }

    last_output = std::move(rendered.value().frame);
    if (!is_final) {
      intermediate_rts.insert_or_assign(pass.output, last_output);
    }
  }

  if (!last_output.valid()) {
    co_return core::ErrorCode::render_failed;
  }
  co_return std::move(last_output);
}

}  // namespace

// TransitionOp：2/3/4 输入交叠转场，支持 bypass 硬切、.yafx 自定义 GPU 着色器与内置叠化降级。
core::Task<core::NodeOutputs> eval_transition(OpContext& ctx, const core::TransitionOp& op,
                                              std::span<const core::EvaluatedInput> inputs,
                                              const core::VideoToken& token) {
  if (inputs.empty()) {
    co_return core::NodeOutputs::missing();
  }
  if (inputs.size() == 1) {
    co_return inputs[0].status == core::ExecStatus::ok
        ? core::NodeOutputs::single(inputs[0].frame)
        : core::NodeOutputs::status_only(inputs[0].status, inputs[0].error);
  }
  if (op.bypass) {
    const core::EvaluatedInput& chosen = (op.progress < 0.5F) ? inputs[0] : inputs[1];
    const core::EvaluatedInput& alternate = (op.progress < 0.5F) ? inputs[1] : inputs[0];
    if (chosen.status == core::ExecStatus::ok && chosen.frame.valid()) {
      co_return core::NodeOutputs::single(chosen.frame);
    }
    if (is_transparent_eos(chosen.status) && alternate.status == core::ExecStatus::ok &&
        alternate.frame.valid()) {
      co_return core::NodeOutputs::single(alternate.frame);
    }
    co_return chosen.status == core::ExecStatus::ok
        ? core::NodeOutputs::missing()
        : core::NodeOutputs::status_only(chosen.status, chosen.error);
  }
  if (op.progress <= 0.0F) {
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
  if (op.package_asset_id != 0) {
    auto custom_result = co_await render_custom_transition(ctx, op, inputs, token);
    if (custom_result) {
      co_return core::NodeOutputs::single(std::move(custom_result.value()));
    }
    if (custom_result.error() == core::ErrorCode::cancelled || token.cancelled()) {
      co_return core::NodeOutputs::cancelled();
    }
  }
  co_return co_await dissolve(ctx, inputs, op.progress, op.canvas_width, op.canvas_height,
                              token);
}

}  // namespace yacut::editor
