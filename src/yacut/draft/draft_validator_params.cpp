// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/draft/draft_validator_internal.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace yacut::draft::validator_detail {

namespace {

void validate_crop_pair(const std::optional<core::AnimTrack<double>>& first_track,
                        const std::optional<core::AnimTrack<double>>& second_track,
                        const std::string& first_ptr, const std::string& second_ptr,
                        const char* sum_code, const char* axis_name, ValidatorContext& ctx) {
  auto check_single_range = [&](const std::optional<core::AnimTrack<double>>& track,
                                const std::string& ptr) {
    if (!track.has_value()) {
      return;
    }
    if (track->is_constant()) {
      if (track->constant < 0.0 || track->constant >= 1.0) {
        ctx.add_error(ptr, "INVALID_CROP_RANGE",
                      "Crop ratio must be in [0.0, 1.0).",
                      "Set crop value >= 0.0 and < 1.0.");
      }
      return;
    }
    for (std::size_t i = 0; i < track->keyframes.size(); ++i) {
      const double v = track->keyframes[i].value;
      if (v < 0.0 || v >= 1.0) {
        ctx.add_error(join_ptr(join_index(join_ptr(ptr, "keyframes"), i), "v"),
                      "INVALID_CROP_RANGE",
                      "Crop keyframe ratio must be in [0.0, 1.0).",
                      "Set crop value >= 0.0 and < 1.0.");
      }
    }
  };

  check_single_range(first_track, first_ptr);
  check_single_range(second_track, second_ptr);

  if (!first_track.has_value() || !second_track.has_value()) {
    return;
  }

  if (first_track->is_constant() && second_track->is_constant()) {
    if (first_track->constant + second_track->constant >= 1.0) {
      ctx.add_error(first_ptr, sum_code,
                    std::string(axis_name) + " crop sum (" +
                        std::to_string(first_track->constant + second_track->constant) +
                        ") must be strictly less than 1.0.",
                    "Reduce crop ratios so opposite edges sum to < 1.0.");
    }
    return;
  }

  std::vector<double> sample_times;
  for (const auto& kf : first_track->keyframes) {
    sample_times.push_back(kf.t);
  }
  for (const auto& kf : second_track->keyframes) {
    sample_times.push_back(kf.t);
  }
  if (sample_times.empty()) {
    sample_times.push_back(0.0);
  }
  for (const double t : sample_times) {
    const double sum = first_track->eval(t) + second_track->eval(t);
    if (sum >= 1.0) {
      ctx.add_error(first_ptr, sum_code,
                    std::string(axis_name) + " animated crop sum at t=" + std::to_string(t) +
                        " (" + std::to_string(sum) + ") must be strictly less than 1.0.",
                    "Ensure opposite crop tracks sum to < 1.0 at all times.");
      break;
    }
  }
}

void validate_track_params_section(const json& params, ValidatorContext& ctx) {
  const json* p_tracks = find_field(params, "tracks");
  if (p_tracks == nullptr || p_tracks->is_null()) {
    return;
  }
  if (!p_tracks->is_object()) {
    ctx.add_error("/params/tracks", "INVALID_PARAMS_TYPE", "'params.tracks' must be an object.",
                  "Map track IDs to {volume, mute}.");
    return;
  }

  for (auto it = p_tracks->begin(); it != p_tracks->end(); ++it) {
    const std::string entry_ptr = join_ptr("/params/tracks", it.key());
    if (it.value().is_null()) {
      continue;
    }
    if (!it.value().is_object()) {
      ctx.add_error(entry_ptr, "INVALID_PARAMS_TYPE",
                    "Track params entry must be an object or null.",
                    "Provide {\"volume\": 1.0, \"mute\": false}.");
      continue;
    }
    static constexpr std::array<std::string_view, 4> kTrackParamFields = {
        "volume", "mute", "text_style", "subtitle_position",
    };
    validate_known_fields(
        it.value(), entry_ptr, kTrackParamFields, ctx,
        "Allowed params.tracks.<id> fields: volume, mute, text_style, subtitle_position.");
    if (const json* vol = find_field(it.value(), "volume"); vol != nullptr) {
      validate_anim_double(*vol, join_ptr(entry_ptr, "volume"), 1.0,
                           /*require_non_negative=*/true, ctx);
    }
    if (const json* mute = find_field(it.value(), "mute");
        mute != nullptr && !mute->is_null() && !mute->is_boolean()) {
      ctx.add_error(join_ptr(entry_ptr, "mute"), "INVALID_BOOLEAN_FIELD",
                    "Track params 'mute' must be a boolean or null.", "Set true or false.");
    }
    if (const json* ts = find_field(it.value(), "text_style"); ts != nullptr) {
      validate_text_style_params(*ts, join_ptr(entry_ptr, "text_style"), /*allow_spans=*/false, ctx);
    }
    if (const json* sp = find_field(it.value(), "subtitle_position"); sp != nullptr) {
      validate_subtitle_position(*sp, join_ptr(entry_ptr, "subtitle_position"), ctx);
    }
  }
}

void validate_vector_node_style_fields(const json& obj, const std::string& ptr,
                                       bool strict_known_fields, ValidatorContext& ctx) {
  if (obj.is_null()) {
    return;
  }
  if (!obj.is_object()) {
    ctx.add_error(ptr, "INVALID_VECTOR_STYLE", "Vector node style must be an object or null.",
                  "Provide {fill, stroke, stroke_width, opacity, visible}.");
    return;
  }
  if (strict_known_fields) {
    static constexpr std::array<std::string_view, 5> kNodeStyleFields = {
        "fill", "stroke", "stroke_width", "opacity", "visible",
    };
    validate_known_fields(obj, ptr, kNodeStyleFields, ctx,
                          "Allowed vector node style fields: fill, stroke, stroke_width, opacity, "
                          "visible.");
  }
  if (const json* f = find_field(obj, "fill"); f != nullptr) {
    validate_anim_color(*f, join_ptr(ptr, "fill"), ctx);
  }
  if (const json* f = find_field(obj, "stroke"); f != nullptr) {
    validate_anim_color(*f, join_ptr(ptr, "stroke"), ctx);
  }
  if (const json* f = find_field(obj, "stroke_width"); f != nullptr) {
    validate_anim_double(*f, join_ptr(ptr, "stroke_width"), 1.0,
                         /*require_non_negative=*/true, ctx);
  }
  if (const json* f = find_field(obj, "opacity"); f != nullptr) {
    validate_anim_double(*f, join_ptr(ptr, "opacity"), 1.0,
                         /*require_non_negative=*/true, ctx);
  }
  if (const json* f = find_field(obj, "visible");
      f != nullptr && !f->is_null() && !f->is_boolean()) {
    ctx.add_error(join_ptr(ptr, "visible"), "INVALID_BOOLEAN_FIELD",
                  "vector_style 'visible' must be a boolean or null.", "Set true or false.");
  }
}

void validate_vector_style_field(const json& vs, const std::string& ptr, ValidatorContext& ctx) {
  if (vs.is_null()) {
    return;
  }
  if (!vs.is_object()) {
    ctx.add_error(ptr, "INVALID_VECTOR_STYLE", "'vector_style' must be an object or null.",
                  "Provide {trim_start, trim_end, trim_offset, global, overrides}.");
    return;
  }

  if (ctx.enforce_known_fields) {
    static constexpr std::array<std::string_view, 10> kVectorStyleFields = {
        "trim_start", "trim_end",     "trim_offset", "global",  "overrides",
        "fill",       "stroke",       "stroke_width","opacity", "visible",
    };
    for (auto it = vs.begin(); it != vs.end(); ++it) {
      const std::string& key = it.key();
      if (!key.empty() && key[0] == '#') {
        if (key.size() == 1U) {
          ctx.add_error(join_ptr(ptr, key), "INVALID_VECTOR_STYLE",
                        "Empty '#id' selector in vector_style.",
                        "Specify a non-empty SVG element ID such as \"#arrow\".");
        }
        continue;
      }
      const bool known = std::any_of(kVectorStyleFields.begin(), kVectorStyleFields.end(),
                                     [&](std::string_view k) { return k == key; });
      if (!known) {
        ctx.add_error(join_ptr(ptr, key), "UNKNOWN_FIELD",
                      "Unknown field '" + key + "' in vector_style.",
                      "Allowed vector_style fields: trim_start, trim_end, trim_offset, global, "
                      "overrides (or '#node_id' overrides).");
      }
    }
  }

  if (const json* ts = find_field(vs, "trim_start"); ts != nullptr) {
    validate_anim_double(*ts, join_ptr(ptr, "trim_start"), 0.0, false, ctx);
  }
  if (const json* te = find_field(vs, "trim_end"); te != nullptr) {
    validate_anim_double(*te, join_ptr(ptr, "trim_end"), 1.0, false, ctx);
  }
  if (const json* to = find_field(vs, "trim_offset"); to != nullptr) {
    validate_anim_double(*to, join_ptr(ptr, "trim_offset"), 0.0, false, ctx);
  }

  validate_vector_node_style_fields(vs, ptr, /*strict_known_fields=*/false, ctx);
  if (const json* gf = find_field(vs, "global"); gf != nullptr) {
    validate_vector_node_style_fields(*gf, join_ptr(ptr, "global"),
                                      /*strict_known_fields=*/true, ctx);
  }
  for (auto it = vs.begin(); it != vs.end(); ++it) {
    if (it.key().size() > 1U && it.key()[0] == '#') {
      validate_vector_node_style_fields(it.value(), join_ptr(ptr, it.key()),
                                        /*strict_known_fields=*/true, ctx);
    }
  }
  if (const json* ov = find_field(vs, "overrides"); ov != nullptr && !ov->is_null()) {
    const std::string ov_ptr = join_ptr(ptr, "overrides");
    if (!ov->is_object()) {
      ctx.add_error(ov_ptr, "INVALID_VECTOR_STYLE",
                    "vector_style.overrides must be an object mapping '#id' to node style.",
                    "Example: \"overrides\": {\"#arrow\": {\"fill\": \"#38BDF8\"}}.");
    } else {
      for (auto it = ov->begin(); it != ov->end(); ++it) {
        const std::string item_ptr = join_ptr(ov_ptr, it.key());
        if (it.key().empty() || it.key() == "#") {
          ctx.add_error(item_ptr, "INVALID_VECTOR_STYLE",
                        "vector_style.overrides key must be a non-empty SVG element ID.",
                        "Use a selector like \"#arrow\".");
          continue;
        }
        validate_vector_node_style_fields(it.value(), item_ptr,
                                          /*strict_known_fields=*/true, ctx);
      }
    }
  }
}

void validate_args_map(const json& args, const std::string& args_ptr, ValidatorContext& ctx) {
  if (!args.is_object()) {
    ctx.add_error(args_ptr, "INVALID_PARAMS_TYPE",
                  "'args' must be an object or null.",
                  "Provide named argument key-value pairs.");
    return;
  }

  for (auto ait = args.begin(); ait != args.end(); ++ait) {
    const std::string arg_ptr = join_ptr(args_ptr, ait.key());
    if (ait.key().empty()) {
      ctx.add_error(arg_ptr, "INVALID_PARAM_VALUE",
                    "Argument key must not be empty.",
                    "Use a non-empty argument name.");
      continue;
    }
    validate_arg_value_or_json(ait.value(), arg_ptr, ctx);
  }
}

void validate_single_clip_params(const json& cp, const std::string& clip_key,
                                 const std::string& entry_ptr, ValidatorContext& ctx) {
  if (cp.is_null()) {
    return;
  }
  if (!cp.is_object()) {
    ctx.add_error(entry_ptr, "INVALID_PARAMS_TYPE",
                  "Clip params entry must be an object or null.",
                  "Provide clip parameter fields inside an object.");
    return;
  }

  static constexpr std::array<std::string_view, 24> kClipParamFields = {
      "x",           "y",            "scale",     "scale_x",    "scale_y",    "rotation",
      "anchor_x",    "anchor_y",     "flip_x",    "flip_y",     "opacity",    "crop_left",
      "crop_top",    "crop_right",   "crop_bottom","blend_mode","sizing_mode","volume",
      "mute",        "fade_in",      "fade_out",  "text_style", "vector_style","args",
  };
  validate_known_fields(
      cp, entry_ptr, kClipParamFields, ctx,
      "Allowed params.clips.<id> fields: x, y, scale, scale_x, scale_y, rotation, anchor_x, "
      "anchor_y, flip_x, flip_y, opacity, crop_*, blend_mode, sizing_mode, volume, mute, "
      "fade_in, fade_out, text_style, vector_style, args.");

  for (const char* key :
       {"x", "y", "scale", "scale_x", "scale_y", "rotation", "anchor_x", "anchor_y", "opacity"}) {
    if (const json* f = find_field(cp, key); f != nullptr) {
      validate_anim_double(*f, join_ptr(entry_ptr, key), 0.0,
                           /*require_non_negative=*/false, ctx);
    }
  }

  std::optional<core::AnimTrack<double>> crop_l;
  std::optional<core::AnimTrack<double>> crop_r;
  std::optional<core::AnimTrack<double>> crop_t;
  std::optional<core::AnimTrack<double>> crop_b;
  if (const json* f = find_field(cp, "crop_left"); f != nullptr) {
    crop_l = validate_anim_double(*f, join_ptr(entry_ptr, "crop_left"), 0.0, false, ctx);
  }
  if (const json* f = find_field(cp, "crop_right"); f != nullptr) {
    crop_r = validate_anim_double(*f, join_ptr(entry_ptr, "crop_right"), 0.0, false, ctx);
  }
  if (const json* f = find_field(cp, "crop_top"); f != nullptr) {
    crop_t = validate_anim_double(*f, join_ptr(entry_ptr, "crop_top"), 0.0, false, ctx);
  }
  if (const json* f = find_field(cp, "crop_bottom"); f != nullptr) {
    crop_b = validate_anim_double(*f, join_ptr(entry_ptr, "crop_bottom"), 0.0, false, ctx);
  }
  validate_crop_pair(crop_l, crop_r, join_ptr(entry_ptr, "crop_left"),
                     join_ptr(entry_ptr, "crop_right"), "INVALID_CROP_HORIZONTAL",
                     "Horizontal (crop_left + crop_right)", ctx);
  validate_crop_pair(crop_t, crop_b, join_ptr(entry_ptr, "crop_top"),
                     join_ptr(entry_ptr, "crop_bottom"), "INVALID_CROP_VERTICAL",
                     "Vertical (crop_top + crop_bottom)", ctx);

  for (const char* bkey : {"flip_x", "flip_y", "mute"}) {
    if (const json* bf = find_field(cp, bkey);
        bf != nullptr && !bf->is_null() && !bf->is_boolean()) {
      ctx.add_error(join_ptr(entry_ptr, bkey), "INVALID_BOOLEAN_FIELD",
                    std::string("Clip param '") + bkey + "' must be a boolean or null.",
                    "Set true or false.");
    }
  }

  if (const json* bm = find_field(cp, "blend_mode"); bm != nullptr && !bm->is_null()) {
    if (!bm->is_string() || !is_valid_blend_mode(bm->get<std::string>())) {
      ctx.add_error(join_ptr(entry_ptr, "blend_mode"), "INVALID_BLEND_MODE",
                    "Invalid blend_mode value.",
                    "Use one of: normal, source_over, add, multiply, screen, overlay, soft_light.");
    }
  }

  if (const json* sm = find_field(cp, "sizing_mode"); sm != nullptr && !sm->is_null()) {
    if (!sm->is_string() || !is_valid_sizing_mode(sm->get<std::string>())) {
      ctx.add_error(join_ptr(entry_ptr, "sizing_mode"), "INVALID_SIZING_MODE",
                    "Invalid sizing_mode value.",
                    "Use \"native_size\" or \"fit_canvas\" (or null to reset to smart default).");
    }
  }

  if (const json* vol = find_field(cp, "volume"); vol != nullptr) {
    validate_anim_double(*vol, join_ptr(entry_ptr, "volume"), 1.0,
                         /*require_non_negative=*/true, ctx);
  }

  for (const char* fkey : {"fade_in", "fade_out"}) {
    const json* ff = find_field(cp, fkey);
    if (ff == nullptr || ff->is_null()) {
      continue;
    }
    const auto ms = as_i64(*ff);
    if (!ms.has_value() || *ms < 0) {
      ctx.add_error(join_ptr(entry_ptr, fkey), "INVALID_FADE_DURATION",
                    std::string("Clip param '") + fkey +
                        "' must be a non-negative integer (ms) or null.",
                    "Set a non-negative integer duration in milliseconds.");
    }
  }

  if (const json* ts = find_field(cp, "text_style"); ts != nullptr) {
    validate_text_style_params(*ts, join_ptr(entry_ptr, "text_style"), /*allow_spans=*/true, ctx);
    if (ts->is_object()) {
      if (const json* tf = find_field(*ts, "text");
          tf != nullptr && tf->is_string() && !tf->get<std::string>().empty()) {
        ctx.clip_params_with_text.insert(clip_key);
      }
    }
  }

  if (const json* vs = find_field(cp, "vector_style"); vs != nullptr) {
    validate_vector_style_field(*vs, join_ptr(entry_ptr, "vector_style"), ctx);
  }

  if (const json* args = find_field(cp, "args"); args != nullptr && !args->is_null()) {
    validate_args_map(*args, join_ptr(entry_ptr, "args"), ctx);
  }
}

void validate_clip_params_section(const json& params, ValidatorContext& ctx) {
  const json* p_clips = find_field(params, "clips");
  if (p_clips == nullptr || p_clips->is_null()) {
    return;
  }
  if (!p_clips->is_object()) {
    ctx.add_error("/params/clips", "INVALID_PARAMS_TYPE", "'params.clips' must be an object.",
                  "Map clip IDs to clip parameter objects.");
    return;
  }
  for (auto it = p_clips->begin(); it != p_clips->end(); ++it) {
    validate_single_clip_params(it.value(), it.key(), join_ptr("/params/clips", it.key()), ctx);
  }
}

void validate_color_grade_args(const json& args, const std::string& args_ptr,
                               ValidatorContext& ctx) {
  if (!args.is_object()) {
    return;
  }
  auto check_lut_space_val = [&](const json& val, const std::string& ptr) {
    if (!val.is_string() || !is_valid_look_lut_space(val.get<std::string>())) {
      ctx.add_error(ptr, "INVALID_PARAM_VALUE",
                    "Builtin 'color_grade' arg 'lut_space' must be one of: srgb, bt709, acescct, linear.",
                    "Use \"srgb\", \"bt709\", \"acescct\", or \"linear\".");
    }
  };
  for (auto it = args.begin(); it != args.end(); ++it) {
    const std::string& arg_name = it.key();
    const std::string arg_ptr = join_ptr(args_ptr, arg_name);
    if (!is_valid_color_grade_arg(arg_name)) {
      ctx.add_error(
          arg_ptr, "UNKNOWN_EFFECT_ARG",
          "Unknown arg '" + arg_name + "' for builtin effect 'color_grade'.",
          "Valid params for 'color_grade': [wb_gain, in_black, in_white, gamma, out_black, "
          "out_white, lut_space, lut_intensity, intensity].");
      continue;
    }
    if (arg_name == "lut_space") {
      const json& field = it.value();
      if (field.is_object()) {
        if (const json* v = find_field(field, "value"); v != nullptr && !v->is_null()) {
          check_lut_space_val(*v, join_ptr(arg_ptr, "value"));
        }
        if (const json* kfs = find_field(field, "keyframes"); kfs != nullptr && kfs->is_array()) {
          const std::string kfs_ptr = join_ptr(arg_ptr, "keyframes");
          for (std::size_t i = 0; i < kfs->size(); ++i) {
            if ((*kfs)[i].is_object()) {
              if (const json* kv = find_field((*kfs)[i], "v"); kv != nullptr) {
                check_lut_space_val(*kv, join_ptr(join_index(kfs_ptr, i), "v"));
              }
            }
          }
        }
      } else if (!field.is_null()) {
        check_lut_space_val(field, arg_ptr);
      }
    }
  }
}

void validate_clahe_args(const json& args, const std::string& args_ptr, ValidatorContext& ctx) {
  if (!args.is_object()) {
    return;
  }
  for (auto it = args.begin(); it != args.end(); ++it) {
    const std::string& arg_name = it.key();
    if (!is_valid_clahe_arg(arg_name)) {
      ctx.add_error(
          join_ptr(args_ptr, arg_name), "UNKNOWN_EFFECT_ARG",
          "Unknown arg '" + arg_name + "' for builtin effect 'clahe'.",
          "Valid params for 'clahe': [clip_limit, tiles_x, tiles_y, strength, global_blend].");
    }
  }
}

void validate_single_effect_params(const json& ep, const std::string& effect_id,
                                   const std::string& entry_ptr, ValidatorContext& ctx) {
  if (ep.is_null()) {
    return;
  }
  if (!ep.is_object()) {
    ctx.add_error(entry_ptr, "INVALID_PARAMS_TYPE",
                  "Effect params entry must be an object or null.",
                  "Provide {\"bypass\": false, \"args\": {...}}.");
    return;
  }
  static constexpr std::array<std::string_view, 2> kEffectParamFields = {"bypass", "args"};
  validate_known_fields(
      ep, entry_ptr, kEffectParamFields, ctx,
      "Allowed params.effects.<id> fields are 'bypass' and 'args' (place named effect uniforms "
      "inside \"args\": { ... }).");

  if (const json* bp = find_field(ep, "bypass");
      bp != nullptr && !bp->is_null() && !bp->is_boolean()) {
    ctx.add_error(join_ptr(entry_ptr, "bypass"), "INVALID_BOOLEAN_FIELD",
                  "Effect param 'bypass' must be a boolean or null.", "Set true or false.");
  }

  const json* args = find_field(ep, "args");
  if (args == nullptr || args->is_null()) {
    return;
  }
  const std::string args_ptr = join_ptr(entry_ptr, "args");
  validate_args_map(*args, args_ptr, ctx);
  if (const auto fx_it = ctx.effect_instances.find(effect_id);
      fx_it != ctx.effect_instances.end()) {
    if (fx_it->second.builtin == "color_grade") {
      validate_color_grade_args(*args, args_ptr, ctx);
    } else if (fx_it->second.builtin == "clahe") {
      validate_clahe_args(*args, args_ptr, ctx);
    }
  }
}

void validate_effect_params_section(const json& params, ValidatorContext& ctx) {
  const json* p_effects = find_field(params, "effects");
  if (p_effects == nullptr || p_effects->is_null()) {
    return;
  }
  if (!p_effects->is_object()) {
    ctx.add_error("/params/effects", "INVALID_PARAMS_TYPE",
                  "'params.effects' must be an object.",
                  "Map effect/transition IDs to {bypass, args}.");
    return;
  }
  for (auto it = p_effects->begin(); it != p_effects->end(); ++it) {
    validate_single_effect_params(it.value(), it.key(), join_ptr("/params/effects", it.key()), ctx);
  }
}

}  // namespace

void validate_params(const json& root, ValidatorContext& ctx) {
  const json* params = find_field(root, "params");
  if (params == nullptr) {
    return;
  }
  if (!params->is_object()) {
    ctx.add_error("/params", "INVALID_PARAMS_TYPE", "'params' must be a JSON object.",
                  "Provide {\"tracks\": {...}, \"clips\": {...}, \"effects\": {...}}.");
    return;
  }

  static constexpr std::array<std::string_view, 3> kParamsFields = {"tracks", "clips", "effects"};
  validate_known_fields(*params, "/params", kParamsFields, ctx,
                        "Allowed params sections are 'tracks', 'clips', and 'effects'.");

  validate_track_params_section(*params, ctx);
  validate_clip_params_section(*params, ctx);
  validate_effect_params_section(*params, ctx);
}

}  // namespace yacut::draft::validator_detail
