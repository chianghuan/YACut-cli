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
#include "yacut/vector/vector_scene.hpp"

namespace yacut::editor {
namespace {

const core::CompositorLayerDesc* input_layer_at(const core::TransitionOp& op,
                                                std::size_t idx) noexcept {
  return idx < op.input_layers.size() ? &op.input_layers[idx] : nullptr;
}

bool is_identity_layer(const core::CompositorLayerDesc* desc) noexcept {
  if (desc == nullptr) {
    return true;
  }
  return desc->transform == core::LayerTransform{} && desc->crop == core::LayerCrop{} &&
         desc->opacity >= 1.0 && desc->sizing_mode == core::LayerSizingMode::fit_canvas;
}

hal::RenderLayer make_transition_render_layer(const core::FrameRef& frame,
                                              const hal::GpuTexture& tex,
                                              const core::CompositorLayerDesc* desc,
                                              std::uint32_t canvas_width,
                                              std::uint32_t canvas_height) noexcept {
  hal::RenderLayer layer{};
  layer.texture = frame;
  const core::LayerTransform xform = desc != nullptr ? desc->transform : core::LayerTransform{};
  layer.transform =
      fit_transform_matrix(xform, tex.width, tex.height, canvas_width, canvas_height);
  const float base_opacity =
      (desc != nullptr && !desc->crop.empty_area()) ? static_cast<float>(desc->opacity) : 0.0F;
  layer.opacity = std::clamp(desc != nullptr ? base_opacity : 1.0F, 0.0F, 1.0F);
  if (desc != nullptr) {
    layer.crop_rect = {
        static_cast<float>(desc->crop.left),
        static_cast<float>(desc->crop.top),
        static_cast<float>(1.0 - desc->crop.right),
        static_cast<float>(1.0 - desc->crop.bottom),
    };
  }
  layer.blend = hal::BlendMode::source_over;
  return layer;
}

bool is_transparent_eos(core::ExecStatus status) noexcept {
  return status == core::ExecStatus::end_of_stream || status == core::ExecStatus::no_material;
}

// 多分辨率与图层几何归一化：按输入片段自身 transform/crop/opacity 渲染到 (canvas_width,
// canvas_height)，确保 .yafx 着色器中 v_uv ∈ [0, 1] 严格对齐最终画布且转场前后零拉伸、零跳变。
core::Task<core::Expected<core::FrameRef>> normalize_to_canvas(
    OpContext& ctx, const core::FrameRef& frame, const core::CompositorLayerDesc* desc,
    std::uint32_t canvas_width, std::uint32_t canvas_height, const core::VideoToken& token) {
  const auto* tex = frame.as<hal::GpuTexture>();
  if (tex == nullptr || canvas_width == 0 || canvas_height == 0) {
    co_return core::ErrorCode::invalid_argument;
  }
  if (tex->width == canvas_width && tex->height == canvas_height && is_identity_layer(desc)) {
    co_return frame;
  }
  hal::RenderLayer layer =
      make_transition_render_layer(frame, *tex, desc, canvas_width, canvas_height);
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

core::Task<core::Expected<core::FrameRef>> prepare_transition_input(
    OpContext& ctx, const core::EvaluatedInput& input, const core::CompositorLayerDesc* desc,
    std::uint32_t canvas_width, std::uint32_t canvas_height, const core::VideoToken& token) {
  if (input.status == core::ExecStatus::ok && input.frame.valid()) {
    co_return co_await normalize_to_canvas(ctx, input.frame, desc, canvas_width, canvas_height,
                                           token);
  }
  if (is_transparent_eos(input.status)) {
    co_return ctx.effect_gpu_cache().get_builtin_texture(hal::BuiltinTextureKind::transparent);
  }
  co_return core::ErrorCode::invalid_argument;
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

bool matches_filename_or_stem(std::string_view rel_path, std::string_view ref) {
  const std::size_t slash = rel_path.find_last_of('/');
  const std::string_view filename =
      (slash == std::string_view::npos) ? rel_path : rel_path.substr(slash + 1U);
  if (filename == ref) {
    return true;
  }
  const std::size_t dot = filename.find_last_of('.');
  return dot != std::string_view::npos && filename.substr(0U, dot) == ref;
}

std::optional<ResolvedPackageAssetSlot> find_asset_in_slots(
    const std::vector<effect::EffectTextureSlot>& slots, std::string_view ref,
    const effect::PassTextureBinding& tb, bool exact_slot_first) noexcept {
  if (exact_slot_first) {
    for (const effect::EffectTextureSlot& slot : slots) {
      if (slot.source == effect::TextureSource::package_asset && slot.path == ref &&
          (slot.binding == tb.binding || slot.name == tb.name)) {
        return ResolvedPackageAssetSlot{slot.path, slot.color_mode};
      }
    }
  }
  for (const effect::EffectTextureSlot& slot : slots) {
    if (slot.source == effect::TextureSource::package_asset &&
        (slot.path == ref || slot.name == ref)) {
      return ResolvedPackageAssetSlot{slot.path, slot.color_mode};
    }
  }
  return std::nullopt;
}

template <typename MatcherFn>
std::optional<ResolvedPackageAssetSlot> find_asset_across_shaders_deterministic(
    const std::unordered_map<std::string, effect::EffectShaderEntry>& shaders,
    const MatcherFn& matcher) {
  const std::string* best_key = nullptr;
  std::optional<ResolvedPackageAssetSlot> best_hit;
  for (const auto& [shader_key, entry] : shaders) {
    if (!entry.textures.has_value()) {
      continue;
    }
    if (best_key != nullptr && shader_key >= *best_key) {
      continue;
    }
    if (auto hit = matcher(*entry.textures); hit.has_value()) {
      best_key = &shader_key;
      best_hit = *hit;
    }
  }
  return best_hit;
}

ResolvedPackageAssetSlot resolve_package_asset_slot(
    const effect::EffectPackage& pkg, std::string_view shader_name,
    const effect::PassTextureBinding& tb) {
  std::string_view ref = tb.resource_ref;
  constexpr std::string_view kPkgPrefix = "pkg:";
  if (ref.starts_with(kPkgPrefix)) {
    ref.remove_prefix(kPkgPrefix.size());
  }

  // 1. 优先查当前 Pass 着色器的 textures[]（同时匹配 path 与 binding/name，兼容多 Pass 私有槽位）。
  if (auto hit = find_asset_in_slots(pkg.manifest.shader_textures(shader_name), ref, tb, true);
      hit.has_value()) {
    return *hit;
  }
  // 2. 回退查顶层 manifest.textures[]。
  if (auto hit = find_asset_in_slots(pkg.manifest.textures, ref, tb, false); hit.has_value()) {
    return *hit;
  }
  // 3. 回退查其它命名着色器的 textures[]（按字典序最小 shader 名确定性选择，避免哈希桶序漂移）。
  if (auto hit = find_asset_across_shaders_deterministic(
          pkg.manifest.shaders,
          [&](const std::vector<effect::EffectTextureSlot>& slots) noexcept {
            return find_asset_in_slots(slots, ref, tb, false);
          });
      hit.has_value()) {
    return *hit;
  }
  // 4. 若 ref 为短名（如 "noise_mask"），按文件名/去扩展名回退匹配声明的 package_asset 槽位。
  auto find_by_stem = [&](const std::vector<effect::EffectTextureSlot>& slots)
      -> std::optional<ResolvedPackageAssetSlot> {
    for (const effect::EffectTextureSlot& slot : slots) {
      if (slot.source == effect::TextureSource::package_asset &&
          matches_filename_or_stem(slot.path, ref)) {
        return ResolvedPackageAssetSlot{slot.path, slot.color_mode};
      }
    }
    return std::nullopt;
  };
  if (auto hit = find_by_stem(pkg.manifest.shader_textures(shader_name)); hit.has_value()) {
    return *hit;
  }
  if (auto hit = find_by_stem(pkg.manifest.textures); hit.has_value()) {
    return *hit;
  }
  if (auto hit = find_asset_across_shaders_deterministic(pkg.manifest.shaders, find_by_stem);
      hit.has_value()) {
    return *hit;
  }

  return {ref, effect::TextureColorMode::data};
}

// 精确活性分析：判断 rt_name 在 after_pass_idx 之后、下一次被覆写前是否仍会被后续 Pass 或 exports[] 读取。
// 用于死 RT 提前释放，使 16-pass 复杂特效的峰值中间显存保持在最小活跃集，同时保护导出端口引用的 RT。
bool rt_is_live_after_pass(const std::vector<effect::PassDispatch>& passes,
                           const std::vector<effect::PortExport>& exports,
                           std::size_t after_pass_idx, std::string_view rt_name) noexcept {
  bool overwritten = false;
  for (std::size_t j = after_pass_idx + 1U; j < passes.size(); ++j) {
    for (const effect::PassTextureBinding& tb : passes[j].textures) {
      if (tb.source == effect::TextureSource::prev_pass && tb.resource_ref == rt_name) {
        return true;
      }
    }
    if (passes[j].output == rt_name) {
      overwritten = true;
      break;
    }
  }
  if (!overwritten) {
    for (const effect::PortExport& pe : exports) {
      if (pe.source_ref == rt_name) {
        return true;
      }
    }
  }
  return false;
}

core::Task<core::Expected<core::FrameRef>> execute_vector_canvas_pass(
    OpContext& ctx, const effect::PassDispatch& pass, std::uint32_t pass_w, std::uint32_t pass_h,
    const hal::ColorInfo& working_color, const core::VideoToken& token) {
  if (!pass.vector_scene) {
    co_return core::ErrorCode::invalid_argument;
  }
  const float src_w =
      pass.vector_source_width > 0.0F ? pass.vector_source_width : static_cast<float>(pass_w);
  const float src_h =
      pass.vector_source_height > 0.0F ? pass.vector_source_height : static_cast<float>(pass_h);

  if (hal::IVectorRenderer* vec = ctx.renderer.vector_renderer(); vec != nullptr) {
    const hal::VectorRenderRequest vec_req{
        .scene = pass.vector_scene,
        .source_width = src_w,
        .source_height = src_h,
        .output = ctx.output_descriptor(pass_w, pass_h),
        .output_color = working_color,
        .clear_transparent = true,
        .pts = token.timeline_ts,
        .epoch = token.context.epoch,
    };
    auto rendered = co_await vec->render(vec_req, token);
    if (!rendered) {
      co_return rendered.error();
    }
    if (!rendered.value().frame.valid()) {
      co_return core::ErrorCode::render_failed;
    }
    co_return std::move(rendered.value().frame);
  }

  // CPU 兜底路径（DesktopCpuRenderer / Mock 等无 GPU IVectorRenderer 时）。
  core::FrameBufferPool& pool = ctx.cpu_bgra_pool(pass_w, pass_h);
  core::BufferHandle handle = pool.acquire();
  auto* storage = hal::texture_storage_cast<CpuTextureStorage>(handle.data());
  if (storage == nullptr) {
    co_return core::ErrorCode::render_failed;
  }
  const bool ok = vector::VectorScene::rasterize_opaque_cpu(
      pass.vector_scene, src_w, src_h, storage->pixels.data(), pass_w, pass_h,
      static_cast<std::size_t>(pass_w) * 4U, core::PixelFormat::bgra8,
      hal::AlphaMode::premultiplied, true);
  if (!ok) {
    co_return core::ErrorCode::render_failed;
  }
  co_return core::FrameRef(std::move(handle));
}

}  // namespace

core::Task<core::Expected<std::vector<core::FrameRef>>> execute_yafx_package_multi(
    OpContext& ctx, const YafxExecRequest& request, const core::VideoToken& token) {
  const char* tag = request.log_tag != nullptr ? request.log_tag : "effect";
  const char* fallback = request.fallback_desc != nullptr ? request.fallback_desc : "pass-through";

  if (request.output_width == 0 || request.output_height == 0) {
    co_return core::ErrorCode::invalid_argument;
  }

  std::shared_ptr<const effect::EffectPackage> pkg =
      ctx.resolve_effect_package(request.package_asset_id);
  if (!pkg) {
    std::fprintf(stderr,
                 "[%s] warning: effect package asset=%llu not found; "
                 "falling back to %s\n",
                 tag, static_cast<unsigned long long>(request.package_asset_id), fallback);
    co_return core::ErrorCode::invalid_argument;
  }

  if (ctx.effect_evaluator == nullptr) {
    std::fprintf(stderr,
                 "[%s] warning: effect_evaluator is null for package='%s'; "
                 "falling back to %s\n",
                 tag, pkg->manifest.id.c_str(), fallback);
    co_return core::ErrorCode::invalid_argument;
  }

  ctx.sync_evaluator_fonts();

  const effect::SystemUniforms sys{
      .progress = std::clamp(request.progress, 0.0F, 1.0F),
      .duration_sec = static_cast<float>(request.duration_sec),
      .width = static_cast<float>(request.output_width),
      .height = static_cast<float>(request.output_height),
  };

  effect::EvaluatedArgs eval_args;
  eval_args.reserve(request.evaluated_args.size());
  for (const core::NamedEvaluatedParam& param : request.evaluated_args) {
    eval_args.push_back(effect::NamedEvaluatedArg{param.name, param.value});
  }

  const hal::ColorInfo working_color = ctx.working_color();
  const bool working_is_linear = (working_color.transfer == hal::TransferFunction::linear);
  auto plan_res = ctx.effect_evaluator->evaluate(*pkg, sys, eval_args, working_is_linear);
  if (!plan_res) {
    std::fprintf(stderr,
                 "[%s] warning: evaluator failed for package='%s'; "
                 "falling back to %s\n",
                 tag, pkg->manifest.id.c_str(), fallback);
    co_return plan_res.error();
  }

  const effect::EffectEvalPlan& eval_plan = plan_res.value();
  std::vector<effect::PortExport> effective_exports = eval_plan.exports;
  if (effective_exports.empty()) {
    effective_exports.push_back(effect::PortExport{"final", "final"});
  }
  if (eval_plan.passes.empty()) {
    bool all_passthrough = true;
    for (const effect::PortExport& pe : effective_exports) {
      if (pe.source_ref != "input_a" && pe.source_ref != "input_b") {
        all_passthrough = false;
        break;
      }
    }
    if (!all_passthrough) {
      std::fprintf(stderr,
                   "[%s] warning: evaluator produced 0 passes for package='%s'; "
                   "falling back to %s\n",
                   tag, pkg->manifest.id.c_str(), fallback);
      co_return core::ErrorCode::render_failed;
    }
  }
  if (eval_plan.passes.size() > effect::kMaxPassesPerEffect) {
    std::fprintf(stderr,
                 "[%s] warning: pass count %zu exceeds limit %zu for package='%s'; "
                 "falling back to %s\n",
                 tag, eval_plan.passes.size(), effect::kMaxPassesPerEffect,
                 pkg->manifest.id.c_str(), fallback);
    co_return core::ErrorCode::invalid_argument;
  }

  std::unordered_map<std::string, core::FrameRef> intermediate_rts;
  core::FrameRef final_rt;
  core::FrameRef last_output;

  const std::size_t pass_count = eval_plan.passes.size();
  for (std::size_t pass_idx = 0U; pass_idx < pass_count; ++pass_idx) {
    if (token.cancelled()) {
      co_return core::ErrorCode::cancelled;
    }

    const effect::PassDispatch& pass = eval_plan.passes[pass_idx];
    const bool is_final = pass.output.empty() || pass.output == "final";
    const float clamped_scale = is_final ? 1.0F : std::clamp(pass.scale, 0.0625F, 1.0F);
    const std::uint32_t pass_w = effect::scale_pass_dimension(request.output_width, clamped_scale);
    const std::uint32_t pass_h = effect::scale_pass_dimension(request.output_height, clamped_scale);

    core::FrameRef pass_output;
    if (pass.kind == effect::PassKind::vector_canvas) {
      auto rendered =
          co_await execute_vector_canvas_pass(ctx, pass, pass_w, pass_h, working_color, token);
      if (!rendered) {
        if (rendered.error() == core::ErrorCode::cancelled || token.cancelled()) {
          co_return core::ErrorCode::cancelled;
        }
        std::fprintf(stderr,
                     "[%s] warning: vector_canvas pass %zu failed for package='%s'; "
                     "falling back to %s\n",
                     tag, pass_idx + 1U, pkg->manifest.id.c_str(), fallback);
        co_return rendered.error();
      }
      pass_output = std::move(rendered.value());
    } else {
      hal::ICustomShaderRenderer* custom = ctx.renderer.custom_shader_renderer();
      if (custom == nullptr) {
        std::fprintf(stderr,
                     "[%s] warning: custom_shader_renderer unavailable for package='%s'; "
                     "falling back to %s\n",
                     tag, pkg->manifest.id.c_str(), fallback);
        co_return core::ErrorCode::unsupported_format;
      }
      const hal::TextureDescriptor out_desc = ctx.output_descriptor(pass_w, pass_h);
      auto prog =
          ctx.effect_gpu_cache().get_or_load_program(*pkg, pass.shader_name, out_desc.format);
      if (!prog || prog.value() == hal::kInvalidShaderProgram) {
        std::fprintf(stderr,
                     "[%s] warning: failed to load shader '%s' for package='%s'; "
                     "falling back to %s\n",
                     tag, pass.shader_name.c_str(), pkg->manifest.id.c_str(), fallback);
        co_return prog ? core::ErrorCode::render_failed : prog.error();
      }

      std::vector<hal::ShaderTextureBinding> hal_bindings;
      hal_bindings.reserve(pass.textures.size());
      for (const effect::PassTextureBinding& tb : pass.textures) {
        core::FrameRef tex_frame;
        switch (tb.source) {
          case effect::TextureSource::input_a:
            if (!request.input_a.valid()) {
              co_return core::ErrorCode::invalid_argument;
            }
            tex_frame = request.input_a;
            break;
          case effect::TextureSource::input_b:
            if (!request.input_b.valid()) {
              co_return core::ErrorCode::invalid_argument;
            }
            tex_frame = request.input_b;
            break;
          case effect::TextureSource::package_asset: {
            const ResolvedPackageAssetSlot resolved =
                resolve_package_asset_slot(*pkg, pass.shader_name, tb);
            auto loaded_tex = ctx.effect_gpu_cache().get_or_load_asset_texture(
                *pkg, resolved.rel_path, resolved.color_mode, working_color);
            if (!loaded_tex || !loaded_tex.value().valid()) {
              std::fprintf(stderr,
                           "[%s] warning: failed to load package asset '%s' for "
                           "package='%s'; falling back to %s\n",
                           tag, tb.resource_ref.c_str(), pkg->manifest.id.c_str(), fallback);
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
                           "[%s] warning: unknown builtin texture '%s' for package='%s'; "
                           "falling back to %s\n",
                           tag, tb.resource_ref.c_str(), pkg->manifest.id.c_str(), fallback);
              co_return core::ErrorCode::invalid_argument;
            }
            auto builtin_tex = ctx.effect_gpu_cache().get_builtin_texture(*kind);
            if (!builtin_tex || !builtin_tex.value().valid()) {
              std::fprintf(stderr,
                           "[%s] warning: failed to acquire builtin texture '%s' for "
                           "package='%s'; falling back to %s\n",
                           tag, tb.resource_ref.c_str(), pkg->manifest.id.c_str(), fallback);
              co_return builtin_tex ? core::ErrorCode::render_failed : builtin_tex.error();
            }
            tex_frame = std::move(builtin_tex.value());
            break;
          }
          case effect::TextureSource::prev_pass: {
            if (tb.resource_ref.empty()) {
              tex_frame = last_output;
            } else if (tb.resource_ref == "final") {
              tex_frame = final_rt;
            } else if (const auto it = intermediate_rts.find(tb.resource_ref);
                       it != intermediate_rts.end()) {
              tex_frame = it->second;
            }
            if (!tex_frame.valid()) {
              std::fprintf(stderr,
                           "[%s] warning: missing intermediate RT '%s' for package='%s'; "
                           "falling back to %s\n",
                           tag, tb.resource_ref.c_str(), pkg->manifest.id.c_str(), fallback);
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
                     "[%s] warning: custom shader render failed for package='%s'; "
                     "falling back to %s\n",
                     tag, pkg->manifest.id.c_str(), fallback);
        co_return rendered.error();
      }
      if (!rendered.value().frame.valid()) {
        std::fprintf(stderr,
                     "[%s] warning: custom shader returned invalid frame for package='%s'; "
                     "falling back to %s\n",
                     tag, pkg->manifest.id.c_str(), fallback);
        co_return core::ErrorCode::render_failed;
      }
      pass_output = std::move(rendered.value().frame);
    }

    last_output = pass_output;
    if (is_final) {
      final_rt = std::move(pass_output);
    } else {
      if (rt_is_live_after_pass(eval_plan.passes, effective_exports, pass_idx, pass.output)) {
        intermediate_rts.insert_or_assign(pass.output, std::move(pass_output));
      } else {
        intermediate_rts.erase(pass.output);
      }
    }
    // 立即回收不再被后续 Pass 或 exports[] 消费的死中间 RT。
    for (auto it = intermediate_rts.begin(); it != intermediate_rts.end();) {
      if (!rt_is_live_after_pass(eval_plan.passes, effective_exports, pass_idx, it->first)) {
        it = intermediate_rts.erase(it);
      } else {
        ++it;
      }
    }
  }

  std::vector<core::FrameRef> out_ports;
  out_ports.reserve(effective_exports.size());
  for (const effect::PortExport& pe : effective_exports) {
    core::FrameRef port_frame;
    if (pe.source_ref == "final") {
      port_frame = final_rt.valid() ? final_rt : last_output;
    } else if (pe.source_ref == "input_a") {
      port_frame = request.input_a;  // 0-copy 原子引用计数透传
    } else if (pe.source_ref == "input_b") {
      port_frame = request.input_b;  // 0-copy 原子引用计数透传
    } else if (const auto it = intermediate_rts.find(pe.source_ref); it != intermediate_rts.end()) {
      port_frame = it->second;
    }
    if (!port_frame.valid()) {
      std::fprintf(stderr,
                   "[%s] warning: export port '%s' resolved to invalid ref '%s' for package='%s'; "
                   "falling back to %s\n",
                   tag, pe.port_name.c_str(), pe.source_ref.c_str(), pkg->manifest.id.c_str(),
                   fallback);
      co_return core::ErrorCode::render_failed;
    }
    out_ports.push_back(std::move(port_frame));
  }

  intermediate_rts.clear();
  if (out_ports.empty()) {
    co_return core::ErrorCode::render_failed;
  }
  co_return std::move(out_ports);
}

core::Task<core::Expected<core::FrameRef>> execute_yafx_package(
    OpContext& ctx, const YafxExecRequest& request, const core::VideoToken& token) {
  auto ports = co_await execute_yafx_package_multi(ctx, request, token);
  if (!ports) {
    co_return ports.error();
  }
  if (ports.value().empty() || !ports.value()[0].valid()) {
    co_return core::ErrorCode::render_failed;
  }
  co_return std::move(ports.value()[0]);
}

// TransitionOp：绑定有效外部/已注册 .yafx 转场包时经 execute_yafx_package() 走 GPU 着色器管线；
// bypass、未绑定有效特效包、加载/执行失败或无自定义着色器后端（纯 CPU/Mock）时一律直接执行硬切兜底。
core::Task<core::NodeOutputs> eval_transition(OpContext& ctx, const core::TransitionOp& op,
                                              std::span<const core::EvaluatedInput> inputs,
                                              const core::VideoToken& token) {
  if (inputs.empty()) {
    co_return core::NodeOutputs::missing();
  }
  auto pass_through_input = [&](std::size_t idx) -> core::Task<core::NodeOutputs> {
    const core::EvaluatedInput& in = inputs[idx];
    if (in.status != core::ExecStatus::ok) {
      co_return core::NodeOutputs::status_only(in.status, in.error);
    }
    if (!in.frame.valid()) {
      co_return core::NodeOutputs::missing();
    }
    const core::CompositorLayerDesc* desc = input_layer_at(op, idx);
    if (op.canvas_width == 0U || op.canvas_height == 0U ||
        (is_identity_layer(desc) && in.frame.as<hal::GpuTexture>() == nullptr)) {
      co_return core::NodeOutputs::single(in.frame);
    }
    auto norm = co_await normalize_to_canvas(ctx, in.frame, desc, op.canvas_width, op.canvas_height,
                                             token);
    if (!norm) {
      co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
    }
    co_return core::NodeOutputs::single(std::move(norm.value()));
  };

  auto hard_cut_input = [&]() -> core::Task<core::NodeOutputs> {
    const std::size_t chosen_idx = (op.progress < 0.5F) ? 0U : 1U;
    const std::size_t alt_idx = (op.progress < 0.5F) ? 1U : 0U;
    if (inputs[chosen_idx].status == core::ExecStatus::ok && inputs[chosen_idx].frame.valid()) {
      co_return co_await pass_through_input(chosen_idx);
    }
    if (is_transparent_eos(inputs[chosen_idx].status) &&
        inputs[alt_idx].status == core::ExecStatus::ok && inputs[alt_idx].frame.valid()) {
      co_return co_await pass_through_input(alt_idx);
    }
    co_return inputs[chosen_idx].status == core::ExecStatus::ok
        ? core::NodeOutputs::missing()
        : core::NodeOutputs::status_only(inputs[chosen_idx].status, inputs[chosen_idx].error);
  };

  if (inputs.size() == 1) {
    co_return co_await pass_through_input(0);
  }
  if (op.bypass) {
    co_return co_await hard_cut_input();
  }
  if (op.progress <= 0.0F) {
    co_return co_await pass_through_input(0);
  }
  if (op.progress >= 1.0F) {
    co_return co_await pass_through_input(1);
  }
  const bool a_ok = (inputs[0].status == core::ExecStatus::ok && inputs[0].frame.valid());
  const bool b_ok = (inputs[1].status == core::ExecStatus::ok && inputs[1].frame.valid());
  const bool a_eos = is_transparent_eos(inputs[0].status);
  const bool b_eos = is_transparent_eos(inputs[1].status);
  if (a_eos && b_eos) {
    co_return core::NodeOutputs::status_only(core::ExecStatus::end_of_stream);
  }
  if ((!a_ok && !a_eos) || (!b_ok && !b_eos)) {
    co_return core::NodeOutputs::missing();
  }
  if (op.package_asset_id == 0 || ctx.renderer.custom_shader_renderer() == nullptr ||
      op.canvas_width == 0U || op.canvas_height == 0U) {
    co_return co_await hard_cut_input();
  }

  auto norm_a = co_await prepare_transition_input(ctx, inputs[0], input_layer_at(op, 0),
                                                  op.canvas_width, op.canvas_height, token);
  if (!norm_a) {
    if (norm_a.error() == core::ErrorCode::cancelled || token.cancelled()) {
      co_return core::NodeOutputs::cancelled();
    }
    co_return co_await hard_cut_input();
  }

  auto norm_b = co_await prepare_transition_input(ctx, inputs[1], input_layer_at(op, 1),
                                                  op.canvas_width, op.canvas_height, token);
  if (!norm_b) {
    if (norm_b.error() == core::ErrorCode::cancelled || token.cancelled()) {
      co_return core::NodeOutputs::cancelled();
    }
    co_return co_await hard_cut_input();
  }

  const YafxExecRequest req{
      .package_asset_id = op.package_asset_id,
      .output_width = op.canvas_width,
      .output_height = op.canvas_height,
      .progress = op.progress,
      .duration_sec = op.duration_sec,
      .evaluated_args = op.evaluated_args,
      .input_a = std::move(norm_a.value()),
      .input_b = std::move(norm_b.value()),
      .log_tag = "transition",
      .fallback_desc = "hard-cut",
  };
  auto result = co_await execute_yafx_package(ctx, req, token);
  if (result) {
    co_return core::NodeOutputs::single(std::move(result.value()));
  }
  if (result.error() == core::ErrorCode::cancelled || token.cancelled()) {
    co_return core::NodeOutputs::cancelled();
  }
  co_return co_await hard_cut_input();
}

}  // namespace yacut::editor
