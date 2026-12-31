// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/runtime/render_plan.hpp"

#include <algorithm>
#include <cstdio>
#include <sstream>
#include <utility>

namespace yacut::core {

std::vector<ClipDecodeOp> extract_decode_targets(const RenderPlan& plan) {
  std::vector<ClipDecodeOp> targets;
  for (const RenderNode& node : plan.nodes) {
    if (const auto* dec = std::get_if<ClipDecodeOp>(&node.op)) {
      targets.push_back(*dec);
    }
  }
  return targets;
}

bool validate_render_plan(const RenderPlan& plan) noexcept {
  if (plan.nodes.empty()) {
    return plan.root == kInvalidNodeId;
  }
  if (plan.root >= plan.nodes.size()) {
    return false;
  }
  for (std::size_t i = 0; i < plan.nodes.size(); ++i) {
    const RenderNode& node = plan.nodes[i];
    if (node.id != static_cast<NodeId>(i) || node.output_count == 0) {
      return false;
    }
    for (const PortRef& in : node.inputs) {
      // 严格拓扑有序：所有上游节点下标必须严格小于当前节点，天然无环。
      if (in.node >= node.id) {
        return false;
      }
      if (in.port >= plan.nodes[in.node].output_count) {
        return false;
      }
    }
  }
  return true;
}

std::string dump_render_plan(const RenderPlan& plan) {
  std::ostringstream oss;
  char hdr[128];
  std::snprintf(hdr, sizeof(hdr), "RenderPlan(ts=%.3fs, nodes=%zu, root=%u)\n",
                static_cast<double>(plan.timeline_ts.count()) / 1e9, plan.nodes.size(), plan.root);
  oss << hdr;
  for (const RenderNode& node : plan.nodes) {
    oss << "  [" << node.id << "] ";
    std::visit(
        [&](const auto& op) {
          using T = std::decay_t<decltype(op)>;
          if constexpr (std::is_same_v<T, ClipDecodeOp>) {
            char buf[160];
            std::snprintf(buf, sizeof(buf), "ClipDecode(clip=%llu src=%llu src_ts=%.3fs overlap=%d)",
                          static_cast<unsigned long long>(op.clip_id),
                          static_cast<unsigned long long>(op.asset_id),
                          static_cast<double>(op.source_ts.count()) / 1e9,
                          op.is_overlap_transition ? 1 : 0);
            oss << buf;
          } else if constexpr (std::is_same_v<T, ImageLoadOp>) {
            oss << "ImageLoad(clip=" << op.clip_id << " asset=" << op.asset_id << ")";
          } else if constexpr (std::is_same_v<T, TextRenderOp>) {
            char buf[160];
            std::snprintf(buf, sizeof(buf),
                          "TextRender(clip=%llu local_ts=%.3fs scale=%.3g out=%u)",
                          static_cast<unsigned long long>(op.clip_id),
                          static_cast<double>(op.local_ts.count()) / 1e9, op.raster_scale,
                          static_cast<unsigned>(op.output_count));
            oss << buf;
          } else if constexpr (std::is_same_v<T, GeneratorOp>) {
            char buf[192];
            std::snprintf(
                buf, sizeof(buf),
                "Generator(clip=%llu asset=%llu progress=%.3f scale=%.3g out=%u args=%zu)",
                static_cast<unsigned long long>(op.clip_id),
                static_cast<unsigned long long>(op.asset_id),
                static_cast<double>(op.progress), op.raster_scale,
                static_cast<unsigned>(op.output_count), op.evaluated_args.size());
            oss << buf;
          } else if constexpr (std::is_same_v<T, ColorNormalizeOp>) {
            oss << "ColorNorm(clip=" << op.clip_id << " asset=" << op.asset_id;
            if (op.max_output_width > 0U && op.max_output_height > 0U) {
              oss << " max=" << op.max_output_width << "x" << op.max_output_height;
            }
            oss << ")";
          } else if constexpr (std::is_same_v<T, EffectOp>) {
            if (!op.builtin_name.empty()) {
              char buf[192];
              std::snprintf(
                  buf, sizeof(buf),
                  "Effect(builtin:%s out=%u fx=%llu lut=%llu progress=%.3f bypass=%d args=%zu)",
                  op.builtin_name.c_str(), static_cast<unsigned>(node.output_count),
                  static_cast<unsigned long long>(op.instance_id),
                  static_cast<unsigned long long>(op.lut_asset_id),
                  static_cast<double>(op.progress), op.bypass ? 1 : 0, op.evaluated_args.size());
              oss << buf;
            } else if (op.instance_id != 0 || op.package_asset_id != 0 || op.bypass) {
              char buf[160];
              std::snprintf(buf, sizeof(buf),
                            "Effect(%s out=%u fx=%llu pkg=%llu progress=%.3f bypass=%d args=%zu)",
                            op.kind.c_str(), static_cast<unsigned>(node.output_count),
                            static_cast<unsigned long long>(op.instance_id),
                            static_cast<unsigned long long>(op.package_asset_id),
                            static_cast<double>(op.progress), op.bypass ? 1 : 0,
                            op.evaluated_args.size());
              oss << buf;
            } else {
              oss << "Effect(" << op.kind << " out=" << static_cast<unsigned>(node.output_count)
                  << ")";
            }
          } else if constexpr (std::is_same_v<T, TransitionOp>) {
            char buf[160];
            if (op.instance_id != 0 || op.package_asset_id != 0 || op.bypass) {
              std::snprintf(
                  buf, sizeof(buf),
                  "Transition(%s progress=%.3f dur=%.3fs fx=%llu pkg=%llu bypass=%d args=%zu)",
                  op.mode.c_str(), static_cast<double>(op.progress), op.duration_sec,
                  static_cast<unsigned long long>(op.instance_id),
                  static_cast<unsigned long long>(op.package_asset_id), op.bypass ? 1 : 0,
                  op.evaluated_args.size());
            } else {
              std::snprintf(buf, sizeof(buf), "Transition(%s progress=%.3f)", op.mode.c_str(),
                            static_cast<double>(op.progress));
            }
            oss << buf;
          } else if constexpr (std::is_same_v<T, MaskApplyOp>) {
            oss << "MaskApply(mode=" << mask_mode_name(op.mode) << " " << op.canvas_width << "x"
                << op.canvas_height << ")";
          } else if constexpr (std::is_same_v<T, CompositorOp>) {
            oss << "Compositor(" << op.canvas_width << "x" << op.canvas_height
                << " layers=" << op.layers.size() << ")";
          }
        },
        node.op);
    if (!node.inputs.empty()) {
      oss << " <- [";
      for (std::size_t i = 0; i < node.inputs.size(); ++i) {
        if (i > 0) oss << ", ";
        oss << node.inputs[i].node << ":" << static_cast<unsigned>(node.inputs[i].port);
      }
      oss << "]";
    }
    oss << "\n";
  }
  return oss.str();
}

namespace {

std::optional<Clip> find_spec_clip(const SequenceSpec& spec, ClipId clip_id) {
  if (spec.timeline != nullptr) {
    for (const Clip& clip : spec.timeline->clips()) {
      if (clip.id == clip_id) {
        return clip;
      }
    }
  }
  for (const auto& [track_id, modifier] : spec.track_modifiers) {
    (void)track_id;
    for (const Clip& extra : modifier.transition_extra_clips) {
      if (extra.id == clip_id) {
        return extra;
      }
    }
  }
  return std::nullopt;
}

std::optional<ClipId> find_effect_owner_clip(const RenderPlan& plan, NodeId effect_node_id) {
  NodeId cur = effect_node_id;
  for (std::size_t depth = 0; depth < plan.nodes.size(); ++depth) {
    if (cur >= plan.nodes.size()) {
      return std::nullopt;
    }
    const RenderNode& node = plan.nodes[cur];
    if (std::holds_alternative<EffectOp>(node.op)) {
      if (node.inputs.empty()) {
        return std::nullopt;
      }
      cur = node.inputs[0].node;
      continue;
    }
    if (const auto* norm = std::get_if<ColorNormalizeOp>(&node.op)) {
      return norm->clip_id;
    }
    if (const auto* dec = std::get_if<ClipDecodeOp>(&node.op)) {
      return dec->clip_id;
    }
    if (const auto* img = std::get_if<ImageLoadOp>(&node.op)) {
      return img->clip_id;
    }
    if (const auto* txt = std::get_if<TextRenderOp>(&node.op)) {
      return txt->clip_id;
    }
    if (const auto* gen = std::get_if<GeneratorOp>(&node.op)) {
      return gen->clip_id;
    }
    if (const auto* comp = std::get_if<CompositorOp>(&node.op)) {
      // 穿透文本局部特效合流用的内部子 CompositorOp；调节层 CompositorOp 不穿透。
      if (comp->clear_transparent.value_or(false) && comp->canvas_width == 0U &&
          comp->canvas_height == 0U && !node.inputs.empty()) {
        cur = node.inputs[0].node;
        continue;
      }
    }
    // 例如 CompositorOp（调节层特效）：不归属单个 Clip，local_ts 等于序列 pts。
    return std::nullopt;
  }
  return std::nullopt;
}

struct GeneratorLayerOverride {
  TrackId track = 0;
  ClipId clip = 0;
  LayerSizingMode sizing_mode = LayerSizingMode::fit_canvas;
  double tex_scale = 1.0;
};

const GeneratorLayerOverride* find_generator_layer_override(
    const std::vector<GeneratorLayerOverride>& overrides, TrackId track, ClipId clip) noexcept {
  for (const GeneratorLayerOverride& item : overrides) {
    if (item.track == track && item.clip == clip) {
      return &item;
    }
  }
  return nullptr;
}

template <typename GeneratorBindingsVec>
void apply_effect_params(RenderPlan& plan, Timestamp pts, const EffectParams* effect_params,
                         const GeneratorBindingsVec& generator_bindings) {
  std::vector<GeneratorLayerOverride> gen_overrides;
  if (effect_params != nullptr && !generator_bindings.empty()) {
    gen_overrides.reserve(generator_bindings.size());
    for (const auto& binding : generator_bindings) {
      if (binding.node_id >= plan.nodes.size()) {
        continue;
      }
      auto* gen = std::get_if<GeneratorOp>(&plan.nodes[binding.node_id].op);
      if (gen == nullptr) {
        continue;
      }
      const double local_ms =
          static_cast<double>((pts - binding.clip.timeline_start).count()) / 1'000'000.0;
      LayerSizingMode eff_sizing = binding.default_sizing_mode;
      double cur_scale = 1.0;
      if (const std::optional<EvaluatedLayerParams> lp =
              effect_params->eval_layer(binding.clip.track, binding.clip.id, local_ms);
          lp.has_value()) {
        if (lp->sizing_mode.has_value()) {
          eff_sizing = *lp->sizing_mode;
        }
        cur_scale = std::max(
            1e-3, std::max(std::fabs(lp->transform.scale_x), std::fabs(lp->transform.scale_y)));
      }
      gen->sizing_mode = eff_sizing;
      gen->raster_scale =
          (eff_sizing == LayerSizingMode::native_size) ? (binding.canvas_scale * cur_scale) : 1.0;
      const double eff_tex_scale =
          (eff_sizing == LayerSizingMode::native_size) ? cur_scale : 1.0;
      if (std::optional<EvaluatedGeneratorParams> gp =
              effect_params->eval_generator(binding.clip.track, binding.clip.id, local_ms);
          gp.has_value()) {
        gen->vector_style = std::move(gp->vector_style);
        gen->evaluated_args = std::move(gp->args);
      }
      gen_overrides.push_back(
          GeneratorLayerOverride{binding.clip.track, binding.clip.id, eff_sizing, eff_tex_scale});
    }
  }

  if (effect_params == nullptr) {
    return;
  }

  auto refresh_single_layer = [&](CompositorLayerDesc& layer) {
    const double local_ms =
        static_cast<double>((pts - layer.clip_timeline_start).count()) / 1'000'000.0;
    if (const std::optional<EvaluatedLayerParams> lp =
            effect_params->eval_layer(layer.track, layer.clip, local_ms);
        lp.has_value()) {
      layer.transform = lp->transform;
      layer.opacity = lp->opacity;
      layer.crop = lp->crop;
      layer.blend_mode = lp->blend_mode;
      if (lp->sizing_mode.has_value()) {
        layer.sizing_mode = *lp->sizing_mode;
        if (layer.sizing_mode == LayerSizingMode::fit_canvas) {
          layer.tex_scale = 1.0;
        }
      }
    }
    if (const GeneratorLayerOverride* gov =
            find_generator_layer_override(gen_overrides, layer.track, layer.clip);
        gov != nullptr) {
      layer.sizing_mode = gov->sizing_mode;
      layer.tex_scale = gov->tex_scale;
    }
  };

  for (RenderNode& node : plan.nodes) {
    if (auto* comp = std::get_if<CompositorOp>(&node.op)) {
      if (comp->clear_transparent.value_or(false) && comp->canvas_width == 0U &&
          comp->canvas_height == 0U) {
        continue;
      }
      for (std::size_t li = 0; li < comp->layers.size(); ++li) {
        CompositorLayerDesc& layer = comp->layers[li];
        if (layer.is_transition_output) {
          // 若该层来自 MaskApplyOp，仅同步其混合模式（几何与不透明度已在 MaskApplyOp 画布空间完成）。
          if (li < node.inputs.size() && node.inputs[li].node < plan.nodes.size()) {
            if (const auto* mask = std::get_if<MaskApplyOp>(&plan.nodes[node.inputs[li].node].op)) {
              layer.blend_mode = mask->content_layer.blend_mode;
            }
          }
          continue;
        }
        refresh_single_layer(layer);
      }
    } else if (auto* mask = std::get_if<MaskApplyOp>(&node.op)) {
      auto refresh_mask_layer = [&](CompositorLayerDesc& layer) {
        if (layer.is_transition_output || layer.clip == 0) {
          return;
        }
        refresh_single_layer(layer);
      };
      refresh_mask_layer(mask->content_layer);
      refresh_mask_layer(mask->matte_layer);
    } else if (auto* trans = std::get_if<TransitionOp>(&node.op)) {
      for (CompositorLayerDesc& layer : trans->input_layers) {
        refresh_single_layer(layer);
      }
      if (trans->instance_id != 0) {
        if (std::optional<EvaluatedEffectParams> evaluated =
                effect_params->eval_effect(trans->instance_id, static_cast<double>(trans->progress));
            evaluated.has_value()) {
          trans->bypass = evaluated->bypass;
          trans->evaluated_args = std::move(evaluated->args);
        }
      }
    } else if (auto* fx = std::get_if<EffectOp>(&node.op)) {
      if (fx->instance_id != 0) {
        const double local_ms =
            static_cast<double>((pts - fx->clip_timeline_start).count()) / 1'000'000.0;
        if (std::optional<EvaluatedEffectParams> evaluated =
                effect_params->eval_effect(fx->instance_id, local_ms);
            evaluated.has_value()) {
          fx->bypass = evaluated->bypass;
          fx->evaluated_args = std::move(evaluated->args);
        }
      }
    }
  }
}

}  // namespace

RenderPlan CachedRenderPlanBuilder::build(const SequenceSpecSnapshot& spec, Timestamp pts,
                                          const EffectParams* effect_params) {
  if (!spec) {
    invalidate();
    return {};
  }

  const SequenceSpecSnapshot locked = cached_spec_.lock();
  const bool can_reuse = has_cache_ && !cached_has_compound_ && locked && locked == spec &&
                         spec->compound_clips.empty() && pts >= cached_plan_.valid_start &&
                         pts < cached_plan_.valid_end;
  if (can_reuse) {
    ++cache_hits_;
    RenderPlan out = cached_plan_;
    out.timeline_ts = pts;
    for (const CachedDecodeBinding& binding : decode_bindings_) {
      auto& dec = std::get<ClipDecodeOp>(out.nodes[binding.node_id].op);
      dec.source_ts = warp(binding.clip, pts);
    }
    for (const CachedTextBinding& binding : text_bindings_) {
      auto& txt = std::get<TextRenderOp>(out.nodes[binding.node_id].op);
      txt.local_ts = warp(binding.clip, pts);
    }
    for (const CachedGeneratorBinding& binding : generator_bindings_) {
      auto& gen = std::get<GeneratorOp>(out.nodes[binding.node_id].op);
      gen.local_ts = warp(binding.clip, pts);
      const Timestamp end = clip_end(binding.clip);
      if (end > binding.clip.timeline_start) {
        const double ratio =
            static_cast<double>((pts - binding.clip.timeline_start).count()) /
            static_cast<double>((end - binding.clip.timeline_start).count());
        gen.progress = static_cast<float>(std::clamp(ratio, 0.0, 1.0));
      }
    }
    for (const CachedTransitionBinding& binding : transition_bindings_) {
      auto& trans = std::get<TransitionOp>(out.nodes[binding.node_id].op);
      if (binding.end > binding.start) {
        const double ratio = static_cast<double>((pts - binding.start).count()) /
                             static_cast<double>((binding.end - binding.start).count());
        trans.progress = static_cast<float>(std::clamp(ratio, 0.0, 1.0));
      }
    }
    for (const CachedEffectBinding& binding : effect_bindings_) {
      auto& fx = std::get<EffectOp>(out.nodes[binding.node_id].op);
      if (binding.clip.has_value()) {
        fx.local_ts = warp(*binding.clip, pts);
        const Timestamp end = clip_end(*binding.clip);
        if (end > binding.clip->timeline_start) {
          const double ratio =
              static_cast<double>((pts - binding.clip->timeline_start).count()) /
              static_cast<double>((end - binding.clip->timeline_start).count());
          fx.progress = static_cast<float>(std::clamp(ratio, 0.0, 1.0));
        }
      } else {
        fx.local_ts = pts;
        if (binding.adj_end > binding.adj_start) {
          const double ratio = static_cast<double>((pts - binding.adj_start).count()) /
                               static_cast<double>((binding.adj_end - binding.adj_start).count());
          fx.progress = static_cast<float>(std::clamp(ratio, 0.0, 1.0));
        }
      }
    }
    apply_effect_params(out, pts, effect_params, generator_bindings_);
    return out;
  }

  ++cache_misses_;
  // 模板本身不烘焙每帧 EffectParams，避免后续帧参数移除或传入 nullptr 时残留旧变换。
  RenderPlan fresh = build_render_plan(*spec, pts, nullptr);
  cached_plan_ = fresh;
  cached_spec_ = spec;
  cached_has_compound_ = !spec->compound_clips.empty();
  decode_bindings_.clear();
  text_bindings_.clear();
  generator_bindings_.clear();
  transition_bindings_.clear();
  effect_bindings_.clear();

  if (spec->timeline != nullptr && !cached_has_compound_) {
    for (const RenderNode& node : fresh.nodes) {
      if (const auto* dec = std::get_if<ClipDecodeOp>(&node.op)) {
        if (std::optional<Clip> clip = find_spec_clip(*spec, dec->clip_id); clip.has_value()) {
          decode_bindings_.push_back(CachedDecodeBinding{node.id, *clip});
        }
      } else if (const auto* txt = std::get_if<TextRenderOp>(&node.op)) {
        if (std::optional<Clip> clip = find_spec_clip(*spec, txt->clip_id); clip.has_value()) {
          text_bindings_.push_back(CachedTextBinding{node.id, *clip});
        }
      } else if (const auto* gen = std::get_if<GeneratorOp>(&node.op)) {
        if (std::optional<Clip> clip = find_spec_clip(*spec, gen->clip_id); clip.has_value()) {
          const double canvas_scale =
              (gen->logical_canvas_width > 0U && gen->logical_canvas_height > 0U &&
               gen->canvas_width > 0U && gen->canvas_height > 0U)
                  ? std::min(static_cast<double>(gen->canvas_width) /
                                 static_cast<double>(gen->logical_canvas_width),
                             static_cast<double>(gen->canvas_height) /
                                 static_cast<double>(gen->logical_canvas_height))
                  : 1.0;
          LayerSizingMode def_sizing = LayerSizingMode::fit_canvas;
          if (const auto git = spec->generator_clips.find(gen->clip_id);
              git != spec->generator_clips.end()) {
            def_sizing = git->second.default_sizing_mode;
          }
          generator_bindings_.push_back(
              CachedGeneratorBinding{node.id, *clip, canvas_scale, def_sizing});
        }
      } else if (const auto* trans = std::get_if<TransitionOp>(&node.op)) {
        const TrackQuery q = spec->timeline->query_track(trans->track_id, pts);
        if (q.clips.size() >= 2) {
          const Timestamp start =
              std::max(q.clips[0].clip->timeline_start, q.clips[1].clip->timeline_start);
          const Timestamp end =
              std::min(clip_end(*q.clips[0].clip), clip_end(*q.clips[1].clip));
          transition_bindings_.push_back(CachedTransitionBinding{node.id, start, end});
        }
      } else if (const auto* fx_op = std::get_if<EffectOp>(&node.op)) {
        std::optional<Clip> owner_clip;
        if (const std::optional<ClipId> clip_id = find_effect_owner_clip(fresh, node.id);
            clip_id.has_value()) {
          owner_clip = find_spec_clip(*spec, *clip_id);
        }
        Timestamp adj_start = fx_op->clip_timeline_start;
        Timestamp adj_end = adj_start;
        if (!owner_clip.has_value() && fx_op->duration_sec > 0.0) {
          adj_end = adj_start + Timestamp{static_cast<std::int64_t>(fx_op->duration_sec * 1e9)};
        }
        effect_bindings_.push_back(CachedEffectBinding{node.id, owner_clip, adj_start, adj_end});
      }
    }
    has_cache_ = true;
  } else {
    has_cache_ = false;
  }

  apply_effect_params(fresh, pts, effect_params, generator_bindings_);
  return fresh;
}

}  // namespace yacut::core
