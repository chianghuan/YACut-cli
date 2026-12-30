// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/draft/draft_validator_internal.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace yacut::draft::validator_detail {

namespace {

struct ClipTimelineRange {
  bool has_start = false;
  std::int64_t start_ms = 0;
  bool has_end = false;
  std::int64_t end_ms = 0;
};

ClipTimelineRange validate_clip_timeline(const json& clip_obj, const std::string& clip_ptr,
                                         ValidatorContext& ctx) {
  ClipTimelineRange range;
  const json* tl_f = find_field(clip_obj, "timeline");
  const std::string tl_ptr = join_ptr(clip_ptr, "timeline");
  if (tl_f == nullptr || !tl_f->is_object()) {
    ctx.add_error(tl_ptr, "INVALID_TIMELINE",
                  "Clip 'timeline' must be an object with integer start and end.",
                  "Add \"timeline\": {\"start\": 0, \"end\": 3000}.");
    return range;
  }

  static constexpr std::array<std::string_view, 2> kTimelineFields = {"start", "end"};
  validate_known_fields(*tl_f, tl_ptr, kTimelineFields, ctx,
                        "Allowed timeline fields are 'start' and 'end' (integer ms).");

  const json* s_f = find_field(*tl_f, "start");
  const auto parsed_s = (s_f != nullptr) ? as_i64(*s_f) : std::nullopt;
  if (!parsed_s.has_value() || *parsed_s < 0) {
    ctx.add_error(join_ptr(tl_ptr, "start"), "INVALID_TIMELINE_START",
                  "timeline.start must be a non-negative integer (ms).",
                  "Set start >= 0.");
  } else {
    range.has_start = true;
    range.start_ms = *parsed_s;
  }

  const json* e_f = find_field(*tl_f, "end");
  const auto parsed_e = (e_f != nullptr) ? as_i64(*e_f) : std::nullopt;
  if (!parsed_e.has_value()) {
    ctx.add_error(join_ptr(tl_ptr, "end"), "INVALID_TIMELINE_END",
                  "timeline.end must be an integer (ms).",
                  "Set end > start.");
    return range;
  }
  range.has_end = true;
  range.end_ms = *parsed_e;
  if (range.has_start && range.end_ms <= range.start_ms) {
    ctx.add_error(join_ptr(tl_ptr, "end"), "INVALID_TIMELINE_END",
                  "timeline.end (" + std::to_string(range.end_ms) +
                      ") must be strictly greater than timeline.start (" +
                      std::to_string(range.start_ms) + ").",
                  "Increase timeline.end so end > start.");
  }
  return range;
}

double validate_clip_media_playback(const json& clip_obj, const std::string& clip_ptr,
                                    ValidatorContext& ctx) {
  const json* src_f = find_field(clip_obj, "source");
  const std::string src_ptr = join_ptr(clip_ptr, "source");
  if (src_f == nullptr || !src_f->is_object()) {
    ctx.add_error(src_ptr, "INVALID_SOURCE",
                  "Video/audio clip must provide a 'source' object with 'in'.",
                  "Add \"source\": {\"in\": 0}.");
  } else {
    static constexpr std::array<std::string_view, 2> kSourceFields = {"in", "out"};
    validate_known_fields(*src_f, src_ptr, kSourceFields, ctx,
                          "Allowed source fields: 'in' (integer ms; omit 'out').");
    const json* in_f = find_field(*src_f, "in");
    const auto in_val = (in_f != nullptr) ? as_i64(*in_f) : std::nullopt;
    if (!in_val.has_value() || *in_val < 0) {
      ctx.add_error(join_ptr(src_ptr, "in"), "INVALID_SOURCE_IN",
                    "source.in must be a non-negative integer (ms).",
                    "Set source.in >= 0.");
    }
  }

  double speed = 1.0;
  if (const json* spd_f = find_field(clip_obj, "speed"); spd_f != nullptr) {
    if (!spd_f->is_number()) {
      ctx.add_error(join_ptr(clip_ptr, "speed"), "INVALID_SPEED",
                    "Clip 'speed' must be a positive number.",
                    "Use a positive speed such as 0.5, 1.0, or 2.0.");
    } else {
      const double raw_spd = spd_f->get<double>();
      if (!std::isfinite(raw_spd) || raw_spd <= 0.0) {
        ctx.add_error(join_ptr(clip_ptr, "speed"), "INVALID_SPEED",
                      "Clip 'speed' must be a finite number strictly greater than 0.",
                      "Use a positive speed (recommended [0.25, 4.0]).");
      } else {
        speed = raw_spd;
        if (speed < 0.25 || speed > 4.0) {
          ctx.add_warning(join_ptr(clip_ptr, "speed"), "SPEED_OUT_OF_RECOMMENDED_RANGE",
                          "Clip 'speed' (" + std::to_string(speed) +
                              ") is outside the recommended range [0.25, 4.0].",
                          "Keep speed within [0.25, 4.0] for optimal audio stretching and decoding.");
        }
      }
    }
  }

  if (const json* rev_f = find_field(clip_obj, "reversed");
      rev_f != nullptr && !rev_f->is_boolean()) {
    ctx.add_error(join_ptr(clip_ptr, "reversed"), "INVALID_BOOLEAN_FIELD",
                  "Clip 'reversed' must be a boolean.", "Set true or false.");
  }
  if (const json* pp_f = find_field(clip_obj, "preserve_pitch");
      pp_f != nullptr && !pp_f->is_boolean()) {
    ctx.add_error(join_ptr(clip_ptr, "preserve_pitch"), "INVALID_BOOLEAN_FIELD",
                  "Clip 'preserve_pitch' must be a boolean.", "Set true or false.");
  }
  return speed;
}

void validate_clip_effects(const json& clip_obj, const std::string& clip_ptr, TrackKind track_kind,
                           bool is_text_clip, ValidatorContext& ctx) {
  const json* fx_arr = find_field(clip_obj, "effects");
  if (fx_arr == nullptr || fx_arr->is_null()) {
    return;
  }
  const std::string fx_ptr = join_ptr(clip_ptr, "effects");
  if (track_kind != TrackKind::video) {
    ctx.add_warning(fx_ptr, "INVALID_EFFECTS_FIELD",
                    "Clip 'effects' are only supported on video tracks and will be ignored.",
                    "Remove 'effects' from audio track clips.");
    return;
  }
  if (!fx_arr->is_array()) {
    ctx.add_error(fx_ptr, "INVALID_EFFECTS_FIELD", "Clip 'effects' must be an array.",
                  "Provide an array of {\"id\": ..., \"asset\": ...} objects.");
    return;
  }

  std::unordered_set<std::string> seen_fx_ids;
  for (std::size_t fi = 0; fi < fx_arr->size(); ++fi) {
    const json& fx_obj = (*fx_arr)[fi];
    const std::string item_ptr = join_index(fx_ptr, fi);
    if (!fx_obj.is_object()) {
      ctx.add_error(item_ptr, "INVALID_EFFECT_ENTRY",
                    "Clip effect entry must be an object.",
                    "Provide {\"id\": \"fx1\", \"asset\": \"pkg_id\"}.");
      continue;
    }
    static constexpr std::array<std::string_view, 5> kClipEffectFields = {
        "id", "asset", "start", "end", "kind",
    };
    validate_known_fields(
        fx_obj, item_ptr, kClipEffectFields, ctx,
        "Allowed clip effect fields: id, asset, start, end, kind.",
        [](std::string_view key) -> std::string {
          if (key == "args" || key == "params" || key == "bypass") {
            return "Bind effect parameters under L1 '/params/effects/<effect_id>/args' rather "
                   "than L2 clip.effects[].";
          }
          return {};
        });
    const json* fid = find_field(fx_obj, "id");
    const json* fasset = find_field(fx_obj, "asset");
    if (fid == nullptr || !fid->is_string() || fid->get<std::string>().empty()) {
      ctx.add_error(join_ptr(item_ptr, "id"), "INVALID_EFFECT_ENTRY",
                    "Effect 'id' must be a non-empty string.",
                    "Assign a unique effect id.");
    } else if (!seen_fx_ids.insert(fid->get<std::string>()).second) {
      ctx.add_error(join_ptr(item_ptr, "id"), "DUPLICATE_EFFECT_ID",
                    "Duplicate effect id '" + fid->get<std::string>() + "' on clip.",
                    "Assign a unique effect id within the clip.");
    }
    if (fasset == nullptr || !fasset->is_string() || fasset->get<std::string>().empty()) {
      ctx.add_error(join_ptr(item_ptr, "asset"), "INVALID_EFFECT_ENTRY",
                    "Effect 'asset' must be a non-empty string.",
                    "Reference an assets{} key or registered package_id.");
    }
  }
  validate_clip_local_effects(*fx_arr, fx_ptr, is_text_clip, ctx);
}

void validate_single_clip(const json& clip_obj, const std::string& clip_ptr,
                          const std::string& track_id, TrackKind track_kind,
                          bool is_adjustment_track,
                          std::unordered_set<std::string>& seen_clip_ids,
                          std::unordered_map<std::string, ValidatorContext::ClipMeta>& track_clips,
                          ValidatorContext& ctx) {
  if (!clip_obj.is_object()) {
    ctx.add_error(clip_ptr, "INVALID_CLIP_ENTRY", "Clip entry must be an object.",
                  "Provide a clip object with id, type, asset, and timeline.");
    return;
  }

  const json* clip_id_f = find_field(clip_obj, "id");
  std::string clip_id;
  if (clip_id_f == nullptr || !clip_id_f->is_string() || clip_id_f->get<std::string>().empty()) {
    ctx.add_error(join_ptr(clip_ptr, "id"), "MISSING_CLIP_ID",
                  "Clip must have a non-empty string 'id'.",
                  "Assign a unique clip ID within the track.");
  } else {
    clip_id = clip_id_f->get<std::string>();
    if (!seen_clip_ids.insert(clip_id).second) {
      ctx.add_error(join_ptr(clip_ptr, "id"), "DUPLICATE_CLIP_ID",
                    "Duplicate clip id '" + clip_id + "' on track '" + track_id + "'.",
                    "Assign a distinct clip ID for each clip on the track.");
    }
  }

  static constexpr std::array<std::string_view, 16> kClipFields = {
      "id", "type", "asset", "layer", "timeline", "source", "speed", "reversed", "preserve_pitch",
      "has_audio", "effects", "text", "font_asset", "font_asset_id", "font_family", "words",
  };
  validate_known_fields(
      clip_obj, clip_ptr, kClipFields, ctx,
      "Allowed L2 clip fields: id, type, asset, layer, timeline, source, speed, reversed, "
      "preserve_pitch, has_audio, effects, text, font_asset, font_family, words.",
      [&clip_id](std::string_view key) -> std::string {
        static constexpr std::array<std::string_view, 21> kL1ClipParams = {
            "x", "y", "scale", "scale_x", "scale_y", "rotation", "anchor_x", "anchor_y", "flip_x",
            "flip_y", "opacity", "crop_left", "crop_top", "crop_right", "crop_bottom",
            "blend_mode", "volume", "mute", "fade_in", "fade_out", "text_style",
        };
        if (std::any_of(kL1ClipParams.begin(), kL1ClipParams.end(),
                        [&](std::string_view p) { return p == key; })) {
          const std::string target_id = clip_id.empty() ? std::string("<clip_id>") : clip_id;
          std::string h = "'" + std::string(key) +
                          "' is an L1 parameter, not an L2 clip field; move it to '/params/clips/" +
                          target_id + "/" + std::string(key) + "'";
          if (key == "volume" || key == "mute") {
            h.append(" (or set '\"has_audio\": false' on a video clip to mute embedded audio).");
          } else {
            h.push_back('.');
          }
          return h;
        }
        if (key == "start" || key == "end") {
          return "Wrap clip timestamps inside '\"timeline\": {\"start\": ..., \"end\": ...}'.";
        }
        if (key == "in" || key == "out") {
          return "Wrap media source offset inside '\"source\": {\"in\": ...}'.";
        }
        return {};
      });

  const json* type_f = find_field(clip_obj, "type");
  std::optional<ClipKind> clip_kind;
  std::string raw_type_str;
  if (type_f != nullptr && type_f->is_string()) {
    raw_type_str = type_f->get<std::string>();
    if (is_adjustment_track) {
      if (track_kind == TrackKind::video && raw_type_str == "adjustment") {
        clip_kind = ClipKind::adjustment;
      }
    } else if (track_kind == TrackKind::video && raw_type_str == "video") {
      clip_kind = ClipKind::video;
    } else if (track_kind == TrackKind::video && raw_type_str == "image") {
      clip_kind = ClipKind::image;
    } else if ((track_kind == TrackKind::video || track_kind == TrackKind::subtitle) &&
               raw_type_str == "text") {
      clip_kind = ClipKind::text;
    } else if (track_kind == TrackKind::audio && raw_type_str == "audio") {
      clip_kind = ClipKind::audio;
    }
  }
  if (!clip_kind.has_value()) {
    const char* hint = "Use \"audio\" on an audio track.";
    if (track_kind == TrackKind::video) {
      if (is_adjustment_track) {
        hint = "Adjustment tracks (\"adjustment\": true) only accept \"type\": \"adjustment\" clips.";
      } else if (raw_type_str == "adjustment") {
        hint = "Set '\"adjustment\": true' on the parent video track to use \"adjustment\" clips.";
      } else {
        hint = "Use \"video\", \"image\", or \"text\" on a video track.";
      }
    } else if (track_kind == TrackKind::subtitle) {
      hint = "Use \"text\" on a subtitle track.";
    }
    ctx.add_error(join_ptr(clip_ptr, "type"), "INVALID_CLIP_TYPE",
                  "Clip 'type' is missing or incompatible with track kind.", hint);
  }
  const bool is_text = clip_kind.has_value() && *clip_kind == ClipKind::text;
  const bool is_adjustment_clip = clip_kind.has_value() && *clip_kind == ClipKind::adjustment;
  const bool is_static =
      (clip_kind.has_value() && *clip_kind == ClipKind::image) || is_text || is_adjustment_clip;

  const json* asset_f = find_field(clip_obj, "asset");
  if (is_adjustment_clip) {
    if (asset_f != nullptr && !asset_f->is_null()) {
      ctx.add_error(join_ptr(clip_ptr, "asset"), "INVALID_ADJUSTMENT_CLIP",
                    "Adjustment clip must not specify an 'asset'; attach effects under 'effects'.",
                    "Remove 'asset' from the adjustment clip.");
    }
    if (const json* src_f = find_field(clip_obj, "source"); src_f != nullptr && !src_f->is_null()) {
      ctx.add_error(join_ptr(clip_ptr, "source"), "INVALID_ADJUSTMENT_CLIP",
                    "Adjustment clip must not specify a 'source' window.",
                    "Remove 'source' from the adjustment clip.");
    }
  } else if (is_text) {
    if (asset_f != nullptr && !asset_f->is_null()) {
      if (!asset_f->is_string() || asset_f->get<std::string>().empty()) {
        ctx.add_error(join_ptr(clip_ptr, "asset"), "MISSING_CLIP_ASSET",
                      "Text clip 'asset' must be a non-empty string if provided.",
                      "Omit 'asset' for inline text or reference a declared asset ID.");
      } else if (ctx.declared_assets.count(asset_f->get<std::string>()) == 0U) {
        ctx.add_error(join_ptr(clip_ptr, "asset"), "DANGLING_ASSET_REF",
                      "Clip references undeclared asset '" + asset_f->get<std::string>() + "'.",
                      "Declare '" + asset_f->get<std::string>() + "' under top-level \"assets\".");
      }
    }
    validate_text_clip_fields(clip_obj, clip_ptr, ctx);
    const json* tf = find_field(clip_obj, "text");
    const json* wf = find_field(clip_obj, "words");
    ValidatorContext::TextClipFontCheck font_chk;
    font_chk.path = clip_ptr;
    font_chk.track_id = track_id;
    font_chk.clip_id = clip_id;
    font_chk.is_video_track = (track_kind == TrackKind::video);
    font_chk.has_text_content =
        (tf != nullptr && tf->is_string() && !tf->get<std::string>().empty()) ||
        (wf != nullptr && wf->is_array() && !wf->empty());
    ctx.text_clip_checks.push_back(std::move(font_chk));
  } else if (asset_f == nullptr || !asset_f->is_string() || asset_f->get<std::string>().empty()) {
    ctx.add_error(join_ptr(clip_ptr, "asset"), "MISSING_CLIP_ASSET",
                  "Clip must reference a non-empty string 'asset' ID.",
                  "Set \"asset\" to a key declared in top-level assets{}.");
  } else {
    const std::string asset_ref = asset_f->get<std::string>();
    if (ctx.declared_assets.count(asset_ref) == 0U) {
      ctx.add_error(join_ptr(clip_ptr, "asset"), "DANGLING_ASSET_REF",
                    "Clip references undeclared asset '" + asset_ref + "'.",
                    "Declare '" + asset_ref + "' under top-level \"assets\".");
    }
  }

  if (const json* layer_f = find_field(clip_obj, "layer");
      layer_f != nullptr && !is_valid_u32_non_negative(*layer_f)) {
    ctx.add_error(join_ptr(clip_ptr, "layer"), "INVALID_CLIP_LAYER",
                  "Clip 'layer' must be an integer in [0, 4294967295].",
                  "Use a non-negative integer layer.");
  }

  const ClipTimelineRange range = validate_clip_timeline(clip_obj, clip_ptr, ctx);
  const double speed = is_static ? 1.0 : validate_clip_media_playback(clip_obj, clip_ptr, ctx);

  if (clip_kind.has_value() && *clip_kind == ClipKind::video) {
    if (const json* ha_f = find_field(clip_obj, "has_audio");
        ha_f != nullptr && !ha_f->is_boolean()) {
      ctx.add_error(join_ptr(clip_ptr, "has_audio"), "INVALID_BOOLEAN_FIELD",
                    "Clip 'has_audio' must be a boolean.", "Set true or false.");
    }
  }

  if (range.has_start && range.has_end && range.end_ms > range.start_ms) {
    constexpr double kNsPerMs = 1'000'000.0;
    const double span_ns = static_cast<double>(range.end_ms - range.start_ms) * kNsPerMs * speed;
    if (!std::isfinite(span_ns) || span_ns < 1.0 ||
        span_ns >= static_cast<double>(std::numeric_limits<std::int64_t>::max())) {
      ctx.add_error(join_ptr(clip_ptr, "timeline"), "TIMELINE_SPEED_OVERFLOW",
                    "Clip duration multiplied by speed overflows or underflows nanosecond range.",
                    "Adjust timeline window or speed.");
    }
  }

  validate_clip_effects(clip_obj, clip_ptr, track_kind, is_text, ctx);

  if (!clip_id.empty() && clip_kind.has_value()) {
    ValidatorContext::ClipMeta meta;
    meta.track_id = track_id;
    meta.track_kind = track_kind;
    meta.clip_id = clip_id;
    meta.clip_kind = *clip_kind;
    meta.start_ms = range.has_start ? range.start_ms : 0;
    meta.end_ms = range.has_end ? range.end_ms : 0;
    track_clips.emplace(clip_id, std::move(meta));
  }
}

void validate_single_transition(
    const json& tr, const std::string& tr_ptr,
    const std::unordered_map<std::string, ValidatorContext::ClipMeta>& track_clips,
    std::unordered_set<std::string>& seen_transition_ids, ValidatorContext& ctx) {
  if (!tr.is_object()) {
    ctx.add_error(tr_ptr, "INVALID_TRANSITION_ENTRY",
                  "Transition entry must be an object.",
                  "Provide {id, from_clip, to_clip, duration}.");
    return;
  }
  static constexpr std::array<std::string_view, 8> kTransitionFields = {
      "id", "from_clip", "to_clip", "duration", "asset", "alignment", "layout", "overflow",
  };
  validate_known_fields(
      tr, tr_ptr, kTransitionFields, ctx,
      "Allowed transition fields: id, from_clip, to_clip, duration, asset, alignment, layout, "
      "overflow.",
      [](std::string_view key) -> std::string {
        if (key == "args" || key == "params" || key == "bypass") {
          return "Bind transition parameters under L1 '/params/effects/<transition_id>/args' "
                 "rather than L2 transitions[].";
        }
        return {};
      });

  const json* tid = find_field(tr, "id");
  if (tid == nullptr || !tid->is_string() || tid->get<std::string>().empty()) {
    ctx.add_error(join_ptr(tr_ptr, "id"), "MISSING_TRANSITION_ID",
                  "Transition must have a non-empty string 'id'.",
                  "Assign a unique transition ID such as \"tr1\".");
  } else if (!seen_transition_ids.insert(tid->get<std::string>()).second) {
    ctx.add_error(join_ptr(tr_ptr, "id"), "DUPLICATE_TRANSITION_ID",
                  "Duplicate transition id '" + tid->get<std::string>() + "'.",
                  "Every transition must have a globally unique id.");
  }

  const json* from_f = find_field(tr, "from_clip");
  const json* to_f = find_field(tr, "to_clip");
  std::string from_id;
  std::string to_id;
  if (from_f == nullptr || !from_f->is_string() || from_f->get<std::string>().empty()) {
    ctx.add_error(join_ptr(tr_ptr, "from_clip"), "INVALID_TRANSITION_CLIPS",
                  "Transition 'from_clip' must be a non-empty string.",
                  "Reference a clip ID on the same track.");
  } else {
    from_id = from_f->get<std::string>();
  }
  if (to_f == nullptr || !to_f->is_string() || to_f->get<std::string>().empty()) {
    ctx.add_error(join_ptr(tr_ptr, "to_clip"), "INVALID_TRANSITION_CLIPS",
                  "Transition 'to_clip' must be a non-empty string.",
                  "Reference a clip ID on the same track.");
  } else {
    to_id = to_f->get<std::string>();
  }

  if (!from_id.empty() && !to_id.empty()) {
    if (from_id == to_id) {
      ctx.add_error(join_ptr(tr_ptr, "to_clip"), "INVALID_TRANSITION_CLIPS",
                    "Transition 'from_clip' and 'to_clip' must refer to different clips.",
                    "Connect two distinct adjacent clips.");
    } else {
      const auto fit = track_clips.find(from_id);
      const auto tit = track_clips.find(to_id);
      if (fit == track_clips.end()) {
        ctx.add_error(join_ptr(tr_ptr, "from_clip"), "DANGLING_CLIP_REF",
                      "Transition from_clip '" + from_id + "' not found on track.",
                      "Use an existing clip ID on this track.");
      }
      if (tit == track_clips.end()) {
        ctx.add_error(join_ptr(tr_ptr, "to_clip"), "DANGLING_CLIP_REF",
                      "Transition to_clip '" + to_id + "' not found on track.",
                      "Use an existing clip ID on this track.");
      }
      if (fit != track_clips.end() && tit != track_clips.end() &&
          fit->second.end_ms != tit->second.start_ms) {
        ctx.add_warning(tr_ptr, "TRANSITION_CLIPS_NOT_ADJACENT",
                        "Transition clips '" + from_id + "' and '" + to_id +
                            "' are not logically adjacent (from.end != to.start).",
                        "Ensure from_clip.timeline.end == to_clip.timeline.start.");
      }
    }
  }

  const json* dur_f = find_field(tr, "duration");
  const auto dur_val = (dur_f != nullptr) ? as_i64(*dur_f) : std::nullopt;
  if (!dur_val.has_value() || *dur_val <= 0) {
    ctx.add_error(join_ptr(tr_ptr, "duration"), "INVALID_TRANSITION_DURATION",
                  "Transition 'duration' must be a positive integer (ms).",
                  "Set duration >= 1 (e.g. 500 or 1000).");
  }

  if (const json* align_f = find_field(tr, "alignment");
      align_f != nullptr && !align_f->is_null()) {
    if (!align_f->is_number() || !std::isfinite(align_f->get<double>()) ||
        align_f->get<double>() < 0.0 || align_f->get<double>() > 1.0) {
      ctx.add_error(join_ptr(tr_ptr, "alignment"), "INVALID_TRANSITION_ALIGNMENT",
                    "Transition 'alignment' must be a finite number in [0.0, 1.0].",
                    "Use a value between 0.0 and 1.0 (default 0.5).");
    }
  }

  if (const json* lay_f = find_field(tr, "layout"); lay_f != nullptr && !lay_f->is_null()) {
    if (!lay_f->is_string() || !is_valid_transition_layout(lay_f->get<std::string>())) {
      ctx.add_error(join_ptr(tr_ptr, "layout"), "INVALID_TRANSITION_LAYOUT",
                    "Transition 'layout' must be \"handle\" or \"ripple\".",
                    "Set \"layout\": \"handle\" or \"ripple\".");
    }
  }

  if (const json* ov_f = find_field(tr, "overflow"); ov_f != nullptr && !ov_f->is_null()) {
    if (!ov_f->is_string() || !is_valid_overflow_policy(ov_f->get<std::string>())) {
      ctx.add_error(join_ptr(tr_ptr, "overflow"), "INVALID_TRANSITION_OVERFLOW",
                    "Transition 'overflow' must be \"freeze_edge\", \"transparent\", or \"loop\".",
                    "Set a valid overflow policy.");
    }
  }
}

void validate_track_transitions(
    const json& track_obj, const std::string& track_ptr, TrackKind track_kind,
    const std::unordered_map<std::string, ValidatorContext::ClipMeta>& track_clips,
    std::unordered_set<std::string>& seen_transition_ids, ValidatorContext& ctx) {
  const json* transitions = find_field(track_obj, "transitions");
  if (transitions == nullptr) {
    return;
  }
  const std::string trs_ptr = join_ptr(track_ptr, "transitions");
  if (track_kind != TrackKind::video) {
    ctx.add_warning(trs_ptr, "INVALID_TRANSITIONS_FIELD",
                    "Track 'transitions' are only supported on video tracks and will be ignored.",
                    "Remove 'transitions' from audio tracks.");
    return;
  }
  if (!transitions->is_array()) {
    ctx.add_error(trs_ptr, "INVALID_TRANSITIONS_FIELD",
                  "Track 'transitions' must be an array.",
                  "Provide an array of transition objects.");
    return;
  }

  for (std::size_t ti = 0; ti < transitions->size(); ++ti) {
    validate_single_transition((*transitions)[ti], join_index(trs_ptr, ti), track_clips,
                               seen_transition_ids, ctx);
  }
}

struct TrackMatteEdge {
  std::string track_id;
  std::string target_track_id;
  std::string target_ptr;
};

bool is_valid_mask_mode_str(std::string_view mode) noexcept {
  return mode == "alpha" || mode == "inv_alpha" || mode == "luma" || mode == "inv_luma";
}

void validate_track_adjustment_effects(const json& track_obj, const std::string& track_ptr,
                                       TrackKind track_kind, bool is_adjustment_track,
                                       ValidatorContext& ctx) {
  const json* fx_arr = find_field(track_obj, "effects");
  if (fx_arr == nullptr || fx_arr->is_null()) {
    return;
  }
  const std::string fx_ptr = join_ptr(track_ptr, "effects");
  if (track_kind != TrackKind::video || !is_adjustment_track) {
    ctx.add_error(fx_ptr, "INVALID_EFFECTS_FIELD",
                  "Track-level 'effects' are only valid on video tracks with '\"adjustment\": true'.",
                  "Set '\"adjustment\": true' on the video track or move 'effects' onto individual clips.");
    return;
  }
  if (!fx_arr->is_array()) {
    ctx.add_error(fx_ptr, "INVALID_EFFECTS_FIELD", "Track 'effects' must be an array.",
                  "Provide an array of {\"id\": ..., \"asset\": ...} objects.");
    return;
  }

  std::unordered_set<std::string> seen_fx_ids;
  for (std::size_t fi = 0; fi < fx_arr->size(); ++fi) {
    const json& fx_obj = (*fx_arr)[fi];
    const std::string item_ptr = join_index(fx_ptr, fi);
    if (!fx_obj.is_object()) {
      ctx.add_error(item_ptr, "INVALID_EFFECT_ENTRY",
                    "Track effect entry must be an object.",
                    "Provide {\"id\": \"fx_grade\", \"asset\": \"pkg_id\"}.");
      continue;
    }
    static constexpr std::array<std::string_view, 3> kTrackEffectFields = {"id", "asset", "kind"};
    validate_known_fields(
        fx_obj, item_ptr, kTrackEffectFields, ctx,
        "Allowed track effect fields: id, asset, kind.",
        [](std::string_view key) -> std::string {
          if (key == "args" || key == "params" || key == "bypass") {
            return "Bind effect parameters under L1 '/params/effects/<effect_id>/args'.";
          }
          if (key == "start" || key == "end") {
            return "UTF-32 codepoint spans [start, end) are only supported on text clip effects.";
          }
          return {};
        });
    const json* fid = find_field(fx_obj, "id");
    const json* fasset = find_field(fx_obj, "asset");
    if (fid == nullptr || !fid->is_string() || fid->get<std::string>().empty()) {
      ctx.add_error(join_ptr(item_ptr, "id"), "INVALID_EFFECT_ENTRY",
                    "Effect 'id' must be a non-empty string.",
                    "Assign a unique effect id.");
    } else if (!seen_fx_ids.insert(fid->get<std::string>()).second) {
      ctx.add_error(join_ptr(item_ptr, "id"), "DUPLICATE_EFFECT_ID",
                    "Duplicate effect id '" + fid->get<std::string>() + "' on adjustment track.",
                    "Assign a unique effect id within the track.");
    }
    if (fasset == nullptr || !fasset->is_string() || fasset->get<std::string>().empty()) {
      ctx.add_error(join_ptr(item_ptr, "asset"), "INVALID_EFFECT_ENTRY",
                    "Effect 'asset' must be a non-empty string.",
                    "Reference an assets{} key or registered package_id.");
    }
  }
}

void validate_track_matte_field(const json& track_obj, const std::string& track_ptr,
                                const std::string& track_id, TrackKind track_kind,
                                bool is_adjustment_track, std::vector<TrackMatteEdge>& matte_edges,
                                ValidatorContext& ctx) {
  const json* matte_f = find_field(track_obj, "matte");
  if (matte_f == nullptr || matte_f->is_null()) {
    return;
  }
  const std::string matte_ptr = join_ptr(track_ptr, "matte");
  if (track_kind != TrackKind::video) {
    ctx.add_error(matte_ptr, "INVALID_MATTE_FIELD",
                  "Track 'matte' is only supported on video tracks.",
                  "Remove 'matte' from non-video tracks.");
    return;
  }
  if (is_adjustment_track) {
    ctx.add_error(matte_ptr, "CONFLICTING_TRACK_ROLE",
                  "Adjustment tracks (\"adjustment\": true) cannot also specify 'matte'.",
                  "Apply 'matte' to regular video tracks rather than adjustment tracks.");
    return;
  }
  if (!matte_f->is_object()) {
    ctx.add_error(matte_ptr, "INVALID_MATTE_FIELD",
                  "Track 'matte' must be an object {\"track\": ..., \"mode\": ..., \"port\": ...}.",
                  "Provide {\"track\": \"v_mask\", \"mode\": \"alpha\"}.");
    return;
  }

  static constexpr std::array<std::string_view, 3> kMatteFields = {"track", "mode", "port"};
  validate_known_fields(*matte_f, matte_ptr, kMatteFields, ctx,
                        "Allowed matte fields are 'track', 'mode', and 'port'.");

  const json* target_f = find_field(*matte_f, "track");
  std::string target_track;
  if (target_f == nullptr || !target_f->is_string() || target_f->get<std::string>().empty()) {
    ctx.add_error(join_ptr(matte_ptr, "track"), "MISSING_MATTE_TRACK",
                  "matte.track must be a non-empty string referencing a video track ID.",
                  "Set \"track\" to another video track's ID in tracks[].");
  } else {
    target_track = target_f->get<std::string>();
  }

  if (const json* mode_f = find_field(*matte_f, "mode");
      mode_f != nullptr && !mode_f->is_null()) {
    if (!mode_f->is_string() || !is_valid_mask_mode_str(mode_f->get<std::string>())) {
      ctx.add_error(join_ptr(matte_ptr, "mode"), "INVALID_MATTE_MODE",
                    "matte.mode must be \"alpha\", \"inv_alpha\", \"luma\", or \"inv_luma\".",
                    "Use one of: alpha, inv_alpha, luma, inv_luma.");
    }
  }

  if (const json* port_f = find_field(*matte_f, "port");
      port_f != nullptr && !port_f->is_null()) {
    const auto port_val = as_i64(*port_f);
    if (!port_val.has_value() || *port_val < 0 || *port_val > 255) {
      ctx.add_error(join_ptr(matte_ptr, "port"), "INVALID_MATTE_PORT",
                    "matte.port must be an integer in [0, 255].",
                    "Use port 0 (default) or a valid multi-outlet port index.");
    }
  }

  if (!track_id.empty() && !target_track.empty()) {
    matte_edges.push_back(
        TrackMatteEdge{track_id, std::move(target_track), join_ptr(matte_ptr, "track")});
  }
}

void validate_single_track(const json& track_obj, const std::string& track_ptr,
                           std::unordered_set<std::string>& seen_track_ids,
                           std::unordered_set<std::string>& seen_transition_ids,
                           std::vector<std::string>& ordered_track_ids,
                           std::unordered_set<std::string>& adjustment_tracks,
                           std::vector<TrackMatteEdge>& matte_edges, ValidatorContext& ctx) {
  if (!track_obj.is_object()) {
    ctx.add_error(track_ptr, "INVALID_TRACK_ENTRY", "Track entry must be a JSON object.",
                  "Provide {\"id\": \"v1\", \"kind\": \"video\", \"clips\": []}.");
    return;
  }

  const json* id_field = find_field(track_obj, "id");
  std::string track_id;
  if (id_field == nullptr || !id_field->is_string() || id_field->get<std::string>().empty()) {
    ctx.add_error(join_ptr(track_ptr, "id"), "MISSING_TRACK_ID",
                  "Track must have a non-empty string 'id'.",
                  "Assign a unique track ID such as \"v1\" or \"a1\".");
  } else {
    track_id = id_field->get<std::string>();
    if (!seen_track_ids.insert(track_id).second) {
      ctx.add_error(join_ptr(track_ptr, "id"), "DUPLICATE_TRACK_ID",
                    "Duplicate track id '" + track_id + "'.",
                    "Every track must have a globally unique id.");
    } else {
      ordered_track_ids.push_back(track_id);
    }
  }

  static constexpr std::array<std::string_view, 16> kTrackFields = {
      "id", "kind", "language", "asset", "default", "forced", "sdh", "offset_ms", "source_in_ms",
      "clips", "transitions", "modifiers", "matte", "guide", "adjustment", "effects",
  };
  validate_known_fields(
      track_obj, track_ptr, kTrackFields, ctx,
      "Allowed track fields: id, kind, clips, transitions, matte, guide, adjustment, effects (plus "
      "subtitle track fields).",
      [&track_id](std::string_view key) -> std::string {
        if (key == "volume" || key == "mute" || key == "text_style" || key == "subtitle_position") {
          const std::string target_id = track_id.empty() ? std::string("<track_id>") : track_id;
          return "'" + std::string(key) + "' is an L1 track parameter; move it to '/params/tracks/" +
                 target_id + "/" + std::string(key) + "'.";
        }
        return {};
      });

  const json* kind_field = find_field(track_obj, "kind");
  std::optional<TrackKind> track_kind;
  if (kind_field != nullptr && kind_field->is_string()) {
    const std::string k = kind_field->get<std::string>();
    if (k == "video") {
      track_kind = TrackKind::video;
    } else if (k == "audio") {
      track_kind = TrackKind::audio;
    } else if (k == "subtitle") {
      track_kind = TrackKind::subtitle;
    }
  }
  if (!track_kind.has_value()) {
    ctx.add_error(join_ptr(track_ptr, "kind"), "INVALID_TRACK_KIND",
                  "Track 'kind' must be \"video\", \"audio\", or \"subtitle\".",
                  "Set \"kind\": \"video\", \"audio\", or \"subtitle\".");
    return;
  }
  if (*track_kind == TrackKind::subtitle) {
    validate_subtitle_track_fields(track_obj, track_ptr, ctx);
  }

  bool is_guide_track = false;
  if (const json* guide_f = find_field(track_obj, "guide");
      guide_f != nullptr && !guide_f->is_null()) {
    if (*track_kind != TrackKind::video) {
      ctx.add_error(join_ptr(track_ptr, "guide"), "INVALID_GUIDE_TRACK",
                    "Track 'guide' is only supported on video tracks.",
                    "Remove 'guide' from audio or subtitle tracks.");
    } else if (!guide_f->is_boolean()) {
      ctx.add_error(join_ptr(track_ptr, "guide"), "INVALID_BOOLEAN_FIELD",
                    "Track 'guide' must be a boolean.", "Set true or false.");
    } else {
      is_guide_track = guide_f->get<bool>();
    }
  }

  bool is_adjustment_track = false;
  if (const json* adj_f = find_field(track_obj, "adjustment");
      adj_f != nullptr && !adj_f->is_null()) {
    if (*track_kind != TrackKind::video) {
      ctx.add_error(join_ptr(track_ptr, "adjustment"), "INVALID_ADJUSTMENT_TRACK",
                    "Track 'adjustment' is only supported on video tracks.",
                    "Remove 'adjustment' from audio or subtitle tracks.");
    } else if (!adj_f->is_boolean()) {
      ctx.add_error(join_ptr(track_ptr, "adjustment"), "INVALID_BOOLEAN_FIELD",
                    "Track 'adjustment' must be a boolean.", "Set true or false.");
    } else {
      is_adjustment_track = adj_f->get<bool>();
    }
  }

  if (is_guide_track && is_adjustment_track) {
    ctx.add_error(join_ptr(track_ptr, "guide"), "CONFLICTING_TRACK_ROLE",
                  "Track cannot set both 'guide' and 'adjustment' to true.",
                  "Use either '\"guide\": true' (matte source) or '\"adjustment\": true'.");
  }
  if (is_adjustment_track && !track_id.empty()) {
    adjustment_tracks.insert(track_id);
  }

  validate_track_adjustment_effects(track_obj, track_ptr, *track_kind, is_adjustment_track, ctx);
  validate_track_matte_field(track_obj, track_ptr, track_id, *track_kind, is_adjustment_track,
                             matte_edges, ctx);

  if (!track_id.empty()) {
    ctx.tracks_by_id.emplace(track_id, *track_kind);
  }

  std::unordered_set<std::string> seen_clip_ids;
  std::unordered_map<std::string, ValidatorContext::ClipMeta> track_clips;

  if (const json* clips = find_field(track_obj, "clips"); clips != nullptr) {
    const std::string clips_ptr = join_ptr(track_ptr, "clips");
    if (!clips->is_array()) {
      ctx.add_error(clips_ptr, "INVALID_CLIPS_TYPE", "Track 'clips' must be an array.",
                    "Provide an array of clip objects.");
    } else {
      for (std::size_t c_idx = 0; c_idx < clips->size(); ++c_idx) {
        validate_single_clip((*clips)[c_idx], join_index(clips_ptr, c_idx), track_id, *track_kind,
                             is_adjustment_track, seen_clip_ids, track_clips, ctx);
      }
    }
  }

  validate_track_transitions(track_obj, track_ptr, *track_kind, track_clips, seen_transition_ids,
                             ctx);

  if (*track_kind == TrackKind::subtitle) {
    ValidatorContext::SubtitleTrackFontCheck sub_chk;
    sub_chk.path = track_ptr;
    if (const json* af = find_field(track_obj, "asset");
        af != nullptr && af->is_string() && !af->get<std::string>().empty()) {
      sub_chk.has_external_asset = true;
    }
    if (const json* clips = find_field(track_obj, "clips"); clips != nullptr && clips->is_array()) {
      for (const json& c : *clips) {
        if (!c.is_object()) continue;
        const json* tf = find_field(c, "text");
        const json* wf = find_field(c, "words");
        if ((tf != nullptr && tf->is_string() && !tf->get<std::string>().empty()) ||
            (wf != nullptr && wf->is_array() && !wf->empty())) {
          sub_chk.has_inline_text = true;
          break;
        }
      }
    }
    ctx.subtitle_track_checks.push_back(std::move(sub_chk));
  }

  if (!track_id.empty()) {
    ctx.clips_by_track.emplace(track_id, std::move(track_clips));
  }
}

}  // namespace

void validate_tracks(const json& root, ValidatorContext& ctx) {
  const json* tracks = find_field(root, "tracks");
  if (tracks == nullptr) {
    ctx.add_error("/tracks", "MISSING_TRACKS", "Missing required 'tracks' array.",
                  "Add \"tracks\": [ ... ].");
    return;
  }
  if (!tracks->is_array()) {
    ctx.add_error("/tracks", "INVALID_TRACKS_TYPE", "'tracks' must be a JSON array.",
                  "Provide an array of track objects.");
    return;
  }

  std::unordered_set<std::string> seen_track_ids;
  std::unordered_set<std::string> seen_transition_ids;
  std::vector<std::string> ordered_track_ids;
  std::unordered_set<std::string> adjustment_tracks;
  std::vector<TrackMatteEdge> matte_edges;
  for (std::size_t t_idx = 0; t_idx < tracks->size(); ++t_idx) {
    validate_single_track((*tracks)[t_idx], join_index("/tracks", t_idx), seen_track_ids,
                          seen_transition_ids, ordered_track_ids, adjustment_tracks, matte_edges,
                          ctx);
  }

  // 跨轨蒙版存在性、类型与 DFS 有向图环路校验。
  std::unordered_map<std::string, std::pair<std::string, std::string>> valid_matte_graph;
  for (const TrackMatteEdge& edge : matte_edges) {
    if (edge.track_id == edge.target_track_id) {
      ctx.add_error(edge.target_ptr, "MATTE_DEPENDENCY_CYCLE",
                    "Track '" + edge.track_id + "' cannot reference itself as matte (cycle: " +
                        edge.track_id + " -> " + edge.track_id + ").",
                    "Reference a distinct video track in matte.track.");
      continue;
    }
    const auto target_it = ctx.tracks_by_id.find(edge.target_track_id);
    if (target_it == ctx.tracks_by_id.end()) {
      ctx.add_error(edge.target_ptr, "DANGLING_MATTE_TRACK",
                    "Matte track '" + edge.target_track_id + "' does not exist in tracks[].",
                    "Reference an existing video track ID declared in tracks[].");
      continue;
    }
    if (target_it->second != TrackKind::video) {
      ctx.add_error(edge.target_ptr, "INVALID_MATTE_TRACK_KIND",
                    "Matte track '" + edge.target_track_id + "' must be a 'video' track.",
                    "Only tracks with \"kind\": \"video\" can be used as a matte source.");
      continue;
    }
    if (adjustment_tracks.count(edge.target_track_id) > 0U) {
      ctx.add_error(edge.target_ptr, "INVALID_MATTE_TRACK",
                    "Matte track '" + edge.target_track_id +
                        "' is an adjustment track and cannot be used as a matte source.",
                    "Reference a regular or guide video track instead of an adjustment track.");
      continue;
    }
    valid_matte_graph.emplace(edge.track_id, std::make_pair(edge.target_track_id, edge.target_ptr));
  }

  if (!valid_matte_graph.empty()) {
    // 0 = 未访问, 1 = 当前 DFS 栈中（灰）, 2 = 已完成（黑）
    std::unordered_map<std::string, int> color;
    std::vector<std::string> stack;
    for (const std::string& start_id : ordered_track_ids) {
      if (color[start_id] != 0 || valid_matte_graph.find(start_id) == valid_matte_graph.end()) {
        continue;
      }
      stack.clear();
      std::string cur = start_id;
      while (true) {
        color[cur] = 1;
        stack.push_back(cur);
        const auto next_it = valid_matte_graph.find(cur);
        if (next_it == valid_matte_graph.end()) {
          break;
        }
        const std::string& next_id = next_it->second.first;
        const std::string& edge_ptr = next_it->second.second;
        const int next_color = color[next_id];
        if (next_color == 1) {
          std::string cycle_str;
          auto cycle_start = std::find(stack.begin(), stack.end(), next_id);
          for (auto it = cycle_start; it != stack.end(); ++it) {
            if (!cycle_str.empty()) {
              cycle_str.append(" -> ");
            }
            cycle_str.append(*it);
          }
          cycle_str.append(" -> ");
          cycle_str.append(next_id);
          ctx.add_error(edge_ptr, "MATTE_DEPENDENCY_CYCLE",
                        "Track matte dependency cycle detected: " + cycle_str + ".",
                        "Break the circular matte dependency between video tracks.");
          break;
        }
        if (next_color == 2) {
          break;
        }
        cur = next_id;
      }
      for (const std::string& visited : stack) {
        color[visited] = 2;
      }
    }
  }
}

}  // namespace yacut::draft::validator_detail
