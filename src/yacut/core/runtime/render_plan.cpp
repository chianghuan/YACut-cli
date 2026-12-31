// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/runtime/render_plan.hpp"

#include <algorithm>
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
    const std::optional<PortRef> root = compile_sequence(root_spec_, pts, 0U, 0U);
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

  PortRef apply_effect_list(const SequenceSpec& spec,
                            const std::vector<const ClipEffectSpec*>& effects, const Clip& clip,
                            Timestamp pts, Timestamp local_ts, PortRef current,
                            LayerSizingMode clip_sizing_mode = LayerSizingMode::fit_canvas,
                            double clip_tex_scale = 1.0) {
    if (effects.empty()) {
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

    for (const ClipEffectSpec* fx : effects) {
      EffectOp op;
      op.kind = fx->kind;
      op.builtin_name = fx->builtin_name;
      op.instance_id = fx->instance_id;
      op.package_asset_id = fx->package_asset_id;
      op.lut_asset_id = fx->lut_asset_id;
      op.local_ts = local_ts;
      op.clip_timeline_start = clip.timeline_start;
      op.progress = progress;
      op.duration_sec = duration_sec;
      op.intensity = fx->intensity;
      if (effect_params_ != nullptr && op.instance_id != 0) {
        if (std::optional<EvaluatedEffectParams> evaluated =
                effect_params_->eval_effect(op.instance_id, local_ms);
            evaluated.has_value()) {
          op.bypass = evaluated->bypass;
          op.evaluated_args = std::move(evaluated->args);
        }
      }
      const PortIndex out_count = fx->output_count == 0 ? PortIndex{1} : fx->output_count;
      const NodeId fx_node = add_node({current}, std::move(op), out_count);
      if (fx->instance_id != 0) {
        compiled_effects_[EffectMemoKey{&spec, fx->instance_id, pts.count()}] = EffectCompiled{
            fx_node, out_count, clip.track,      clip.id,
            clip.layer, clip.timeline_start, clip_sizing_mode, clip_tex_scale,
        };
      }
      current = PortRef{fx_node, 0};
    }
    return current;
  }

  PortRef apply_clip_effects(const SequenceSpec& spec, const Clip& clip, Timestamp pts,
                             Timestamp local_ts, PortRef current,
                             LayerSizingMode clip_sizing_mode = LayerSizingMode::fit_canvas,
                             double clip_tex_scale = 1.0) {
    const auto it = spec.clip_effects.find(clip.id);
    if (it == spec.clip_effects.end()) {
      return current;
    }
    std::vector<const ClipEffectSpec*> whole;
    whole.reserve(it->second.size());
    for (const ClipEffectSpec& fx : it->second) {
      if (!fx.is_span_effect()) {
        whole.push_back(&fx);
      }
    }
    return apply_effect_list(spec, whole, clip, pts, local_ts, current, clip_sizing_mode,
                             clip_tex_scale);
  }

  double text_zoom_bucket(const Clip& clip) const noexcept {
    const double max_s =
        (effect_params_ != nullptr) ? effect_params_->max_abs_scale(clip.track, clip.id) : 1.0;
    if (max_s <= 1.0 + 1e-6) {
      return 1.0;
    }
    if (max_s <= 2.0 + 1e-6) {
      return 2.0;
    }
    return 4.0;
  }

  struct SpanBucketPlan {
    SpanEffectOutlet outlet;
    std::vector<const ClipEffectSpec*> effects;
  };

  std::vector<SpanBucketPlan> partition_span_effects(
      const std::vector<const ClipEffectSpec*>& span_effects) const {
    std::vector<SpanBucketPlan> buckets;
    if (span_effects.empty()) {
      return buckets;
    }
    std::vector<std::uint32_t> cuts;
    cuts.reserve(span_effects.size() * 2U);
    for (const ClipEffectSpec* fx : span_effects) {
      if (!fx->span_start.has_value() || !fx->span_end.has_value()) {
        continue;
      }
      cuts.push_back(*fx->span_start);
      cuts.push_back(*fx->span_end);
    }
    std::sort(cuts.begin(), cuts.end());
    cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());

    const std::size_t max_extra_ports = static_cast<std::size_t>(kMaxSpanEffectOutlets - 1U);
    for (std::size_t i = 0U; i + 1U < cuts.size(); ++i) {
      const std::uint32_t seg_lo = cuts[i];
      const std::uint32_t seg_hi = cuts[i + 1U];
      if (seg_hi <= seg_lo) {
        continue;
      }
      std::vector<const ClipEffectSpec*> active;
      for (const ClipEffectSpec* fx : span_effects) {
        if (!fx->span_start.has_value() || !fx->span_end.has_value()) {
          continue;
        }
        if (*fx->span_start <= seg_lo && seg_hi <= *fx->span_end) {
          active.push_back(fx);
        }
      }
      if (active.empty()) {
        continue;
      }
      auto found = std::find_if(buckets.begin(), buckets.end(),
                                [&](const SpanBucketPlan& b) { return b.effects == active; });
      if (found != buckets.end()) {
        auto& ranges = found->outlet.codepoint_ranges;
        if (!ranges.empty() && ranges.back().second == seg_lo) {
          ranges.back().second = seg_hi;
        } else {
          ranges.emplace_back(seg_lo, seg_hi);
        }
      } else if (buckets.size() < max_extra_ports) {
        SpanBucketPlan plan;
        plan.outlet.port = static_cast<PortIndex>(buckets.size() + 1U);
        plan.outlet.codepoint_ranges.emplace_back(seg_lo, seg_hi);
        plan.outlet.effect_ids.reserve(active.size());
        for (const ClipEffectSpec* fx : active) {
          plan.outlet.effect_ids.push_back(fx->instance_id);
        }
        plan.effects = std::move(active);
        buckets.push_back(std::move(plan));
      }
    }
    return buckets;
  }

  PortRef compile_text_clip(const SequenceSpec& spec, const Clip& clip, Timestamp pts,
                            Timestamp local_ts, std::uint32_t eff_logical_w,
                            std::uint32_t eff_logical_h) {
    std::vector<const ClipEffectSpec*> span_effects;
    std::vector<const ClipEffectSpec*> whole_effects;
    if (const auto it = spec.clip_effects.find(clip.id); it != spec.clip_effects.end()) {
      for (const ClipEffectSpec& fx : it->second) {
        if (fx.is_span_effect()) {
          span_effects.push_back(&fx);
        } else {
          whole_effects.push_back(&fx);
        }
      }
    }

    const std::vector<SpanBucketPlan> buckets = partition_span_effects(span_effects);
    const double canvas_scale =
        (eff_logical_w > 0U && eff_logical_h > 0U && spec.canvas_width > 0U &&
         spec.canvas_height > 0U)
            ? std::min(static_cast<double>(spec.canvas_width) / static_cast<double>(eff_logical_w),
                       static_cast<double>(spec.canvas_height) / static_cast<double>(eff_logical_h))
            : 1.0;

    TextRenderOp text_op;
    text_op.clip_id = clip.id;
    text_op.track_id = clip.track;
    text_op.layer = clip.layer;
    text_op.local_ts = local_ts;
    text_op.logical_canvas_width = eff_logical_w;
    text_op.logical_canvas_height = eff_logical_h;
    text_op.canvas_width = spec.canvas_width;
    text_op.canvas_height = spec.canvas_height;
    text_op.raster_scale = canvas_scale * text_zoom_bucket(clip);
    text_op.output_count = static_cast<PortIndex>(1U + buckets.size());
    text_op.span_effect_outlets.reserve(buckets.size());
    for (const SpanBucketPlan& b : buckets) {
      text_op.span_effect_outlets.push_back(b.outlet);
    }
    const PortIndex out_count = text_op.output_count;
    const NodeId text_node = add_node({}, std::move(text_op), out_count);

    auto make_text_norm = [&](PortIndex port) -> PortRef {
      ColorNormalizeOp norm;
      norm.clip_id = clip.id;
      norm.asset_id = clip.asset_id;
      norm.max_output_width = 0U;
      norm.max_output_height = 0U;
      return PortRef{add_node({PortRef{text_node, port}}, norm, 1), 0};
    };

    PortRef current = make_text_norm(0U);
    if (!buckets.empty()) {
      std::vector<PortRef> merge_inputs;
      merge_inputs.reserve(1U + buckets.size());
      CompositorOp sub_comp;
      sub_comp.canvas_width = 0U;
      sub_comp.canvas_height = 0U;
      sub_comp.clear_transparent = true;
      sub_comp.layers.reserve(1U + buckets.size());

      auto push_merge_layer = [&](PortRef ref, std::uint32_t sub_layer) {
        merge_inputs.push_back(ref);
        CompositorLayerDesc ld;
        ld.track = clip.track;
        ld.clip = clip.id;
        ld.layer = sub_layer;
        ld.clip_timeline_start = clip.timeline_start;
        sub_comp.layers.push_back(ld);
      };

      push_merge_layer(current, 0U);
      const double text_scale = text_zoom_bucket(clip);
      for (const SpanBucketPlan& b : buckets) {
        PortRef branch = make_text_norm(b.outlet.port);
        branch = apply_effect_list(spec, b.effects, clip, pts, local_ts, branch,
                                   LayerSizingMode::native_size, text_scale);
        push_merge_layer(branch, static_cast<std::uint32_t>(b.outlet.port));
      }
      current = PortRef{add_node(std::move(merge_inputs), std::move(sub_comp), 1), 0};
    }

    return apply_effect_list(spec, whole_effects, clip, pts, local_ts, current,
                             LayerSizingMode::native_size, text_zoom_bucket(clip));
  }

  static double compute_canvas_scale(const SequenceSpec& spec, std::uint32_t eff_logical_w,
                                     std::uint32_t eff_logical_h) noexcept {
    if (eff_logical_w > 0U && eff_logical_h > 0U && spec.canvas_width > 0U &&
        spec.canvas_height > 0U) {
      return std::min(static_cast<double>(spec.canvas_width) / static_cast<double>(eff_logical_w),
                      static_cast<double>(spec.canvas_height) / static_cast<double>(eff_logical_h));
    }
    return 1.0;
  }

  struct CompiledClipInfo {
    PortRef output;
    LayerSizingMode sizing_mode = LayerSizingMode::fit_canvas;
    double tex_scale = 1.0;
  };

  CompiledClipInfo compile_generator_clip(const SequenceSpec& spec, const Clip& clip, Timestamp pts,
                                          Timestamp local_ts, std::uint32_t eff_logical_w,
                                          std::uint32_t eff_logical_h) {
    LayerSizingMode default_sizing_mode = LayerSizingMode::fit_canvas;
    PortIndex output_count = 1;
    if (const auto gen_it = spec.generator_clips.find(clip.id);
        gen_it != spec.generator_clips.end()) {
      default_sizing_mode = gen_it->second.default_sizing_mode;
      output_count = gen_it->second.output_count == 0 ? PortIndex{1} : gen_it->second.output_count;
    }

    const double local_ms =
        static_cast<double>((pts - clip.timeline_start).count()) / 1'000'000.0;
    LayerSizingMode effective_sizing = default_sizing_mode;
    double cur_scale = 1.0;
    if (effect_params_ != nullptr && &spec == &root_spec_) {
      if (const std::optional<EvaluatedLayerParams> lp =
              effect_params_->eval_layer(clip.track, clip.id, local_ms);
          lp.has_value()) {
        if (lp->sizing_mode.has_value()) {
          effective_sizing = *lp->sizing_mode;
        }
        cur_scale = std::max(
            1e-3, std::max(std::fabs(lp->transform.scale_x), std::fabs(lp->transform.scale_y)));
      }
    }

    const double canvas_scale = compute_canvas_scale(spec, eff_logical_w, eff_logical_h);
    const double raster_scale =
        (effective_sizing == LayerSizingMode::native_size) ? (canvas_scale * cur_scale) : 1.0;
    const double tex_scale = (effective_sizing == LayerSizingMode::native_size) ? cur_scale : 1.0;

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

    GeneratorOp gen_op;
    gen_op.clip_id = clip.id;
    gen_op.track_id = clip.track;
    gen_op.asset_id = clip.asset_id;
    gen_op.layer = clip.layer;
    gen_op.local_ts = local_ts;
    gen_op.clip_timeline_start = clip.timeline_start;
    gen_op.progress = progress;
    gen_op.duration_sec = duration_sec;
    gen_op.logical_canvas_width = eff_logical_w;
    gen_op.logical_canvas_height = eff_logical_h;
    gen_op.canvas_width = spec.canvas_width;
    gen_op.canvas_height = spec.canvas_height;
    gen_op.raster_scale = raster_scale;
    gen_op.sizing_mode = effective_sizing;
    gen_op.output_count = output_count;
    gen_op.overflow_policy = clip.overflow_policy;

    if (effect_params_ != nullptr && &spec == &root_spec_) {
      if (std::optional<EvaluatedGeneratorParams> gp =
              effect_params_->eval_generator(clip.track, clip.id, local_ms);
          gp.has_value()) {
        gen_op.vector_style = std::move(gp->vector_style);
        gen_op.evaluated_args = std::move(gp->args);
      }
    }

    const NodeId gen_node = add_node({}, std::move(gen_op), output_count);
    const PortRef out = apply_clip_effects(spec, clip, pts, local_ts, PortRef{gen_node, 0},
                                           effective_sizing, tex_scale);
    return CompiledClipInfo{out, effective_sizing, tex_scale};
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

  std::optional<CompiledClipInfo> compile_clip(const SequenceSpec& spec, const Clip& clip,
                                               Timestamp pts, bool in_overlap,
                                               std::uint32_t eff_logical_w,
                                               std::uint32_t eff_logical_h) {
    const Timestamp local_ts = warp(clip, pts);
    std::optional<PortRef> current;

    if (const auto comp_it = spec.compound_clips.find(clip.id);
        comp_it != spec.compound_clips.end() && comp_it->second != nullptr) {
      current = compile_sequence(*comp_it->second, local_ts, eff_logical_w, eff_logical_h);
      if (!current.has_value()) {
        return std::nullopt;
      }
    } else if (clip.is_generator) {
      return compile_generator_clip(spec, clip, pts, local_ts, eff_logical_w, eff_logical_h);
    } else if (clip.is_text) {
      const double text_scale = text_zoom_bucket(clip);
      LayerSizingMode eff_sizing = LayerSizingMode::native_size;
      if (effect_params_ != nullptr && &spec == &root_spec_) {
        const double local_ms =
            static_cast<double>((pts - clip.timeline_start).count()) / 1'000'000.0;
        if (const std::optional<EvaluatedLayerParams> lp =
                effect_params_->eval_layer(clip.track, clip.id, local_ms);
            lp.has_value() && lp->sizing_mode.has_value()) {
          eff_sizing = *lp->sizing_mode;
        }
      }
      return CompiledClipInfo{
          compile_text_clip(spec, clip, pts, local_ts, eff_logical_w, eff_logical_h),
          eff_sizing,
          eff_sizing == LayerSizingMode::native_size ? text_scale : 1.0,
      };
    } else if (clip.is_image) {
      ImageLoadOp load;
      load.clip_id = clip.id;
      load.track_id = clip.track;
      load.asset_id = clip.asset_id;
      load.layer = clip.layer;
      const NodeId img_node = add_node({}, load, 1);
      ColorNormalizeOp norm;
      norm.clip_id = clip.id;
      norm.asset_id = clip.asset_id;
      apply_color_norm_budget(spec, clip, norm);
      current = PortRef{add_node({PortRef{img_node, 0}}, norm, 1), 0};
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
      const NodeId dec_node = add_node({}, dec, 1);
      ColorNormalizeOp norm;
      norm.clip_id = clip.id;
      norm.asset_id = clip.asset_id;
      apply_color_norm_budget(spec, clip, norm);
      current = PortRef{add_node({PortRef{dec_node, 0}}, norm, 1), 0};
    }

    LayerSizingMode eff_sizing = LayerSizingMode::fit_canvas;
    if (effect_params_ != nullptr && &spec == &root_spec_) {
      const double local_ms =
          static_cast<double>((pts - clip.timeline_start).count()) / 1'000'000.0;
      if (const std::optional<EvaluatedLayerParams> lp =
              effect_params_->eval_layer(clip.track, clip.id, local_ms);
          lp.has_value() && lp->sizing_mode.has_value()) {
        eff_sizing = *lp->sizing_mode;
      }
    }
    const PortRef out =
        apply_clip_effects(spec, clip, pts, local_ts, *current, eff_sizing, /*clip_tex_scale=*/1.0);
    return CompiledClipInfo{out, eff_sizing, 1.0};
  }

  struct TrackCompiled {
    PortRef output;
    ClipId primary_clip = 0;
    std::uint32_t layer = 0;
    Timestamp clip_timeline_start{0};
    LayerSizingMode sizing_mode = LayerSizingMode::fit_canvas;
    double tex_scale = 1.0;
    bool is_transition_output = false;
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
                                             Timestamp pts, std::uint32_t eff_logical_w,
                                             std::uint32_t eff_logical_h) {
    const TrackMemoKey memo_key{&spec, track, pts.count()};
    if (const auto found = compiled_tracks_.find(memo_key); found != compiled_tracks_.end()) {
      return found->second;
    }
    // 预先写入空占位防止异常环形引用导致递归死循环，编译完成后覆写为确定结果。
    compiled_tracks_.emplace(memo_key, std::nullopt);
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
      const std::optional<CompiledClipInfo> out =
          compile_clip(spec, clip, pts, /*in_overlap=*/false, eff_logical_w, eff_logical_h);
      if (!out.has_value()) {
        return std::nullopt;
      }
      const TrackCompiled compiled{
          out->output,
          clip.id,
          clip.layer,
          clip.timeline_start,
          out->sizing_mode,
          out->tex_scale,
      };
      compiled_tracks_[memo_key] = compiled;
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
    // 并记录各自的图层几何/裁剪/透明度快照供 TransitionOp 在进入转场前分别归一化到画布空间；
    // 若轨道声明了额外的转场素材（如 Matte 灰度遮罩 / 前景闪白），一并作为额外输入接入。
    std::vector<PortRef> transition_inputs;
    std::vector<CompositorLayerDesc> transition_input_layers;
    const std::size_t expected_inputs =
        query.clips.size() + (modifier != nullptr ? modifier->transition_extra_clips.size() : 0U);
    transition_inputs.reserve(expected_inputs);
    transition_input_layers.reserve(expected_inputs);
    auto make_input_layer_desc = [&](const Clip& c, LayerSizingMode clip_sizing,
                                     double clip_tex_scale) -> CompositorLayerDesc {
      CompositorLayerDesc desc;
      desc.track = track;
      desc.clip = c.id;
      desc.layer = c.layer;
      desc.clip_timeline_start = c.timeline_start;
      desc.sizing_mode = clip_sizing;
      desc.tex_scale = clip_tex_scale;
      if (effect_params_ != nullptr && &spec == &root_spec_) {
        const double local_ms =
            static_cast<double>((pts - c.timeline_start).count()) / 1'000'000.0;
        if (const std::optional<EvaluatedLayerParams> lp =
                effect_params_->eval_layer(track, c.id, local_ms);
            lp.has_value()) {
          desc.transform = lp->transform;
          desc.opacity = lp->opacity;
          desc.crop = lp->crop;
          desc.blend_mode = lp->blend_mode;
        }
      }
      return desc;
    };
    for (std::size_t idx = 0; idx < query.clips.size(); ++idx) {
      const std::size_t src_idx = (swapped_pair && idx < 2U) ? (1U - idx) : idx;
      const Clip& src_clip = *query.clips[src_idx].clip;
      const std::optional<CompiledClipInfo> compiled_clip =
          compile_clip(spec, src_clip, pts, /*in_overlap=*/true, eff_logical_w, eff_logical_h);
      if (compiled_clip.has_value()) {
        transition_inputs.push_back(compiled_clip->output);
        transition_input_layers.push_back(
            make_input_layer_desc(src_clip, compiled_clip->sizing_mode, compiled_clip->tex_scale));
      }
    }
    if (modifier != nullptr) {
      for (const Clip& extra : modifier->transition_extra_clips) {
        if (!extra.offline && pts >= extra.timeline_start && pts < clip_end(extra)) {
          const std::optional<CompiledClipInfo> compiled_extra =
              compile_clip(spec, extra, pts, /*in_overlap=*/true, eff_logical_w, eff_logical_h);
          if (compiled_extra.has_value()) {
            transition_inputs.push_back(compiled_extra->output);
            transition_input_layers.push_back(
                make_input_layer_desc(extra, compiled_extra->sizing_mode, compiled_extra->tex_scale));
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
        trans.mode = "hard_cut";
      }
    } else {
      trans.mode = (modifier != nullptr && !modifier->transition_mode.empty())
                       ? modifier->transition_mode
                       : std::string("hard_cut");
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
    trans.input_layers = std::move(transition_input_layers);
    const NodeId trans_node = add_node(std::move(transition_inputs), std::move(trans), 1);
    TrackCompiled compiled{PortRef{trans_node, 0}, second->id, second->layer,
                           second->timeline_start};
    compiled.is_transition_output = true;
    compiled_tracks_[memo_key] = compiled;
    return compiled;
  }

  CompositorLayerDesc make_compiled_layer_desc(const SequenceSpec& spec, TrackId track,
                                               const TrackCompiled& compiled,
                                               Timestamp pts) const {
    CompositorLayerDesc desc;
    desc.track = track;
    desc.clip = compiled.primary_clip;
    desc.layer = compiled.layer;
    desc.clip_timeline_start = compiled.clip_timeline_start;
    desc.sizing_mode = compiled.sizing_mode;
    desc.tex_scale = compiled.tex_scale;
    desc.is_transition_output = compiled.is_transition_output;
    if (!desc.is_transition_output && effect_params_ != nullptr && &spec == &root_spec_) {
      const double local_ms =
          static_cast<double>((pts - desc.clip_timeline_start).count()) / 1'000'000.0;
      if (const std::optional<EvaluatedLayerParams> lp =
              effect_params_->eval_layer(track, compiled.primary_clip, local_ms);
          lp.has_value()) {
        desc.transform = lp->transform;
        desc.opacity = lp->opacity;
        desc.crop = lp->crop;
        desc.blend_mode = lp->blend_mode;
      }
    }
    return desc;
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

  std::optional<PortRef> compile_sequence(const SequenceSpec& spec, Timestamp pts,
                                          std::uint32_t inherited_logical_w,
                                          std::uint32_t inherited_logical_h) {
    if (spec.timeline == nullptr || visited_specs_.size() > kMaxCompoundDepth) {
      return std::nullopt;
    }
    if (std::find(visited_specs_.begin(), visited_specs_.end(), &spec) != visited_specs_.end()) {
      return std::nullopt;
    }
    visited_specs_.push_back(&spec);
    struct VisitedPopGuard {
      std::vector<const SequenceSpec*>& stack;
      ~VisitedPopGuard() { stack.pop_back(); }
    } pop_guard{visited_specs_};

    const std::uint32_t eff_logical_w =
        spec.logical_canvas_width > 0U
            ? spec.logical_canvas_width
            : (inherited_logical_w > 0U ? inherited_logical_w : spec.canvas_width);
    const std::uint32_t eff_logical_h =
        spec.logical_canvas_height > 0U
            ? spec.logical_canvas_height
            : (inherited_logical_h > 0U ? inherited_logical_h : spec.canvas_height);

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

      if (modifier != nullptr && modifier->is_guide_track) {
        // 辅助遮罩隐身轨：不直接进入主合成层，仅在被其它轨道经 matte_source_track 引用时
        // 由 compiled_tracks_ 记忆化按需编译一次并复用同一个 NodeId。
        continue;
      }

      if (modifier != nullptr && modifier->is_adjustment_layer) {
        if (pending.empty()) {
          continue;
        }
        const Clip& adj_clip = *q.clips.front().clip;
        const Timestamp adj_end = clip_end(adj_clip);
        float adj_progress = 0.0F;
        double adj_duration_sec = 0.0;
        if (adj_end > adj_clip.timeline_start) {
          const auto dur_ns = (adj_end - adj_clip.timeline_start).count();
          adj_duration_sec = static_cast<double>(dur_ns) / 1'000'000'000.0;
          const double ratio = static_cast<double>((pts - adj_clip.timeline_start).count()) /
                               static_cast<double>(dur_ns);
          adj_progress = static_cast<float>(std::clamp(ratio, 0.0, 1.0));
        }
        const double adj_local_ms =
            static_cast<double>((pts - adj_clip.timeline_start).count()) / 1'000'000.0;

        PortRef current = flush_compositor(spec, pending);
        auto append_adj_effect = [&](const ClipEffectSpec& fx) {
          EffectOp op;
          op.kind = fx.kind;
          op.builtin_name = fx.builtin_name;
          op.instance_id = fx.instance_id;
          op.package_asset_id = fx.package_asset_id;
          op.lut_asset_id = fx.lut_asset_id;
          op.local_ts = pts;
          op.clip_timeline_start = adj_clip.timeline_start;
          op.progress = adj_progress;
          op.duration_sec = adj_duration_sec;
          op.intensity = fx.intensity;
          if (effect_params_ != nullptr && op.instance_id != 0) {
            if (std::optional<EvaluatedEffectParams> evaluated =
                    effect_params_->eval_effect(op.instance_id, adj_local_ms);
                evaluated.has_value()) {
              op.bypass = evaluated->bypass;
              op.evaluated_args = std::move(evaluated->args);
            }
          }
          const PortIndex out_count = fx.output_count == 0 ? PortIndex{1} : fx.output_count;
          const NodeId fx_node = add_node({current}, std::move(op), out_count);
          if (fx.instance_id != 0) {
            compiled_effects_[EffectMemoKey{&spec, fx.instance_id, pts.count()}] = EffectCompiled{
                fx_node, out_count, q.track, adj_clip.id, adj_clip.layer, adj_clip.timeline_start,
            };
          }
          current = PortRef{fx_node, 0};
        };
        for (const ClipEffectSpec& fx : modifier->adjustment_effects) {
          append_adj_effect(fx);
        }
        if (const auto clip_fx_it = spec.clip_effects.find(adj_clip.id);
            clip_fx_it != spec.clip_effects.end()) {
          for (const ClipEffectSpec& fx : clip_fx_it->second) {
            if (!fx.is_span_effect()) {
              append_adj_effect(fx);
            }
          }
        }
        CompositorLayerDesc graded_desc;
        graded_desc.track = q.track;
        graded_desc.clip = adj_clip.id;
        graded_desc.layer = adj_clip.layer;
        graded_desc.clip_timeline_start = adj_clip.timeline_start;
        if (effect_params_ != nullptr && &spec == &root_spec_) {
          if (const std::optional<EvaluatedLayerParams> lp =
                  effect_params_->eval_layer(q.track, adj_clip.id, adj_local_ms);
              lp.has_value()) {
            graded_desc.transform = lp->transform;
            graded_desc.opacity = lp->opacity;
            graded_desc.crop = lp->crop;
            graded_desc.blend_mode = lp->blend_mode;
          }
        }
        pending.push_back(PendingLayer{current, graded_desc});
        continue;
      }

      const std::optional<TrackCompiled> compiled =
          compile_track(spec, q.track, pts, eff_logical_w, eff_logical_h);
      if (!compiled.has_value()) {
        continue;
      }
      PortRef layer_out = compiled->output;
      CompositorLayerDesc desc = make_compiled_layer_desc(spec, q.track, *compiled, pts);

      if (modifier != nullptr &&
          (modifier->matte_source_effect.has_value() || modifier->matte_source_track.has_value())) {
        MaskApplyOp mask_op;
        mask_op.mode = modifier->matte_mode;
        mask_op.canvas_width = spec.canvas_width;
        mask_op.canvas_height = spec.canvas_height;
        mask_op.logical_canvas_width = eff_logical_w;
        mask_op.logical_canvas_height = eff_logical_h;
        mask_op.content_layer = desc;

        std::vector<PortRef> mask_inputs;
        if (modifier->matte_source_effect.has_value()) {
          const EffectId target_fx = *modifier->matte_source_effect;
          const EffectMemoKey fx_key{&spec, target_fx, pts.count()};
          if (compiled_effects_.find(fx_key) == compiled_effects_.end()) {
            if (const std::optional<TrackId> owner_track =
                    find_effect_owner_track(spec, target_fx);
                owner_track.has_value() && *owner_track != q.track) {
              const auto owner_mod_it = spec.track_modifiers.find(*owner_track);
              const bool owner_is_adj =
                  (owner_mod_it != spec.track_modifiers.end() &&
                   owner_mod_it->second.is_adjustment_layer);
              if (!owner_is_adj) {
                static_cast<void>(
                    compile_track(spec, *owner_track, pts, eff_logical_w, eff_logical_h));
              }
            }
          }
          if (const auto fx_it = compiled_effects_.find(fx_key);
              fx_it != compiled_effects_.end()) {
            const EffectCompiled& ec = fx_it->second;
            const PortIndex safe_port =
                (modifier->matte_source_port < ec.output_count) ? modifier->matte_source_port
                                                                : PortIndex{0};
            CompositorLayerDesc matte_desc;
            matte_desc.track = ec.owner_track;
            matte_desc.clip = ec.owner_clip;
            matte_desc.layer = ec.layer;
            matte_desc.clip_timeline_start = ec.clip_timeline_start;
            matte_desc.sizing_mode = ec.sizing_mode;
            matte_desc.tex_scale = ec.tex_scale;
            if (effect_params_ != nullptr && &spec == &root_spec_ && ec.owner_clip != 0) {
              const double local_ms =
                  static_cast<double>((pts - ec.clip_timeline_start).count()) / 1'000'000.0;
              if (const std::optional<EvaluatedLayerParams> lp =
                      effect_params_->eval_layer(ec.owner_track, ec.owner_clip, local_ms);
                  lp.has_value()) {
                matte_desc.transform = lp->transform;
                matte_desc.opacity = lp->opacity;
                matte_desc.crop = lp->crop;
                matte_desc.blend_mode = lp->blend_mode;
              }
            }
            mask_op.matte_layer = matte_desc;
            mask_inputs = {layer_out, PortRef{ec.node, safe_port}};
          } else {
            mask_inputs = {layer_out};
          }
        } else if (modifier->matte_source_track.has_value()) {
          const TrackId matte_track_id = *modifier->matte_source_track;
          const std::optional<TrackCompiled> matte =
              compile_track(spec, matte_track_id, pts, eff_logical_w, eff_logical_h);
          if (matte.has_value()) {
            const PortIndex requested_port = modifier->matte_source_port;
            const PortIndex avail_ports =
                (matte->output.node < plan_.nodes.size())
                    ? plan_.nodes[matte->output.node].output_count
                    : PortIndex{1};
            const PortIndex safe_port =
                (requested_port < avail_ports) ? requested_port : PortIndex{0};
            mask_op.matte_layer =
                make_compiled_layer_desc(spec, matte_track_id, *matte, pts);
            mask_inputs = {layer_out, PortRef{matte->output.node, safe_port}};
          } else {
            mask_inputs = {layer_out};
          }
        }
        layer_out = PortRef{add_node(std::move(mask_inputs), mask_op, 1), 0};

        // 经过 MaskApplyOp 输出的图层已在画布空间完成自身 transform/crop/opacity 归一化，
        // 必须标记 is_transition_output = true，防止外层 CompositorOp 二次叠加主片段变换。
        CompositorLayerDesc normalized_desc;
        normalized_desc.track = desc.track;
        normalized_desc.clip = desc.clip;
        normalized_desc.layer = desc.layer;
        normalized_desc.clip_timeline_start = desc.clip_timeline_start;
        normalized_desc.blend_mode = desc.blend_mode;
        normalized_desc.is_transition_output = true;
        desc = normalized_desc;
      }

      pending.push_back(PendingLayer{layer_out, desc});
    }

    if (pending.empty()) {
      return std::nullopt;
    }
    return flush_compositor(spec, pending);
  }

  static std::optional<TrackId> find_effect_owner_track(const SequenceSpec& spec,
                                                        EffectId target_fx) {
    if (target_fx == 0 || spec.timeline == nullptr) {
      return std::nullopt;
    }
    for (const auto& [clip_id, fx_list] : spec.clip_effects) {
      const bool has_fx = std::any_of(fx_list.begin(), fx_list.end(),
                                      [target_fx](const ClipEffectSpec& fx) noexcept {
                                        return fx.instance_id == target_fx;
                                      });
      if (!has_fx) {
        continue;
      }
      for (const Clip& clip : spec.timeline->clips()) {
        if (clip.id == clip_id) {
          return clip.track;
        }
      }
      for (const auto& [track_id, mod] : spec.track_modifiers) {
        for (const Clip& extra : mod.transition_extra_clips) {
          if (extra.id == clip_id) {
            return track_id;
          }
        }
      }
    }
    return std::nullopt;
  }

  struct EffectMemoKey {
    const SequenceSpec* spec = nullptr;
    EffectId effect_id = 0;
    std::int64_t pts_ns = 0;
    bool operator==(const EffectMemoKey&) const noexcept = default;
  };

  struct EffectMemoHash {
    std::size_t operator()(const EffectMemoKey& k) const noexcept {
      std::size_t h = std::hash<const void*>{}(k.spec);
      h ^= std::hash<EffectId>{}(k.effect_id) + 0x9e3779b9U + (h << 6U) + (h >> 2U);
      h ^= std::hash<std::int64_t>{}(k.pts_ns) + 0x9e3779b9U + (h << 6U) + (h >> 2U);
      return h;
    }
  };

  struct EffectCompiled {
    NodeId node = kInvalidNodeId;
    PortIndex output_count = 1;
    TrackId owner_track = 0;
    ClipId owner_clip = 0;
    std::uint32_t layer = 0;
    Timestamp clip_timeline_start{0};
    LayerSizingMode sizing_mode = LayerSizingMode::fit_canvas;
    double tex_scale = 1.0;
  };

  const SequenceSpec& root_spec_;
  const EffectParams* effect_params_ = nullptr;
  RenderPlan plan_;
  std::vector<const SequenceSpec*> visited_specs_;
  std::unordered_map<TrackMemoKey, std::optional<TrackCompiled>, TrackMemoHash> compiled_tracks_;
  std::unordered_map<EffectMemoKey, EffectCompiled, EffectMemoHash> compiled_effects_;
};

}  // namespace

RenderPlan build_render_plan(const SequenceSpec& spec, Timestamp pts,
                             const EffectParams* effect_params) {
  PlanCompiler compiler(spec, effect_params);
  return compiler.compile(pts);
}

}  // namespace yacut::core
