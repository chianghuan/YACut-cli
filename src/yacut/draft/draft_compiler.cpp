// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/draft/draft_loader.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace yacut::draft {
namespace {

using core::Clip;
using core::ClipId;
using core::ErrorCode;
using core::Timestamp;

std::int64_t saturating_add_i64(std::int64_t a, std::int64_t b) noexcept {
  if (b > 0 && a > std::numeric_limits<std::int64_t>::max() - b) {
    return std::numeric_limits<std::int64_t>::max();
  }
  if (b < 0 && a < std::numeric_limits<std::int64_t>::min() - b) {
    return std::numeric_limits<std::int64_t>::min();
  }
  return a + b;
}

std::int64_t saturating_sub_i64(std::int64_t a, std::int64_t b) noexcept {
  if (b < 0 && a > std::numeric_limits<std::int64_t>::max() + b) {
    return std::numeric_limits<std::int64_t>::max();
  }
  if (b > 0 && a < std::numeric_limits<std::int64_t>::min() + b) {
    return std::numeric_limits<std::int64_t>::min();
  }
  return a - b;
}

std::int64_t safe_round_to_i64(double v) noexcept {
  constexpr double kTwoPow63 = 9223372036854775808.0;
  if (!std::isfinite(v)) {
    return 0;
  }
  if (v >= kTwoPow63) {
    return std::numeric_limits<std::int64_t>::max();
  }
  if (v <= -kTwoPow63) {
    return std::numeric_limits<std::int64_t>::min();
  }
  return static_cast<std::int64_t>(std::llround(v));
}

Timestamp ms_to_ns(std::int64_t ms) noexcept {
  constexpr std::int64_t kNsPerMs = 1'000'000;
  constexpr std::int64_t kMaxSafeMs = std::numeric_limits<std::int64_t>::max() / kNsPerMs;
  constexpr std::int64_t kMinSafeMs = std::numeric_limits<std::int64_t>::min() / kNsPerMs;
  const std::int64_t clamped = std::clamp(ms, kMinSafeMs, kMaxSafeMs);
  return Timestamp{clamped * kNsPerMs};
}

void push_warning(std::vector<std::string>* warnings, std::string msg) {
  if (warnings != nullptr) {
    warnings->push_back(std::move(msg));
  }
}

core::AnimTrack<double> scale_anim_track(const core::AnimTrack<double>& track, double factor) {
  core::AnimTrack<double> out = track;
  out.constant *= factor;
  for (core::AnimKeyframe<double>& kf : out.keyframes) {
    kf.value *= factor;
    kf.in_dv *= factor;
    kf.out_dv *= factor;
  }
  return out;
}

core::AnimatedLayerTransform compile_animated_layer_params(const DraftClipParams& cp,
                                                           const DraftCanvas& canvas) {
  core::AnimatedLayerTransform out;
  out.scale_x = cp.transform.scale_x;
  out.scale_y = cp.transform.scale_y;
  out.translate_x = scale_anim_track(cp.transform.translate_x, static_cast<double>(canvas.width));
  out.translate_y = scale_anim_track(cp.transform.translate_y, static_cast<double>(canvas.height));
  out.rotation_deg = cp.transform.rotation_deg;
  out.anchor_x = cp.transform.anchor_x;
  out.anchor_y = cp.transform.anchor_y;
  out.flip_x = cp.transform.flip_x;
  out.flip_y = cp.transform.flip_y;
  out.opacity = cp.opacity;
  out.crop_left = cp.crop_left;
  out.crop_top = cp.crop_top;
  out.crop_right = cp.crop_right;
  out.crop_bottom = cp.crop_bottom;
  out.blend_mode = cp.blend_mode;
  return out;
}

bool clip_has_visual_override(const DraftClipParams& cp) noexcept {
  const DraftClipParams def{};
  return cp.transform != def.transform || cp.opacity != def.opacity ||
         cp.crop_left != def.crop_left || cp.crop_top != def.crop_top ||
         cp.crop_right != def.crop_right || cp.crop_bottom != def.crop_bottom ||
         cp.blend_mode != def.blend_mode;
}

bool clip_has_audio_override(const DraftClipParams& cp) noexcept {
  const DraftClipParams def{};
  return cp.volume != def.volume || cp.mute != def.mute || cp.fade_in_ms != def.fade_in_ms ||
         cp.fade_out_ms != def.fade_out_ms;
}

// ---------- 轨道转场纯函数展开（compile_draft 与 build_effect_params 共用） ----------

struct ExpandedTrackClip {
  const DraftClip* spec = nullptr;
  std::size_t spec_index = 0;
  std::int64_t orig_start_ms = 0;
  std::int64_t orig_end_ms = 0;
  std::int64_t orig_dur_ms = 0;
  double speed = 1.0;
  bool reversed = false;
  bool is_image = false;

  std::int64_t timeline_start_ms = 0;
  std::int64_t timeline_end_ms = 0;
  Timestamp source_in{0};
  Timestamp source_out{0};
  core::EdgeOverflowPolicy overflow_policy = core::EdgeOverflowPolicy::transparent;
  std::int64_t transition_fade_in_ms = 0;
  std::int64_t transition_fade_out_ms = 0;
};

struct ExpandedTransition {
  const DraftTransition* spec = nullptr;
  std::size_t from_idx = 0;
  std::size_t to_idx = 0;
  double alignment = 0.5;
  std::int64_t pre_ms = 0;
  std::int64_t post_ms = 0;
  std::int64_t effective_dur_ms = 0;
};

struct TrackExpansionResult {
  std::vector<ExpandedTrackClip> clips;
  std::vector<ExpandedTransition> transitions;
};

TrackExpansionResult expand_track_clips_and_transitions(
    const DraftTrack& track_spec, std::unordered_set<std::string>& seen_global_transition_ids,
    std::vector<std::string>* warnings) {
  TrackExpansionResult out;
  out.clips.reserve(track_spec.clips.size());

  std::unordered_set<std::string> seen_clip_ids;
  std::unordered_map<std::string, std::size_t> clip_id_to_idx;
  for (std::size_t index = 0; index < track_spec.clips.size(); ++index) {
    const DraftClip& clip_spec = track_spec.clips[index];
    const std::string label = "track '" + track_spec.id + "' clip #" + std::to_string(index);

    if (clip_spec.id.empty()) {
      push_warning(warnings, label + ": missing or empty id; skipped");
      continue;
    }
    if (!seen_clip_ids.insert(clip_spec.id).second) {
      push_warning(warnings, label + ": duplicate id '" + clip_spec.id + "'; skipped");
      continue;
    }

    const bool is_image = (clip_spec.kind == ClipKind::image || clip_spec.kind == ClipKind::text ||
                           clip_spec.kind == ClipKind::adjustment);
    const bool valid_kind =
        (track_spec.kind == TrackKind::video && track_spec.is_adjustment &&
         clip_spec.kind == ClipKind::adjustment) ||
        (track_spec.kind == TrackKind::video && !track_spec.is_adjustment &&
         (clip_spec.kind == ClipKind::video || clip_spec.kind == ClipKind::image ||
          clip_spec.kind == ClipKind::text)) ||
        (track_spec.kind == TrackKind::audio && clip_spec.kind == ClipKind::audio) ||
        (track_spec.kind == TrackKind::subtitle && clip_spec.kind == ClipKind::text);
    if (!valid_kind) {
      push_warning(warnings, label + ": mismatched clip kind; skipped");
      continue;
    }
    if (clip_spec.timeline_start_ms < 0 ||
        clip_spec.timeline_end_ms <= clip_spec.timeline_start_ms) {
      push_warning(warnings, label + ": invalid timeline window; skipped");
      continue;
    }

    const double speed = is_image ? 1.0 : (clip_spec.speed > 0.0 ? clip_spec.speed : 1.0);
    const bool reversed = is_image ? false : clip_spec.reversed;
    const std::int64_t source_begin = is_image ? 0 : clip_spec.source_in_ms;
    if (!is_image && source_begin < 0) {
      push_warning(warnings, label + ": source.in < 0; skipped");
      continue;
    }

    const std::int64_t dur_ms =
        saturating_sub_i64(clip_spec.timeline_end_ms, clip_spec.timeline_start_ms);
    const Timestamp window_ns = ms_to_ns(dur_ms);
    const double span_value = static_cast<double>(window_ns.count()) * speed;
    constexpr double kTwoPow63 = 9223372036854775808.0;
    if (!(span_value >= 1.0) || !std::isfinite(span_value) || span_value >= kTwoPow63) {
      push_warning(warnings, label + ": timeline window is too short for the given speed; skipped");
      continue;
    }
    const std::int64_t span_ns = safe_round_to_i64(span_value);
    const Timestamp source_in = ms_to_ns(source_begin);
    const Timestamp source_out =
        Timestamp{reversed ? saturating_sub_i64(source_in.count(), span_ns)
                           : saturating_add_i64(source_in.count(), span_ns)};

    ExpandedTrackClip exp;
    exp.spec = &clip_spec;
    exp.spec_index = index;
    exp.orig_start_ms = clip_spec.timeline_start_ms;
    exp.orig_end_ms = clip_spec.timeline_end_ms;
    exp.orig_dur_ms = dur_ms;
    exp.speed = speed;
    exp.reversed = reversed;
    exp.is_image = is_image;
    exp.timeline_start_ms = clip_spec.timeline_start_ms;
    exp.timeline_end_ms = clip_spec.timeline_end_ms;
    exp.source_in = source_in;
    exp.source_out = source_out;
    clip_id_to_idx.emplace(clip_spec.id, out.clips.size());
    out.clips.push_back(exp);
  }

  if (track_spec.transitions.empty()) {
    return out;
  }
  if (track_spec.kind != TrackKind::video) {
    push_warning(warnings, "track '" + track_spec.id +
                               "': transitions are only supported on video tracks; ignored");
    return out;
  }

  std::vector<ExpandedTransition> candidates;
  candidates.reserve(track_spec.transitions.size());
  std::vector<std::optional<std::size_t>> right_tr_for_clip(out.clips.size(), std::nullopt);
  std::vector<std::optional<std::size_t>> left_tr_for_clip(out.clips.size(), std::nullopt);

  for (const DraftTransition& tr : track_spec.transitions) {
    const std::string label = "track '" + track_spec.id + "' transition '" + tr.id + "'";
    if (tr.id.empty()) {
      push_warning(warnings, "track '" + track_spec.id + "' transition: empty id; skipped");
      continue;
    }
    if (!seen_global_transition_ids.insert(tr.id).second) {
      push_warning(warnings, label + ": duplicate id; skipped");
      continue;
    }
    if (tr.duration_ms <= 0) {
      push_warning(warnings, label + ": duration must be > 0; skipped");
      continue;
    }
    const auto from_it = clip_id_to_idx.find(tr.from_clip);
    const auto to_it = clip_id_to_idx.find(tr.to_clip);
    if (from_it == clip_id_to_idx.end() || to_it == clip_id_to_idx.end()) {
      push_warning(warnings, label + ": from_clip or to_clip not found on track; skipped");
      continue;
    }
    const std::size_t from_idx = from_it->second;
    const std::size_t to_idx = to_it->second;
    if (from_idx == to_idx) {
      push_warning(warnings, label + ": from_clip and to_clip must differ; skipped");
      continue;
    }
    if (out.clips[from_idx].orig_end_ms != out.clips[to_idx].orig_start_ms) {
      push_warning(warnings, label + ": from_clip and to_clip are not logically adjacent; skipped");
      continue;
    }
    if (right_tr_for_clip[from_idx].has_value() || left_tr_for_clip[to_idx].has_value()) {
      push_warning(warnings, label + ": duplicate transition on clip boundary; skipped");
      continue;
    }

    double alignment = 0.5;
    if (!std::isfinite(tr.alignment)) {
      push_warning(warnings, label + ": non-finite alignment; using 0.5");
    } else {
      if (tr.alignment < 0.0 || tr.alignment > 1.0) {
        push_warning(warnings, label + ": alignment clamped to [0, 1]");
      }
      alignment = std::clamp(tr.alignment, 0.0, 1.0);
    }

    ExpandedTransition et;
    et.spec = &tr;
    et.from_idx = from_idx;
    et.to_idx = to_idx;
    et.alignment = alignment;

    if (tr.layout == TransitionLayout::ripple) {
      const std::int64_t max_dur =
          std::min(out.clips[from_idx].orig_dur_ms, out.clips[to_idx].orig_dur_ms);
      std::int64_t eff = tr.duration_ms;
      if (eff > max_dur) {
        push_warning(warnings, label + ": ripple duration " + std::to_string(eff) +
                                   "ms exceeds adjacent clip duration; clamped to " +
                                   std::to_string(max_dur) + "ms");
        eff = max_dur;
      }
      et.effective_dur_ms = eff;
    } else {
      std::int64_t pre = safe_round_to_i64(static_cast<double>(tr.duration_ms) * alignment);
      pre = std::clamp<std::int64_t>(pre, 0, tr.duration_ms);
      std::int64_t post = saturating_sub_i64(tr.duration_ms, pre);
      if (pre > out.clips[from_idx].orig_dur_ms) {
        push_warning(warnings, label + ": handle pre window exceeds from_clip duration; clamped");
        pre = out.clips[from_idx].orig_dur_ms;
      }
      if (post > out.clips[to_idx].orig_dur_ms) {
        push_warning(warnings, label + ": handle post window exceeds to_clip duration; clamped");
        post = out.clips[to_idx].orig_dur_ms;
      }
      et.pre_ms = pre;
      et.post_ms = post;
      et.effective_dur_ms = saturating_add_i64(pre, post);
    }

    if (et.effective_dur_ms <= 0) {
      push_warning(warnings, label + ": effective duration <= 0; skipped");
      continue;
    }

    const std::size_t cand_idx = candidates.size();
    candidates.push_back(et);
    right_tr_for_clip[from_idx] = cand_idx;
    left_tr_for_clip[to_idx] = cand_idx;
  }

  // 防单轨 3 路交叠：同一片段左右两端同时存在转场时，按比例裁剪使两交叠区互不侵占。
  for (std::size_t i = 0; i < out.clips.size(); ++i) {
    const std::optional<std::size_t> left_opt = left_tr_for_clip[i];
    const std::optional<std::size_t> right_opt = right_tr_for_clip[i];
    if (!left_opt.has_value() || !right_opt.has_value()) {
      continue;
    }
    ExpandedTransition& left_tr = candidates[*left_opt];
    ExpandedTransition& right_tr = candidates[*right_opt];
    const std::int64_t consume_l =
        (left_tr.spec->layout == TransitionLayout::ripple) ? left_tr.effective_dur_ms : left_tr.post_ms;
    const std::int64_t consume_r =
        (right_tr.spec->layout == TransitionLayout::ripple) ? right_tr.effective_dur_ms : right_tr.pre_ms;
    const std::int64_t avail = out.clips[i].orig_dur_ms;
    if (saturating_add_i64(consume_l, consume_r) > avail) {
      push_warning(warnings, "track '" + track_spec.id + "' clip '" + out.clips[i].spec->id +
                                 "': adjacent transitions overlap; clamped to prevent 3-way overlap");
      const double total = static_cast<double>(consume_l) + static_cast<double>(consume_r);
      const std::int64_t new_l = std::clamp<std::int64_t>(
          safe_round_to_i64(std::floor(static_cast<double>(avail) *
                                       static_cast<double>(consume_l) / total)),
          0, avail);
      const std::int64_t new_r = saturating_sub_i64(avail, new_l);
      if (left_tr.spec->layout == TransitionLayout::ripple) {
        left_tr.effective_dur_ms = new_l;
      } else {
        left_tr.post_ms = new_l;
        left_tr.effective_dur_ms = saturating_add_i64(left_tr.pre_ms, left_tr.post_ms);
      }
      if (right_tr.spec->layout == TransitionLayout::ripple) {
        right_tr.effective_dur_ms = new_r;
      } else {
        right_tr.pre_ms = new_r;
        right_tr.effective_dur_ms = saturating_add_i64(right_tr.pre_ms, right_tr.post_ms);
      }
    }
  }

  // 按原始剪辑点升序应用展开，确保 ripple 偏移与 handle 窗口完全确定。
  std::stable_sort(candidates.begin(), candidates.end(),
                   [&](const ExpandedTransition& a, const ExpandedTransition& b) {
                     if (out.clips[a.from_idx].orig_end_ms != out.clips[b.from_idx].orig_end_ms) {
                       return out.clips[a.from_idx].orig_end_ms < out.clips[b.from_idx].orig_end_ms;
                     }
                     return a.from_idx < b.from_idx;
                   });

  for (const ExpandedTransition& et : candidates) {
    if (et.effective_dur_ms <= 0) {
      push_warning(warnings, "track '" + track_spec.id + "' transition '" + et.spec->id +
                                 "': clamped to 0ms; skipped");
      continue;
    }

    ExpandedTrackClip& from = out.clips[et.from_idx];
    ExpandedTrackClip& to = out.clips[et.to_idx];
    if (et.spec->layout == TransitionLayout::ripple) {
      const std::int64_t to_orig_start = to.orig_start_ms;
      for (std::size_t k = 0; k < out.clips.size(); ++k) {
        if (k == et.to_idx || (k != et.from_idx && out.clips[k].orig_start_ms >= to_orig_start)) {
          out.clips[k].timeline_start_ms = std::max<std::int64_t>(
              0, saturating_sub_i64(out.clips[k].timeline_start_ms, et.effective_dur_ms));
          out.clips[k].timeline_end_ms = std::max<std::int64_t>(
              saturating_add_i64(out.clips[k].timeline_start_ms, 1),
              saturating_sub_i64(out.clips[k].timeline_end_ms, et.effective_dur_ms));
        }
      }
    } else {
      const auto merge_overflow = [](core::EdgeOverflowPolicy current,
                                     core::EdgeOverflowPolicy incoming) noexcept {
        return incoming != core::EdgeOverflowPolicy::transparent ? incoming : current;
      };
      if (et.post_ms > 0) {
        from.timeline_end_ms = saturating_add_i64(from.timeline_end_ms, et.post_ms);
        const Timestamp post_ns = ms_to_ns(et.post_ms);
        if (from.is_image) {
          from.source_out = Timestamp{saturating_add_i64(from.source_out.count(), post_ns.count())};
        } else {
          const double signed_rate = from.reversed ? -from.speed : from.speed;
          const std::int64_t delta_ns =
              safe_round_to_i64(static_cast<double>(post_ns.count()) * signed_rate);
          from.source_out = Timestamp{saturating_add_i64(from.source_out.count(), delta_ns)};
        }
        from.overflow_policy = merge_overflow(from.overflow_policy, et.spec->overflow);
      }
      if (et.pre_ms > 0) {
        to.timeline_start_ms = saturating_sub_i64(to.timeline_start_ms, et.pre_ms);
        const Timestamp pre_ns = ms_to_ns(et.pre_ms);
        if (to.is_image) {
          to.source_out = Timestamp{saturating_add_i64(to.source_out.count(), pre_ns.count())};
        } else {
          const double signed_rate = to.reversed ? -to.speed : to.speed;
          const std::int64_t delta_ns =
              safe_round_to_i64(static_cast<double>(pre_ns.count()) * signed_rate);
          to.source_in = Timestamp{saturating_sub_i64(to.source_in.count(), delta_ns)};
        }
        to.overflow_policy = merge_overflow(to.overflow_policy, et.spec->overflow);
      }
    }

    // 伴随音频自动施加不低于转场时长的交叉淡入/淡出底线，保证音画同步与零爆音。
    if (!from.is_image && from.spec->has_audio) {
      from.transition_fade_out_ms = std::max(from.transition_fade_out_ms, et.effective_dur_ms);
    }
    if (!to.is_image && to.spec->has_audio) {
      to.transition_fade_in_ms = std::max(to.transition_fade_in_ms, et.effective_dur_ms);
    }
    out.transitions.push_back(et);
  }

  return out;
}

core::AnimatedEffectParams compile_animated_effect_params(const DraftEffectParams& dep) {
  core::AnimatedEffectParams out;
  out.bypass = dep.bypass;
  out.args.reserve(dep.args.size());
  for (const auto& [name, val] : dep.args) {
    out.args.push_back(core::NamedAnimParam{name, val});
  }
  return out;
}

std::string format_scoped_registry_key(std::string_view key) {
  std::string out;
  out.reserve(key.size());
  for (const char ch : key) {
    if (ch == '\0') {
      if (!out.empty()) {
        out.push_back('/');
      }
    } else {
      out.push_back(ch);
    }
  }
  return out;
}

void populate_track_audio_params(EffectParams& out, TrackId track_id, const DraftTrackParams& tp) {
  if (tp.volume != core::AnimTrack<double>(1.0) || tp.mute) {
    out.set_track_audio(track_id, core::AnimatedTrackAudioParams{tp.volume, tp.mute});
  }
}

void populate_clip_effect_params(EffectParams& out, TrackId track_id, ClipId clip_id,
                                 TrackKind track_kind, const DraftClipParams& cp,
                                 const DraftCanvas& canvas, bool is_image,
                                 std::int64_t effective_fade_in_ms,
                                 std::int64_t effective_fade_out_ms) {
  if ((track_kind == TrackKind::video || track_kind == TrackKind::subtitle) &&
      clip_has_visual_override(cp)) {
    out.set(track_id, clip_id, compile_animated_layer_params(cp, canvas));
  }
  const bool need_clip_audio_entry =
      !is_image &&
      (clip_has_audio_override(cp) || effective_fade_in_ms > 0 || effective_fade_out_ms > 0);
  if (need_clip_audio_entry) {
    out.set_clip_audio(track_id, clip_id,
                       core::AnimatedClipAudioParams{cp.volume, cp.mute, effective_fade_in_ms,
                                                     effective_fade_out_ms});
  }
}

void populate_effect_entry(EffectParams& out, EffectId effect_id, const DraftEffectParams& dep) {
  if (dep != DraftEffectParams{}) {
    out.set_effect(effect_id, compile_animated_effect_params(dep));
  }
}

std::vector<core::ClipEffectSpec> compile_draft_effect_list(
    const std::vector<DraftClipEffect>& effects, const std::string& owner_label,
    bool allow_local_span, const std::unordered_set<std::string>& seen_asset_ids,
    const DraftParams& params, DraftIdRegistry& registry, LoadResult& result) {
  std::vector<core::ClipEffectSpec> compiled_fx;
  compiled_fx.reserve(effects.size());
  for (const DraftClipEffect& fx : effects) {
    if (fx.id.empty() || fx.asset_id.empty()) {
      continue;
    }
    const EffectId effect_id = registry.intern_effect(fx.id);
    result.effect_ids.emplace(fx.id, effect_id);

    AssetId package_asset_id = 0;
    if (const auto opened_it = result.assets.find(fx.asset_id);
        opened_it != result.assets.end()) {
      package_asset_id = opened_it->second;
    } else if (seen_asset_ids.count(fx.asset_id) > 0U) {
      result.warnings.push_back(owner_label + " effect '" + fx.id + "': effect package asset '" +
                                fx.asset_id + "' is unavailable; skipped");
      continue;
    } else {
      package_asset_id = registry.intern_asset(fx.asset_id);
      result.asset_bindings.emplace(
          package_asset_id,
          DraftAssetBinding{package_asset_id, fx.asset_id, /*resolved_path=*/{},
                            /*is_logical_effect_package=*/true, /*logical_id=*/fx.asset_id});
      result.logical_effect_packages.emplace(package_asset_id, fx.asset_id);
    }

    core::ClipEffectSpec spec;
    spec.kind = "yafx";
    spec.instance_id = effect_id;
    spec.package_asset_id = package_asset_id;
    if (allow_local_span) {
      spec.span_start = fx.start;
      spec.span_end = fx.end;
    }
    compiled_fx.push_back(std::move(spec));
    populate_effect_entry(result.effect_params, effect_id, params.effect_params(fx.id));
  }
  return compiled_fx;
}

bool has_non_default_track_modifier(const core::TrackModifierSpec& mod) noexcept {
  return mod.is_adjustment_layer || mod.is_guide_track || mod.matte_source_track.has_value() ||
         !mod.adjustment_effects.empty() || !mod.transitions.empty() ||
         !mod.transition_extra_clips.empty();
}

}  // namespace

// ---------- DraftIdRegistry ----------

AssetId DraftIdRegistry::intern_asset(std::string_view asset_id) {
  std::string key(asset_id);
  if (const auto it = assets_.find(key); it != assets_.end()) {
    return it->second;
  }
  const AssetId id = next_asset_id_++;
  assets_.emplace(std::move(key), id);
  return id;
}

TrackId DraftIdRegistry::intern_track(std::string_view scoped_track_key) {
  std::string key(scoped_track_key);
  if (const auto it = tracks_.find(key); it != tracks_.end()) {
    return it->second;
  }
  const TrackId id = next_track_id_++;
  tracks_.emplace(std::move(key), id);
  return id;
}

ClipId DraftIdRegistry::intern_clip(std::string_view scoped_clip_key) {
  std::string key(scoped_clip_key);
  if (const auto it = clips_.find(key); it != clips_.end()) {
    return it->second;
  }
  const ClipId id = next_clip_id_++;
  clips_.emplace(std::move(key), id);
  return id;
}

EffectId DraftIdRegistry::intern_effect(std::string_view effect_id) {
  std::string key(effect_id);
  if (const auto it = effects_.find(key); it != effects_.end()) {
    return it->second;
  }
  const EffectId id = next_effect_id_++;
  effects_.emplace(std::move(key), id);
  return id;
}

std::optional<AssetId> DraftIdRegistry::find_asset(std::string_view asset_id) const {
  const auto it = assets_.find(std::string(asset_id));
  return it == assets_.end() ? std::nullopt : std::optional<AssetId>(it->second);
}

std::optional<TrackId> DraftIdRegistry::find_track(std::string_view scoped_track_key) const {
  const auto it = tracks_.find(std::string(scoped_track_key));
  return it == tracks_.end() ? std::nullopt : std::optional<TrackId>(it->second);
}

std::optional<ClipId> DraftIdRegistry::find_clip(std::string_view scoped_clip_key) const {
  const auto it = clips_.find(std::string(scoped_clip_key));
  return it == clips_.end() ? std::nullopt : std::optional<ClipId>(it->second);
}

std::optional<EffectId> DraftIdRegistry::find_effect(std::string_view effect_id) const {
  const auto it = effects_.find(std::string(effect_id));
  return it == effects_.end() ? std::nullopt : std::optional<EffectId>(it->second);
}

std::optional<std::string> DraftIdRegistry::find_asset_name(AssetId id) const {
  for (const auto& [name, mapped] : assets_) {
    if (mapped == id) {
      return name;
    }
  }
  return std::nullopt;
}

std::optional<std::string> DraftIdRegistry::find_track_name(TrackId id) const {
  for (const auto& [key, mapped] : tracks_) {
    if (mapped == id) {
      return format_scoped_registry_key(key);
    }
  }
  return std::nullopt;
}

std::optional<std::string> DraftIdRegistry::find_clip_name(ClipId id) const {
  for (const auto& [key, mapped] : clips_) {
    if (mapped == id) {
      return format_scoped_registry_key(key);
    }
  }
  return std::nullopt;
}

std::optional<std::string> DraftIdRegistry::find_effect_name(EffectId id) const {
  for (const auto& [name, mapped] : effects_) {
    if (mapped == id) {
      return name;
    }
  }
  return std::nullopt;
}

std::string DraftIdRegistry::make_track_key(std::string_view scope, std::string_view track_id) {
  if (scope.empty()) {
    return std::string(track_id);
  }
  std::string key;
  key.reserve(scope.size() + 1U + track_id.size());
  key.append(scope);
  key.push_back('\0');
  key.append(track_id);
  return key;
}

std::string DraftIdRegistry::make_clip_key(std::string_view scope, std::string_view track_id,
                                           std::string_view clip_id) {
  std::string key;
  key.reserve((scope.empty() ? 0U : scope.size() + 1U) + track_id.size() + 1U + clip_id.size());
  if (!scope.empty()) {
    key.append(scope);
    key.push_back('\0');
  }
  key.append(track_id);
  key.push_back('\0');
  key.append(clip_id);
  return key;
}

// ---------- compile_draft / build_effect_params / draft_audio_params_equal / load_draft ----------

Expected<LoadResult> compile_draft(const DraftDocument& document, const PathResolver& paths,
                                   AssetOpener& opener, DraftIdRegistry* id_registry) {
  if (!document.media || !document.topology) {
    return ErrorCode::invalid_argument;
  }
  const DraftMediaSpec& media = *document.media;
  const DraftTopology& topology = *document.topology;
  const DraftParams empty_params{};
  const DraftParams& params = document.params ? *document.params : empty_params;

  if (media.canvas.width == 0U || media.canvas.height == 0U) {
    return ErrorCode::invalid_argument;
  }

  LoadResult result;
  result.document = document;
  result.canvas_width = media.canvas.width;
  result.canvas_height = media.canvas.height;

  DraftIdRegistry local_registry;
  DraftIdRegistry& registry = id_registry != nullptr ? *id_registry : local_registry;

  // L3：解析素材相对路径并打开素材。
  std::unordered_set<std::string> seen_asset_ids;
  for (const auto& [asset_key, asset] : media.assets) {
    const std::string& id = asset.id.empty() ? asset_key : asset.id;
    if (id.empty()) {
      result.warnings.push_back("asset: empty id; skipped");
      continue;
    }
    if (!seen_asset_ids.insert(id).second) {
      result.warnings.push_back("asset '" + id + "': duplicate id; skipped");
      continue;
    }
    const auto resolved = paths.resolve(asset.path);
    if (!resolved) {
      result.warnings.push_back("asset '" + id + "': path must be a relative POSIX path");
      continue;
    }
    if (asset.kind == AssetKind::media) {
      const core::Status opened = opener.open(id, resolved.value());
      if (!opened.ok()) {
        result.warnings.push_back("asset '" + id + "': cannot open '" + resolved.value() + "'");
        continue;
      }
    }
    const AssetId runtime_id = registry.intern_asset(id);
    result.assets.emplace(id, runtime_id);
    result.asset_paths.emplace(runtime_id, resolved.value());
    result.asset_bindings.emplace(
        runtime_id, DraftAssetBinding{runtime_id, id, resolved.value(),
                                      /*is_logical_effect_package=*/false, /*logical_id=*/{}});
    DraftAssetIdtBinding binding;
    bool has_binding = false;
    if (asset.idt.has_value() && !asset.idt->lut_path.empty()) {
      const auto resolved_lut = paths.resolve(asset.idt->lut_path);
      if (!resolved_lut) {
        result.warnings.push_back("asset '" + id + "'.idt.lut: path must be a relative POSIX path");
      } else {
        binding.resolved_lut_path = resolved_lut.value();
        binding.output_transfer = asset.idt->output_transfer;
        binding.output_primaries = asset.idt->output_primaries;
        has_binding = true;
      }
    }
    if (asset.color_override.has_value() && !asset.color_override->empty()) {
      binding.color_override = asset.color_override;
      has_binding = true;
    }
    if (has_binding) {
      result.asset_idts.emplace(runtime_id, std::move(binding));
    }
  }

  // L2 + L1：编译轨道、片段、声明式转场展开与参数快照。
  struct WholeTrackAdjustmentPending {
    TrackId track = 0;
    std::string track_id_str;
    std::uint32_t layer = 0;
  };
  std::vector<WholeTrackAdjustmentPending> whole_track_adjustments;
  Timestamp max_video_clip_end{0};

  std::unordered_set<std::string> seen_track_ids;
  std::unordered_set<std::string> seen_transition_ids;
  std::unordered_set<TrackId> adjustment_track_set;
  std::vector<const DraftTrack*> accepted_tracks;
  accepted_tracks.reserve(topology.tracks.size());

  for (std::size_t track_idx = 0; track_idx < topology.tracks.size(); ++track_idx) {
    const DraftTrack& track_spec = topology.tracks[track_idx];
    if (track_spec.id.empty()) {
      result.warnings.push_back("track: empty id; skipped");
      continue;
    }
    if (!seen_track_ids.insert(track_spec.id).second) {
      result.warnings.push_back("track '" + track_spec.id + "': duplicate id; skipped");
      continue;
    }
    accepted_tracks.push_back(&track_spec);

    const TrackId track =
        registry.intern_track(DraftIdRegistry::make_track_key({}, track_spec.id));
    result.track_ids.emplace(track_spec.id, track);
    result.track_kinds.emplace(track, track_spec.kind);
    result.track_order.push_back(track);

    if (track_spec.kind == TrackKind::video) {
      if (track_spec.is_guide && !track_spec.is_adjustment) {
        result.track_modifiers[track].is_guide_track = true;
      }
      if (track_spec.is_adjustment) {
        adjustment_track_set.insert(track);
        core::TrackModifierSpec& mod = result.track_modifiers[track];
        mod.is_adjustment_layer = true;
        if (!track_spec.effects.empty()) {
          mod.adjustment_effects = compile_draft_effect_list(
              track_spec.effects, "track '" + track_spec.id + "'", /*allow_local_span=*/false,
              seen_asset_ids, params, registry, result);
        }
      }
    }

    const DraftTrackParams& tp = params.track_params(track_spec.id);
    populate_track_audio_params(result.effect_params, track, tp);
    const bool track_static_zero = (tp.volume.is_constant() && tp.volume.constant <= 0.0);
    const double raw_track_vol = tp.volume.is_constant() ? tp.volume.constant : 1.0;
    const float track_volume = (!std::isfinite(raw_track_vol) || raw_track_vol <= 0.0)
                                   ? 0.0F
                                   : static_cast<float>(raw_track_vol);

    const TrackExpansionResult expanded =
        expand_track_clips_and_transitions(track_spec, seen_transition_ids, &result.warnings);

    if (track_spec.kind == TrackKind::video && track_spec.is_adjustment && expanded.clips.empty() &&
        !track_spec.effects.empty()) {
      whole_track_adjustments.push_back(
          WholeTrackAdjustmentPending{track, track_spec.id, static_cast<std::uint32_t>(track_idx)});
    }

    std::vector<ClipId> expanded_clip_ids(expanded.clips.size(), ClipId{0});
    for (std::size_t idx = 0; idx < expanded.clips.size(); ++idx) {
      const ExpandedTrackClip& exp = expanded.clips[idx];
      const DraftClip& clip_spec = *exp.spec;
      const std::string label =
          "track '" + track_spec.id + "' clip #" + std::to_string(exp.spec_index);

      const DraftClipParams& cp = params.clip_params(track_spec.id, clip_spec.id);
      const bool is_text = (clip_spec.kind == ClipKind::text);
      const bool is_adjustment_clip = (clip_spec.kind == ClipKind::adjustment);
      if (is_text && !clip_spec.font_asset_id.empty() &&
          result.assets.find(clip_spec.font_asset_id) == result.assets.end()) {
        result.warnings.push_back(label + ": font asset '" + clip_spec.font_asset_id +
                                  "' is unavailable");
      }
      if (is_text && track_spec.kind == TrackKind::subtitle) {
        const ClipId text_clip_id = registry.intern_clip(
            DraftIdRegistry::make_clip_key({}, track_spec.id, clip_spec.id));
        expanded_clip_ids[idx] = text_clip_id;
        populate_clip_effect_params(result.effect_params, track, text_clip_id, track_spec.kind, cp,
                                    media.canvas, /*is_image=*/true, 0, 0);
        continue;
      }

      const auto asset_it = (is_text || is_adjustment_clip)
                                ? result.assets.end()
                                : result.assets.find(clip_spec.asset_id);
      const bool offline = !is_text && !is_adjustment_clip && (asset_it == result.assets.end());
      if (offline) {
        result.warnings.push_back(label + ": asset '" + clip_spec.asset_id +
                                  "' is unavailable; clip kept offline");
      }

      const bool clip_static_zero = (cp.volume.is_constant() && cp.volume.constant <= 0.0);
      const bool strip_audio = exp.is_image ||
                               (clip_spec.kind == ClipKind::video && !clip_spec.has_audio) ||
                               track_static_zero || clip_static_zero;
      float volume = 0.0F;
      if (!strip_audio) {
        const double raw_clip_vol = cp.volume.is_constant() ? cp.volume.constant : 1.0;
        volume = (!std::isfinite(raw_clip_vol) || raw_clip_vol <= 0.0)
                     ? 0.0F
                     : static_cast<float>(raw_clip_vol) * track_volume;
      }
      const std::int64_t effective_fade_in_ms =
          exp.is_image ? 0 : std::max(cp.fade_in_ms, exp.transition_fade_in_ms);
      const std::int64_t effective_fade_out_ms =
          exp.is_image ? 0 : std::max(cp.fade_out_ms, exp.transition_fade_out_ms);
      const Timestamp fade_in =
          effective_fade_in_ms > 0 ? ms_to_ns(effective_fade_in_ms) : Timestamp{0};
      const Timestamp fade_out =
          effective_fade_out_ms > 0 ? ms_to_ns(effective_fade_out_ms) : Timestamp{0};

      Clip clip;
      clip.id = registry.intern_clip(
          DraftIdRegistry::make_clip_key({}, track_spec.id, clip_spec.id));
      clip.track = track;
      clip.asset_id = (offline || is_text || is_adjustment_clip) ? AssetId{0} : asset_it->second;
      clip.layer = clip_spec.layer;
      clip.timeline_start = ms_to_ns(exp.timeline_start_ms);
      clip.source_in = exp.source_in;
      clip.source_out = exp.source_out;
      clip.speed = exp.speed;
      clip.preserve_pitch = exp.is_image ? true : clip_spec.preserve_pitch;
      clip.reversed = exp.reversed;
      clip.volume = exp.is_image ? 0.0F : volume;
      clip.fade_in = exp.is_image ? Timestamp{0} : fade_in;
      clip.fade_out = exp.is_image ? Timestamp{0} : fade_out;
      clip.offline = offline;
      clip.is_image = (clip_spec.kind == ClipKind::image || is_adjustment_clip);
      clip.is_text = is_text;
      clip.overflow_policy = exp.overflow_policy;

      const core::Status added = result.timeline.add_clip(clip);
      if (!added.ok()) {
        result.warnings.push_back(label + ": timeline rejected clip; skipped");
        continue;
      }
      expanded_clip_ids[idx] = clip.id;
      if (track_spec.kind == TrackKind::video && !is_adjustment_clip) {
        max_video_clip_end = std::max(max_video_clip_end, core::clip_end(clip));
      }

      populate_clip_effect_params(result.effect_params, track, clip.id, track_spec.kind, cp,
                                  media.canvas, exp.is_image, effective_fade_in_ms,
                                  effective_fade_out_ms);

      if (track_spec.kind == TrackKind::video && !clip_spec.effects.empty()) {
        std::vector<core::ClipEffectSpec> compiled_fx = compile_draft_effect_list(
            clip_spec.effects, "clip", /*allow_local_span=*/!is_adjustment_clip, seen_asset_ids,
            params, registry, result);
        if (!compiled_fx.empty()) {
          result.clip_effects.emplace(clip.id, std::move(compiled_fx));
        }
      }
    }

    if (!expanded.transitions.empty()) {
      core::TrackModifierSpec& modifier = result.track_modifiers[track];
      modifier.transitions.reserve(expanded.transitions.size());
      for (const ExpandedTransition& et : expanded.transitions) {
        const ClipId from_id = expanded_clip_ids[et.from_idx];
        const ClipId to_id = expanded_clip_ids[et.to_idx];
        if (from_id == 0 || to_id == 0) {
          continue;
        }
        const DraftTransition& tr = *et.spec;
        const EffectId effect_id = registry.intern_effect(tr.id);
        result.effect_ids.emplace(tr.id, effect_id);

        AssetId package_asset_id = 0;
        std::string mode = "hard_cut";
        if (!tr.asset_id.empty()) {
          if (const auto opened_it = result.assets.find(tr.asset_id);
              opened_it != result.assets.end()) {
            package_asset_id = opened_it->second;
            mode = "yafx";
          } else if (seen_asset_ids.count(tr.asset_id) > 0U) {
            result.warnings.push_back("transition '" + tr.id + "': effect package asset '" +
                                      tr.asset_id + "' is unavailable; falling back to hard_cut");
          } else {
            // 未在 L3 assets{} 声明：按逻辑注册 package_id 绑定，交由宿主经 EffectPackageRegistry 解析。
            package_asset_id = registry.intern_asset(tr.asset_id);
            result.asset_bindings.emplace(
                package_asset_id,
                DraftAssetBinding{package_asset_id, tr.asset_id, /*resolved_path=*/{},
                                  /*is_logical_effect_package=*/true, /*logical_id=*/tr.asset_id});
            result.logical_effect_packages.emplace(package_asset_id, tr.asset_id);
            mode = "yafx";
          }
        }

        core::TransitionBindingSpec binding;
        binding.from_clip = from_id;
        binding.to_clip = to_id;
        binding.instance_id = effect_id;
        binding.package_asset_id = package_asset_id;
        binding.mode = std::move(mode);
        modifier.transitions.push_back(std::move(binding));

        populate_effect_entry(result.effect_params, effect_id, params.effect_params(tr.id));
      }
    }

    if (const auto mod_it = result.track_modifiers.find(track);
        mod_it != result.track_modifiers.end() && !has_non_default_track_modifier(mod_it->second)) {
      result.track_modifiers.erase(mod_it);
    }
  }

  // 整轨生效调节层兜底：当 adjustment: true 轨道声明了轨道级 effects 但未放置显式区间 clips 时，
  // 自动生成覆盖整个视频有效时长 [0, max_video_clip_end) 的占位区间片段。
  if (max_video_clip_end > Timestamp{0}) {
    for (const WholeTrackAdjustmentPending& pending_adj : whole_track_adjustments) {
      Clip synthetic_adj;
      synthetic_adj.id = registry.intern_clip(
          DraftIdRegistry::make_clip_key({}, pending_adj.track_id_str, "__track_adjustment__"));
      synthetic_adj.track = pending_adj.track;
      synthetic_adj.asset_id = AssetId{0};
      synthetic_adj.layer = pending_adj.layer;
      synthetic_adj.timeline_start = Timestamp{0};
      synthetic_adj.source_in = Timestamp{0};
      synthetic_adj.source_out = max_video_clip_end;
      synthetic_adj.speed = 1.0;
      synthetic_adj.is_image = true;
      static_cast<void>(result.timeline.add_clip(synthetic_adj));
    }
  }

  // 二次扫描绑定跨轨遮罩（支持下方轨道前向引用上方轨道）并做防环校验。
  std::unordered_map<TrackId, TrackId> matte_edges;
  for (const DraftTrack* track_ptr : accepted_tracks) {
    const DraftTrack& track_spec = *track_ptr;
    if (track_spec.kind != TrackKind::video || track_spec.is_adjustment ||
        !track_spec.matte.has_value() || track_spec.matte->track_id.empty()) {
      continue;
    }
    const TrackId src_track = result.track_ids.at(track_spec.id);
    if (track_spec.matte->track_id == track_spec.id) {
      result.warnings.push_back("track '" + track_spec.id +
                                "'.matte: self-matte is not allowed; ignored");
      continue;
    }
    const auto target_it = result.track_ids.find(track_spec.matte->track_id);
    if (target_it == result.track_ids.end()) {
      result.warnings.push_back("track '" + track_spec.id + "'.matte: target track '" +
                                track_spec.matte->track_id + "' not found; ignored");
      continue;
    }
    const TrackId dst_track = target_it->second;
    if (result.track_kinds[dst_track] != TrackKind::video) {
      result.warnings.push_back("track '" + track_spec.id + "'.matte: target track '" +
                                track_spec.matte->track_id + "' is not a video track; ignored");
      continue;
    }
    if (adjustment_track_set.count(dst_track) > 0U) {
      result.warnings.push_back("track '" + track_spec.id + "'.matte: target track '" +
                                track_spec.matte->track_id + "' is an adjustment track; ignored");
      continue;
    }

    // 检查加入 src_track -> dst_track 是否产生有向环路。
    bool creates_cycle = false;
    TrackId walk = dst_track;
    for (std::size_t step = 0; step <= matte_edges.size() + 1U; ++step) {
      if (walk == src_track) {
        creates_cycle = true;
        break;
      }
      const auto next_it = matte_edges.find(walk);
      if (next_it == matte_edges.end()) {
        break;
      }
      walk = next_it->second;
    }
    if (creates_cycle) {
      result.warnings.push_back("track '" + track_spec.id +
                                "'.matte: circular matte dependency detected; ignored");
      continue;
    }

    matte_edges.emplace(src_track, dst_track);
    core::TrackModifierSpec& mod = result.track_modifiers[src_track];
    mod.matte_source_track = dst_track;
    mod.matte_source_port = track_spec.matte->port;
    mod.matte_mode = track_spec.matte->mode;
  }

  return Expected<LoadResult>(std::move(result));
}

EffectParams build_effect_params(const DraftDocument& document,
                                 const DraftIdRegistry& id_registry) {
  EffectParams out;
  if (!document.media || !document.topology || !document.params) {
    return out;
  }
  const DraftCanvas& canvas = document.media->canvas;
  const DraftTopology& topology = *document.topology;
  const DraftParams& params = *document.params;

  std::unordered_set<std::string> seen_track_ids;
  std::unordered_set<std::string> seen_transition_ids;
  for (const DraftTrack& track_spec : topology.tracks) {
    if (track_spec.id.empty() || !seen_track_ids.insert(track_spec.id).second) {
      continue;
    }
    const auto track_id = id_registry.find_track(DraftIdRegistry::make_track_key({}, track_spec.id));
    if (!track_id) {
      continue;
    }
    const TrackId resolved_track_id = *track_id;
    populate_track_audio_params(out, resolved_track_id, params.track_params(track_spec.id));

    const TrackExpansionResult expanded =
        expand_track_clips_and_transitions(track_spec, seen_transition_ids, nullptr);
    for (const ExpandedTrackClip& exp : expanded.clips) {
      const DraftClip& clip_spec = *exp.spec;
      const DraftClipParams& cp = params.clip_params(track_spec.id, clip_spec.id);
      const auto clip_id =
          id_registry.find_clip(DraftIdRegistry::make_clip_key({}, track_spec.id, clip_spec.id));
      if (!clip_id) {
        continue;
      }
      const ClipId resolved_clip_id = *clip_id;
      const std::int64_t effective_fade_in_ms =
          exp.is_image ? 0 : std::max(cp.fade_in_ms, exp.transition_fade_in_ms);
      const std::int64_t effective_fade_out_ms =
          exp.is_image ? 0 : std::max(cp.fade_out_ms, exp.transition_fade_out_ms);
      populate_clip_effect_params(out, resolved_track_id, resolved_clip_id, track_spec.kind, cp,
                                  canvas, exp.is_image, effective_fade_in_ms,
                                  effective_fade_out_ms);
    }
  }

  for (const auto& [effect_key, dep] : params.effects) {
    const auto effect_id = id_registry.find_effect(effect_key);
    if (!effect_id) {
      continue;
    }
    populate_effect_entry(out, *effect_id, dep);
  }
  return out;
}

bool draft_audio_params_equal(const DraftDocument& prev, const DraftDocument& next) noexcept try {
  const DraftParams empty_params{};
  const DraftParams& p = prev.params ? *prev.params : empty_params;
  const DraftParams& n = next.params ? *next.params : empty_params;
  const auto track_audio_eq = [](const DraftTrackParams& a, const DraftTrackParams& b) noexcept {
    return a.volume == b.volume && a.mute == b.mute;
  };
  for (const auto& [key, a] : p.tracks) {
    if (!track_audio_eq(a, n.track_params(key))) {
      return false;
    }
  }
  for (const auto& [key, b] : n.tracks) {
    if (!track_audio_eq(p.track_params(key), b)) {
      return false;
    }
  }
  const auto clip_audio_eq = [](const DraftClipParams& a, const DraftClipParams& b) noexcept {
    return a.volume == b.volume && a.mute == b.mute && a.fade_in_ms == b.fade_in_ms &&
           a.fade_out_ms == b.fade_out_ms;
  };
  for (const auto& [key, a] : p.clips) {
    if (!clip_audio_eq(a, n.clip_params(key.first, key.second))) {
      return false;
    }
  }
  for (const auto& [key, b] : n.clips) {
    if (!clip_audio_eq(p.clip_params(key.first, key.second), b)) {
      return false;
    }
  }
  return true;
} catch (...) {
  return false;
}

Expected<LoadResult> load_draft(std::string_view text, const PathResolver& paths,
                                AssetOpener& opener, DraftIdRegistry* id_registry) {
  auto parsed = parse_draft(text);
  if (!parsed) {
    return parsed.error();
  }
  auto compiled = compile_draft(parsed.value().document, paths, opener, id_registry);
  if (!compiled) {
    return compiled.error();
  }
  std::vector<std::string> merged_warnings = std::move(parsed.value().warnings);
  merged_warnings.insert(merged_warnings.end(),
                         std::make_move_iterator(compiled.value().warnings.begin()),
                         std::make_move_iterator(compiled.value().warnings.end()));
  compiled.value().warnings = std::move(merged_warnings);
  return compiled;
}

}  // namespace yacut::draft
