// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/runtime/render_plan.hpp"

#include <algorithm>
#include <cstdio>
#include <sstream>
#include <utility>

namespace yacut::core {
namespace {

class PlanCompiler {
 public:
  PlanCompiler(const SequenceSpec& root_spec, const EffectParams* effect_params)
      : root_spec_(root_spec), effect_params_(effect_params) {}

  RenderPlan compile(Timestamp pts) {
    plan_.timeline_ts = pts;
    compute_valid_interval(root_spec_, pts);
    const std::optional<PortRef> root = compile_sequence(root_spec_, pts);
    if (root.has_value()) {
      plan_.root = root->node;
    } else {
      plan_.root = kInvalidNodeId;
    }
    return std::move(plan_);
  }

 private:
  NodeId add_node(std::vector<PortRef> inputs, RenderOp op, PortIndex output_count = 1) {
    const NodeId id = static_cast<NodeId>(plan_.nodes.size());
    RenderNode node;
    node.id = id;
    node.inputs = std::move(inputs);
    node.output_count = output_count == 0 ? 1 : output_count;
    node.op = std::move(op);
    plan_.nodes.push_back(std::move(node));
    return id;
  }

  // 计算 pts 所在的不变拓扑区间 [valid_start, valid_end)：取所有非离线片段（含轨道额外转场素材）
  // 边界中不大于 pts 的最大值作为 valid_start，大于 pts 的最小值作为 valid_end。
  void compute_valid_interval(const SequenceSpec& spec, Timestamp pts) {
    if (spec.timeline == nullptr) {
      plan_.valid_start = Timestamp{0};
      plan_.valid_end = Timestamp{0};
      return;
    }
    Timestamp lo{0};
    Timestamp hi = Timestamp::max();
    auto consider_clip = [&](const Clip& clip) {
      if (clip.offline) {
        return;
      }
      const Timestamp start = clip.timeline_start;
      const Timestamp end = clip_end(clip);
      if (start <= pts && start > lo) {
        lo = start;
      }
      if (end <= pts && end > lo) {
        lo = end;
      }
      if (start > pts && start < hi) {
        hi = start;
      }
      if (end > pts && end < hi) {
        hi = end;
      }
    };
    for (const Clip& clip : spec.timeline->clips()) {
      consider_clip(clip);
    }
    for (const auto& [track_id, modifier] : spec.track_modifiers) {
      (void)track_id;
      for (const Clip& extra : modifier.transition_extra_clips) {
        consider_clip(extra);
      }
    }
    plan_.valid_start = lo;
    plan_.valid_end = hi;
  }

  PortRef apply_clip_effects(const SequenceSpec& spec, const Clip& clip, Timestamp pts,
                             Timestamp local_ts, PortRef current) {
    const auto it = spec.clip_effects.find(clip.id);
    if (it == spec.clip_effects.end()) {
      return current;
    }
    const Timestamp end = clip_end(clip);
    float progress = 0.0F;
    double duration_sec = 0.0;
    if (end > clip.timeline_start) {
      const auto dur_ns = (end - clip.timeline_start).count();
      duration_sec = static_cast<double>(dur_ns) / 1'000'000'000.0;
      const double ratio =
          static_cast<double>((pts - clip.timeline_start).count()) / static_cast<double>(dur_ns);
      progress = static_cast<float>(std::clamp(ratio, 0.0, 1.0));
    }
    const double local_ms =
        static_cast<double>((pts - clip.timeline_start).count()) / 1'000'000.0;

    for (const ClipEffectSpec& fx : it->second) {
      EffectOp op;
      op.kind = fx.kind;
      op.instance_id = fx.instance_id;
      op.package_asset_id = fx.package_asset_id;
      op.local_ts = local_ts;
      op.clip_timeline_start = clip.timeline_start;
      op.progress = progress;
      op.duration_sec = duration_sec;
      op.intensity = fx.intensity;
      if (effect_params_ != nullptr && op.instance_id != 0) {
        if (std::optional<EvaluatedEffectParams> evaluated =
                effect_params_->eval_effect(op.instance_id, local_ms);
            evaluated.has_value()) {
          op.bypass = evaluated->bypass;
          op.evaluated_args = std::move(evaluated->args);
        }
      }
      current = PortRef{add_node({current}, std::move(op), fx.output_count), 0};
    }
    return current;
  }

  void apply_color_norm_budget(const SequenceSpec& spec, const Clip& clip,
                               ColorNormalizeOp& norm) const noexcept {
    if (spec.canvas_width == 0U || spec.canvas_height == 0U) {
      return;
    }
    const double max_s =
        (effect_params_ != nullptr) ? effect_params_->max_abs_scale(clip.track, clip.id) : 1.0;
    // 静态分桶：<= 0.5x 落 0.5x 画布桶，<= 1.0x 落 1x 画布桶，> 1.0x 保持原尺寸桶（0=不限）。
    if (max_s > 1.0 + 1e-6) {
      norm.max_output_width = 0U;
      norm.max_output_height = 0U;
    } else if (max_s <= 0.5 + 1e-6) {
      norm.max_output_width = std::max(2U, (spec.canvas_width + 1U) / 2U);
      norm.max_output_height = std::max(2U, (spec.canvas_height + 1U) / 2U);
    } else {
      norm.max_output_width = spec.canvas_width;
      norm.max_output_height = spec.canvas_height;
    }
  }

  std::optional<PortRef> compile_clip(const SequenceSpec& spec, const Clip& clip, Timestamp pts,
                                      bool in_overlap) {
    const Timestamp local_ts = warp(clip, pts);
    std::optional<PortRef> current;

    if (const auto comp_it = spec.compound_clips.find(clip.id);
        comp_it != spec.compound_clips.end() && comp_it->second != nullptr) {
      current = compile_sequence(*comp_it->second, local_ts);
      if (!current.has_value()) {
        return std::nullopt;
      }
    } else if (clip.is_image) {
      ImageLoadOp load;
      load.clip_id = clip.id;
      load.track_id = clip.track;
      load.asset_id = clip.asset_id;
      load.layer = clip.layer;
      const NodeId img_node = add_node({}, std::move(load), 1);
      ColorNormalizeOp norm;
      norm.clip_id = clip.id;
      norm.asset_id = clip.asset_id;
      apply_color_norm_budget(spec, clip, norm);
      current = PortRef{add_node({PortRef{img_node, 0}}, std::move(norm), 1), 0};
    } else {
      ClipDecodeOp dec;
      dec.clip_id = clip.id;
      dec.track_id = clip.track;
      dec.asset_id = clip.asset_id;
      dec.layer = clip.layer;
      dec.source_ts = local_ts;
      dec.source_in = clip.source_in;
      dec.source_out = clip.source_out;
      dec.speed = clip.speed;
      dec.reversed = clip.reversed;
      dec.is_overlap_transition = in_overlap;
      dec.overflow_policy = clip.overflow_policy;
      const NodeId dec_node = add_node({}, std::move(dec), 1);
      ColorNormalizeOp norm;
      norm.clip_id = clip.id;
      norm.asset_id = clip.asset_id;
      apply_color_norm_budget(spec, clip, norm);
      current = PortRef{add_node({PortRef{dec_node, 0}}, std::move(norm), 1), 0};
    }

    return apply_clip_effects(spec, clip, pts, local_ts, *current);
  }

  struct TrackCompiled {
    PortRef output;
    ClipId primary_clip = 0;
    std::uint32_t layer = 0;
    Timestamp clip_timeline_start{0};
  };

  struct TrackMemoKey {
    const SequenceSpec* spec = nullptr;
    TrackId track = 0;
    std::int64_t pts_ns = 0;
    bool operator==(const TrackMemoKey& other) const noexcept = default;
  };

  struct TrackMemoHash {
    std::size_t operator()(const TrackMemoKey& k) const noexcept {
      std::size_t h = std::hash<const void*>{}(k.spec);
      h ^= std::hash<TrackId>{}(k.track) + 0x9e3779b9U + (h << 6U) + (h >> 2U);
      h ^= std::hash<std::int64_t>{}(k.pts_ns) + 0x9e3779b9U + (h << 6U) + (h >> 2U);
      return h;
    }
  };

  std::optional<TrackCompiled> compile_track(const SequenceSpec& spec, TrackId track,
                                             Timestamp pts) {
    const TrackMemoKey memo_key{&spec, track, pts.count()};
    if (const auto found = track_memo_.find(memo_key); found != track_memo_.end()) {
      return found->second;
    }
    if (spec.timeline == nullptr) {
      return std::nullopt;
    }
    const TrackQuery query = spec.timeline->query_track(track, pts);
    if (query.clips.empty()) {
      return std::nullopt;
    }

    const TrackModifierSpec* modifier = nullptr;
    if (const auto mod_it = spec.track_modifiers.find(track); mod_it != spec.track_modifiers.end()) {
      modifier = &mod_it->second;
    }

    if (query.clips.size() == 1) {
      const Clip& clip = *query.clips[0].clip;
      const std::optional<PortRef> out = compile_clip(spec, clip, pts, /*in_overlap=*/false);
      if (!out.has_value()) {
        return std::nullopt;
      }
      const TrackCompiled compiled{*out, clip.id, clip.layer, clip.timeline_start};
      track_memo_.emplace(memo_key, compiled);
      return compiled;
    }

    // 计算交叠区匹配与顺序：若两片段 timeline_start 相同（如满时长 ripple 或 alignment==1.0
    // 满前置 handle），Timeline 按 ClipId 升序打破平局；若 from_clip 的持久 ID 大于 to_clip，
    // 需按绑定反转 (first, second) 与前两路输入节点，确保 A/B 顺序与 .yafx 绑定绝不倒置。
    const Clip* first = query.clips.front().clip;
    const Clip* second = query.clips[1].clip;
    bool swapped_pair = false;

    const TransitionBindingSpec* matched = nullptr;
    if (modifier != nullptr) {
      for (const TransitionBindingSpec& binding : modifier->transitions) {
        if (binding.from_clip == first->id && binding.to_clip == second->id) {
          matched = &binding;
          break;
        }
      }
      if (matched == nullptr && first->timeline_start == second->timeline_start) {
        for (const TransitionBindingSpec& binding : modifier->transitions) {
          if (binding.from_clip == second->id && binding.to_clip == first->id) {
            matched = &binding;
            std::swap(first, second);
            swapped_pair = true;
            break;
          }
        }
      }
    }

    // 多片段交叠转场（2 / 3 / 4 输入）：每个参与片段各自完成解码与 ColorNormalize + 滤镜，
    // 若轨道声明了额外的转场素材（如 Matte 灰度遮罩 / 前景闪白），一并作为额外输入接入。
    std::vector<PortRef> transition_inputs;
    transition_inputs.reserve(query.clips.size() +
                              (modifier != nullptr ? modifier->transition_extra_clips.size() : 0U));
    for (std::size_t idx = 0; idx < query.clips.size(); ++idx) {
      const std::size_t src_idx = (swapped_pair && idx < 2U) ? (1U - idx) : idx;
      const std::optional<PortRef> compiled_clip =
          compile_clip(spec, *query.clips[src_idx].clip, pts, /*in_overlap=*/true);
      if (compiled_clip.has_value()) {
        transition_inputs.push_back(*compiled_clip);
      }
    }
    if (modifier != nullptr) {
      for (const Clip& extra : modifier->transition_extra_clips) {
        if (!extra.offline && pts >= extra.timeline_start && pts < clip_end(extra)) {
          const std::optional<PortRef> compiled_extra =
              compile_clip(spec, extra, pts, /*in_overlap=*/true);
          if (compiled_extra.has_value()) {
            transition_inputs.push_back(*compiled_extra);
          }
        }
      }
    }
    if (transition_inputs.empty()) {
      return std::nullopt;
    }

    const Timestamp overlap_start = std::max(first->timeline_start, second->timeline_start);
    const Timestamp overlap_end = std::min(clip_end(*first), clip_end(*second));
    float progress = 0.0F;
    double duration_sec = 0.0;
    if (overlap_end > overlap_start) {
      const auto overlap_ns = (overlap_end - overlap_start).count();
      duration_sec = static_cast<double>(overlap_ns) / 1'000'000'000.0;
      const double ratio =
          static_cast<double>((pts - overlap_start).count()) / static_cast<double>(overlap_ns);
      progress = static_cast<float>(std::clamp(ratio, 0.0, 1.0));
    }

    TransitionOp trans;
    if (matched != nullptr) {
      trans.instance_id = matched->instance_id;
      trans.package_asset_id = matched->package_asset_id;
      if (!matched->mode.empty()) {
        trans.mode = matched->mode;
      } else if (!modifier->transition_mode.empty()) {
        trans.mode = modifier->transition_mode;
      } else {
        trans.mode = "cross_dissolve";
      }
    } else {
      trans.mode = (modifier != nullptr && !modifier->transition_mode.empty())
                       ? modifier->transition_mode
                       : std::string("cross_dissolve");
    }
    trans.progress = progress;
    trans.track_id = track;
    trans.canvas_width = spec.canvas_width;
    trans.canvas_height = spec.canvas_height;
    trans.duration_sec = duration_sec;
    if (effect_params_ != nullptr && trans.instance_id != 0) {
      if (std::optional<EvaluatedEffectParams> evaluated =
              effect_params_->eval_effect(trans.instance_id, static_cast<double>(trans.progress));
          evaluated.has_value()) {
        trans.bypass = evaluated->bypass;
        trans.evaluated_args = std::move(evaluated->args);
      }
    }
    const NodeId trans_node = add_node(std::move(transition_inputs), std::move(trans), 1);
    const TrackCompiled compiled{PortRef{trans_node, 0}, second->id, second->layer,
                                 second->timeline_start};
    track_memo_.emplace(memo_key, compiled);
    return compiled;
  }

  struct PendingLayer {
    PortRef input;
    CompositorLayerDesc desc;
  };

  PortRef flush_compositor(const SequenceSpec& spec, std::vector<PendingLayer>& pending) {
    // 若只有一层且已经是单位变换 + 满不透明（如调节层刚产出），仍可显式包进 CompositorOp
    // 以保证根节点画布尺寸与混合语义统一。
    std::stable_sort(pending.begin(), pending.end(),
                     [](const PendingLayer& a, const PendingLayer& b) {
                       if (a.desc.layer != b.desc.layer) return a.desc.layer < b.desc.layer;
                       if (a.desc.track != b.desc.track) return a.desc.track < b.desc.track;
                       return a.desc.clip < b.desc.clip;
                     });
    std::vector<PortRef> inputs;
    CompositorOp op;
    op.canvas_width = spec.canvas_width;
    op.canvas_height = spec.canvas_height;
    inputs.reserve(pending.size());
    op.layers.reserve(pending.size());
    for (const PendingLayer& item : pending) {
      inputs.push_back(item.input);
      op.layers.push_back(item.desc);
    }
    pending.clear();
    return PortRef{add_node(std::move(inputs), std::move(op), 1), 0};
  }

  std::optional<PortRef> compile_sequence(const SequenceSpec& spec, Timestamp pts) {
    if (spec.timeline == nullptr) {
      return std::nullopt;
    }
    const std::vector<TrackQuery> active_queries = spec.timeline->query(pts);
    if (active_queries.empty()) {
      return std::nullopt;
    }

    // 收集本帧活跃轨道（按 TrackId 升序，由 Timeline::query 保证）。
    std::vector<PendingLayer> pending;
    for (const TrackQuery& q : active_queries) {
      const TrackModifierSpec* modifier = nullptr;
      if (const auto it = spec.track_modifiers.find(q.track); it != spec.track_modifiers.end()) {
        modifier = &it->second;
      }

      if (modifier != nullptr && modifier->is_adjustment_layer) {
        if (pending.empty()) {
          continue;
        }
        PortRef current = flush_compositor(spec, pending);
        for (const ClipEffectSpec& fx : modifier->adjustment_effects) {
          EffectOp op;
          op.kind = fx.kind;
          op.instance_id = fx.instance_id;
          op.local_ts = pts;
          op.intensity = fx.intensity;
          current = PortRef{add_node({current}, std::move(op), fx.output_count), 0};
        }
        CompositorLayerDesc graded_desc;
        graded_desc.track = q.track;
        graded_desc.clip = q.clips.front().clip->id;
        graded_desc.layer = q.clips.front().clip->layer;
        pending.push_back(PendingLayer{current, graded_desc});
        continue;
      }

      const std::optional<TrackCompiled> compiled = compile_track(spec, q.track, pts);
      if (!compiled.has_value()) {
        continue;
      }
      PortRef layer_out = compiled->output;

      if (modifier != nullptr && modifier->matte_source_track.has_value()) {
        const std::optional<TrackCompiled> matte =
            compile_track(spec, *modifier->matte_source_track, pts);
        if (matte.has_value()) {
          const PortRef matte_ref{matte->output.node, modifier->matte_source_port};
          MaskApplyOp mask_op;
          mask_op.invert = modifier->matte_invert;
          layer_out = PortRef{add_node({layer_out, matte_ref}, std::move(mask_op), 1), 0};
        }
      }

      CompositorLayerDesc desc;
      desc.track = q.track;
      desc.clip = compiled->primary_clip;
      desc.layer = compiled->layer;
      desc.clip_timeline_start = compiled->clip_timeline_start;
      if (effect_params_ != nullptr && &spec == &root_spec_) {
        const double local_ms =
            static_cast<double>((pts - desc.clip_timeline_start).count()) / 1'000'000.0;
        if (const std::optional<EvaluatedLayerParams> lp =
                effect_params_->eval_layer(q.track, compiled->primary_clip, local_ms);
            lp.has_value()) {
          desc.transform = lp->transform;
          desc.opacity = lp->opacity;
          desc.crop = lp->crop;
          desc.blend_mode = lp->blend_mode;
        }
      }
      pending.push_back(PendingLayer{layer_out, desc});
    }

    if (pending.empty()) {
      return std::nullopt;
    }
    return flush_compositor(spec, pending);
  }

  const SequenceSpec& root_spec_;
  const EffectParams* effect_params_ = nullptr;
  RenderPlan plan_;
  std::unordered_map<TrackMemoKey, TrackCompiled, TrackMemoHash> track_memo_;
};

}  // namespace

RenderPlan build_render_plan(const SequenceSpec& spec, Timestamp pts,
                             const EffectParams* effect_params) {
  PlanCompiler compiler(spec, effect_params);
  return compiler.compile(pts);
}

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
          } else if constexpr (std::is_same_v<T, ColorNormalizeOp>) {
            oss << "ColorNorm(clip=" << op.clip_id << " asset=" << op.asset_id;
            if (op.max_output_width > 0U && op.max_output_height > 0U) {
              oss << " max=" << op.max_output_width << "x" << op.max_output_height;
            }
            oss << ")";
          } else if constexpr (std::is_same_v<T, EffectOp>) {
            if (op.instance_id != 0 || op.package_asset_id != 0 || op.bypass) {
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
            oss << "MaskApply(invert=" << (op.invert ? 1 : 0) << ")";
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
    // 例如 CompositorOp（调节层特效）：不归属单个 Clip，local_ts 等于序列 pts。
    return std::nullopt;
  }
  return std::nullopt;
}

void apply_effect_params(RenderPlan& plan, Timestamp pts, const EffectParams* effect_params) {
  if (effect_params == nullptr) {
    return;
  }
  for (RenderNode& node : plan.nodes) {
    if (auto* comp = std::get_if<CompositorOp>(&node.op)) {
      for (CompositorLayerDesc& layer : comp->layers) {
        const double local_ms =
            static_cast<double>((pts - layer.clip_timeline_start).count()) / 1'000'000.0;
        if (const std::optional<EvaluatedLayerParams> lp =
                effect_params->eval_layer(layer.track, layer.clip, local_ms);
            lp.has_value()) {
          layer.transform = lp->transform;
          layer.opacity = lp->opacity;
          layer.crop = lp->crop;
          layer.blend_mode = lp->blend_mode;
        }
      }
    } else if (auto* trans = std::get_if<TransitionOp>(&node.op)) {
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
      }
    }
    apply_effect_params(out, pts, effect_params);
    return out;
  }

  ++cache_misses_;
  // 模板本身不烘焙每帧 EffectParams，避免后续帧参数移除或传入 nullptr 时残留旧变换。
  RenderPlan fresh = build_render_plan(*spec, pts, nullptr);
  cached_plan_ = fresh;
  cached_spec_ = spec;
  cached_has_compound_ = !spec->compound_clips.empty();
  decode_bindings_.clear();
  transition_bindings_.clear();
  effect_bindings_.clear();

  if (spec->timeline != nullptr && !cached_has_compound_) {
    for (const RenderNode& node : fresh.nodes) {
      if (const auto* dec = std::get_if<ClipDecodeOp>(&node.op)) {
        if (std::optional<Clip> clip = find_spec_clip(*spec, dec->clip_id); clip.has_value()) {
          decode_bindings_.push_back(CachedDecodeBinding{node.id, *clip});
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
      } else if (std::holds_alternative<EffectOp>(node.op)) {
        std::optional<Clip> owner_clip;
        if (const std::optional<ClipId> clip_id = find_effect_owner_clip(fresh, node.id);
            clip_id.has_value()) {
          owner_clip = find_spec_clip(*spec, *clip_id);
        }
        effect_bindings_.push_back(CachedEffectBinding{node.id, std::move(owner_clip)});
      }
    }
    has_cache_ = true;
  } else {
    has_cache_ = false;
  }

  apply_effect_params(fresh, pts, effect_params);
  return fresh;
}

}  // namespace yacut::core
