// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/draft/draft_validator_internal.hpp"

#include <cmath>
#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace yacut::draft::validator_detail {

namespace {

void validate_keyframe_timing(const json& kf_item, const std::string& kf_ptr,
                              ValidatorContext& ctx) {
  const json* easing_field = find_field(kf_item, "easing");
  const char* easing_key = "easing";
  if (easing_field == nullptr) {
    easing_field = find_field(kf_item, "interp");
    easing_key = "interp";
  }
  if (easing_field != nullptr) {
    if (!easing_field->is_string() ||
        !core::parse_easing_kind(easing_field->get<std::string>()).has_value()) {
      ctx.add_error(join_ptr(kf_ptr, easing_key), "INVALID_EASING",
                    "Invalid keyframe easing curve.",
                    "Use one of: linear, hold, ease_in, ease_out, ease_in_out, bezier, handles.");
    }
  }

  if (const json* ease_field = find_field(kf_item, "ease"); ease_field != nullptr) {
    bool valid_ease = ease_field->is_array() && ease_field->size() == 4U;
    if (valid_ease) {
      for (std::size_t i = 0; i < 4U; ++i) {
        if (!(*ease_field)[i].is_number() || !std::isfinite((*ease_field)[i].get<double>())) {
          valid_ease = false;
          break;
        }
      }
    }
    if (!valid_ease) {
      ctx.add_error(join_ptr(kf_ptr, "ease"), "INVALID_BEZIER_EASE",
                    "Keyframe 'ease' must be an array of 4 finite numbers [x1, y1, x2, y2].",
                    "Example: \"ease\": [0.42, 0.0, 0.58, 1.0].");
    }
  }

  for (const char* handle_key : {"in_handle", "out_handle"}) {
    if (const json* h = find_field(kf_item, handle_key); h != nullptr) {
      bool valid_h = h->is_array() && h->size() == 2U && (*h)[0].is_number() &&
                     (*h)[1].is_number() && std::isfinite((*h)[0].get<double>()) &&
                     std::isfinite((*h)[1].get<double>());
      if (!valid_h) {
        ctx.add_error(join_ptr(kf_ptr, handle_key), "INVALID_KEYFRAME_HANDLE",
                      std::string("Keyframe '") + handle_key +
                          "' must be an array of 2 finite numbers [dt, dv].",
                      "Provide [dt, dv] with finite numbers.");
      }
    }
  }
}

bool validate_anim_scalar_for_type(const json& val, core::AnimValueType type,
                                   const std::string& ptr, ValidatorContext& ctx) {
  auto check_vec = [&](std::size_t n) -> bool {
    if (!val.is_array() || val.size() != n) {
      ctx.add_error(ptr, "INVALID_PARAM_VALUE",
                    "Expected numeric array of length " + std::to_string(n) + ".",
                    "Provide [" + std::to_string(n) + " finite numbers].");
      return false;
    }
    for (std::size_t i = 0; i < n; ++i) {
      if (!val[i].is_number() || !std::isfinite(val[i].get<double>())) {
        ctx.add_error(join_index(ptr, i), "NON_FINITE_NUMBER",
                      "Vector element must be a finite number.",
                      "Use a finite number.");
        return false;
      }
    }
    return true;
  };

  switch (type) {
    case core::AnimValueType::f64:
      if (!val.is_number() || !std::isfinite(val.get<double>())) {
        ctx.add_error(ptr, "INVALID_PARAM_VALUE", "Expected a finite number for f64 value.",
                      "Provide a finite floating-point number.");
        return false;
      }
      return true;
    case core::AnimValueType::i64:
      if (!as_i64(val).has_value()) {
        ctx.add_error(ptr, "INVALID_PARAM_VALUE", "Expected a 64-bit integer for i64 value.",
                      "Provide an integer within int64 range.");
        return false;
      }
      return true;
    case core::AnimValueType::big_number:
      if (val.is_string()) {
        if (!core::BigNumber::from_string(val.get<std::string>()).has_value()) {
          ctx.add_error(ptr, "INVALID_PARAM_VALUE", "Invalid decimal string for bignumber.",
                        "Provide a decimal numeric string such as \"12345.67\".");
          return false;
        }
        return true;
      }
      if (val.is_number()) {
        return true;
      }
      ctx.add_error(ptr, "INVALID_PARAM_VALUE", "Expected decimal string or number for bignumber.",
                    "Provide a decimal string or number.");
      return false;
    case core::AnimValueType::boolean:
      if (!val.is_boolean()) {
        ctx.add_error(ptr, "INVALID_PARAM_VALUE", "Expected boolean value.",
                      "Use true or false.");
        return false;
      }
      return true;
    case core::AnimValueType::vec2:
      return check_vec(2U);
    case core::AnimValueType::vec3:
      return check_vec(3U);
    case core::AnimValueType::vec4:
      return check_vec(4U);
    case core::AnimValueType::color_rgba:
      if (val.is_string()) {
        if (!is_valid_hex_color_rgba(val.get<std::string>())) {
          ctx.add_error(ptr, "INVALID_PARAM_VALUE",
                        "Invalid hex color string for rgba value.",
                        "Use #RGB, #RGBA, #RRGGBB, #RRGGBBAA, or [r, g, b, a].");
          return false;
        }
        return true;
      }
      return check_vec(4U);
    case core::AnimValueType::string:
      if (!val.is_string()) {
        ctx.add_error(ptr, "INVALID_PARAM_VALUE", "Expected string value.",
                      "Provide a JSON string.");
        return false;
      }
      return true;
  }
  return false;
}

std::optional<core::AnimValueType> infer_literal_type(const json& val) {
  if (val.is_boolean()) return core::AnimValueType::boolean;
  if (val.is_number()) return core::AnimValueType::f64;
  if (val.is_string()) return core::AnimValueType::string;
  if (val.is_array()) {
    for (const json& elem : val) {
      if (!elem.is_number()) return std::nullopt;
    }
    if (val.size() == 2U) return core::AnimValueType::vec2;
    if (val.size() == 3U) return core::AnimValueType::vec3;
    if (val.size() == 4U) return core::AnimValueType::vec4;
  }
  return std::nullopt;
}

}  // namespace

// 校验 AnimDouble，并在有效时可选返回解析后的 AnimTrack<double> 供裁剪不变量检查。
std::optional<core::AnimTrack<double>> validate_anim_double(
    const json& field, const std::string& ptr, double default_val, bool require_non_negative,
    ValidatorContext& ctx) {
  if (field.is_null()) {
    return core::AnimTrack<double>(default_val);
  }
  if (field.is_number()) {
    const double val = field.get<double>();
    if (!std::isfinite(val)) {
      ctx.add_error(ptr, "NON_FINITE_NUMBER", "Numeric value must be finite.",
                    "Replace NaN/Infinity with a finite number.");
      return std::nullopt;
    }
    if (require_non_negative && val < 0.0) {
      ctx.add_warning(ptr, "NEGATIVE_CLAMPED_VALUE",
                      "Negative value will be clamped to 0.0 by parser.",
                      "Use a non-negative number >= 0.0.");
    }
    return core::AnimTrack<double>(val);
  }
  if (field.is_object()) {
    static constexpr std::array<std::string_view, 1> kAnimDoubleObjFields = {"keyframes"};
    validate_known_fields(field, ptr, kAnimDoubleObjFields, ctx,
                          "Animated numeric track object only accepts 'keyframes'.");
    const json* kfs = find_field(field, "keyframes");
    if (kfs == nullptr || !kfs->is_array()) {
      ctx.add_error(ptr, "INVALID_KEYFRAMES",
                    "Keyframe object must contain a 'keyframes' array.",
                    "Use {\"keyframes\": [{\"t\": 0, \"v\": 1.0}, ...]}.");
      return std::nullopt;
    }
    const std::string kfs_ptr = join_ptr(ptr, "keyframes");
    std::vector<core::AnimKeyframe<double>> parsed_frames;
    parsed_frames.reserve(kfs->size());
    std::optional<double> prev_t;
    bool all_valid = true;

    for (std::size_t i = 0; i < kfs->size(); ++i) {
      const json& item = (*kfs)[i];
      const std::string item_ptr = join_index(kfs_ptr, i);
      if (!item.is_object()) {
        ctx.add_error(item_ptr, "INVALID_KEYFRAMES", "Keyframe entry must be an object.",
                      "Provide {\"t\": <number>, \"v\": <number>}.");
        all_valid = false;
        continue;
      }
      static constexpr std::array<std::string_view, 8> kAnimDoubleKfFields = {
          "t", "v", "easing", "interp", "ease", "in_handle", "out_handle", "mode",
      };
      validate_known_fields(
          item, item_ptr, kAnimDoubleKfFields, ctx,
          "Allowed keyframe fields: t, v, easing (or interp), ease, in_handle, out_handle, mode.");
      const json* t_field = find_field(item, "t");
      const json* v_field = find_field(item, "v");
      if (t_field == nullptr || !t_field->is_number()) {
        ctx.add_error(join_ptr(item_ptr, "t"), "INVALID_KEYFRAMES",
                      "Keyframe 't' must be a finite number.",
                      "Provide numeric timestamp \"t\".");
        all_valid = false;
      } else {
        const double t_val = t_field->get<double>();
        if (!std::isfinite(t_val)) {
          ctx.add_error(join_ptr(item_ptr, "t"), "NON_FINITE_NUMBER",
                        "Keyframe timestamp 't' must be finite.",
                        "Use a finite timestamp.");
          all_valid = false;
        } else {
          if (prev_t.has_value() && t_val < *prev_t) {
            ctx.add_error(join_ptr(item_ptr, "t"), "KEYFRAME_TIME_DECREASING",
                          "Keyframe timestamps must be non-decreasing (" + std::to_string(t_val) +
                              " < " + std::to_string(*prev_t) + ").",
                          "Sort keyframes in ascending order of 't'.");
            all_valid = false;
          }
          prev_t = t_val;
        }
      }

      if (v_field == nullptr || !v_field->is_number()) {
        ctx.add_error(join_ptr(item_ptr, "v"), "INVALID_KEYFRAMES",
                      "Keyframe 'v' must be a finite number.",
                      "Provide numeric value \"v\".");
        all_valid = false;
      } else {
        const double v_val = v_field->get<double>();
        if (!std::isfinite(v_val)) {
          ctx.add_error(join_ptr(item_ptr, "v"), "NON_FINITE_NUMBER",
                        "Keyframe value 'v' must be finite.",
                        "Use a finite number.");
          all_valid = false;
        } else if (require_non_negative && v_val < 0.0) {
          ctx.add_warning(join_ptr(item_ptr, "v"), "NEGATIVE_CLAMPED_VALUE",
                          "Negative keyframe value will be clamped to 0.0.",
                          "Use a non-negative number >= 0.0.");
        }
      }

      validate_keyframe_timing(item, item_ptr, ctx);

      if (all_valid && t_field != nullptr && t_field->is_number() && v_field != nullptr &&
          v_field->is_number()) {
        core::AnimKeyframe<double> kf;
        kf.t = t_field->get<double>();
        kf.value = v_field->get<double>();
        parsed_frames.push_back(kf);
      }
    }

    if (!all_valid) {
      return std::nullopt;
    }
    if (parsed_frames.empty()) {
      return core::AnimTrack<double>(default_val);
    }
    return core::AnimTrack<double>::from_keyframes(std::move(parsed_frames));
  }

  ctx.add_error(ptr, "INVALID_PARAM_VALUE",
                "Expected a finite number, keyframe object, or null.",
                "Provide a numeric literal or {\"keyframes\": [...]}.");
  return std::nullopt;
}

void validate_anim_value(const json& field, const std::string& ptr, ValidatorContext& ctx) {
  if (field.is_null()) {
    return;
  }
  if (!field.is_object()) {
    const auto inferred = infer_literal_type(field);
    if (!inferred.has_value()) {
      ctx.add_error(ptr, "INVALID_PARAM_VALUE",
                    "Unsupported effect argument literal type.",
                    "Use number, bool, string, [2..4] numeric array, or typed object.");
      return;
    }
    validate_anim_scalar_for_type(field, *inferred, ptr, ctx);
    return;
  }

  static constexpr std::array<std::string_view, 3> kAnimValueObjFields = {
      "type", "value", "keyframes",
  };
  validate_known_fields(field, ptr, kAnimValueObjFields, ctx,
                        "Allowed effect arg object fields: type, value, keyframes.");

  std::optional<core::AnimValueType> value_type;
  if (const json* type_field = find_field(field, "type"); type_field != nullptr) {
    if (!type_field->is_string()) {
      ctx.add_error(join_ptr(ptr, "type"), "INVALID_ANIM_VALUE_TYPE",
                    "Effect argument 'type' must be a string.",
                    "Use one of: f64, i64, bignumber, bool, vec2, vec3, vec4, rgba, string.");
      return;
    }
    value_type = core::parse_anim_value_type(type_field->get<std::string>());
    if (!value_type.has_value()) {
      ctx.add_error(join_ptr(ptr, "type"), "INVALID_ANIM_VALUE_TYPE",
                    "Unknown effect argument type '" + type_field->get<std::string>() + "'.",
                    "Use one of: f64, i64, bignumber, bool, vec2, vec3, vec4, rgba, string.");
      return;
    }
  }

  const json* kfs = find_field(field, "keyframes");
  const json* val = find_field(field, "value");
  if (kfs == nullptr && val == nullptr) {
    ctx.add_error(ptr, "INVALID_PARAM_VALUE",
                  "Effect argument object must contain 'value' or 'keyframes'.",
                  "Add \"value\": ... or \"keyframes\": [...].");
    return;
  }

  if (kfs != nullptr) {
    const std::string kfs_ptr = join_ptr(ptr, "keyframes");
    if (!kfs->is_array()) {
      ctx.add_error(kfs_ptr, "INVALID_KEYFRAMES", "'keyframes' must be an array.",
                    "Provide an array of {t, v} objects.");
      return;
    }
    if (!value_type.has_value()) {
      for (const json& item : *kfs) {
        if (const json* v = find_field(item, "v"); v != nullptr) {
          value_type = infer_literal_type(*v);
          if (value_type.has_value()) {
            break;
          }
        }
      }
      if (!value_type.has_value()) {
        ctx.add_error(kfs_ptr, "INVALID_KEYFRAMES",
                      "Cannot infer value type from keyframes.",
                      "Specify explicit \"type\" or valid keyframe 'v' values.");
        return;
      }
    }

    std::optional<double> prev_t;
    for (std::size_t i = 0; i < kfs->size(); ++i) {
      const json& item = (*kfs)[i];
      const std::string item_ptr = join_index(kfs_ptr, i);
      if (!item.is_object()) {
        ctx.add_error(item_ptr, "INVALID_KEYFRAMES", "Keyframe entry must be an object.",
                      "Provide {\"t\": <number>, \"v\": <value>}.");
        continue;
      }
      static constexpr std::array<std::string_view, 10> kAnimValueKfFields = {
          "t", "v", "easing", "interp", "ease", "in_handle", "out_handle", "in_spatial",
          "out_spatial", "mode",
      };
      validate_known_fields(item, item_ptr, kAnimValueKfFields, ctx,
                            "Allowed effect keyframe fields: t, v, easing, ease, in_handle, "
                            "out_handle, in_spatial, out_spatial, mode.");
      const json* t_field = find_field(item, "t");
      const json* v_field = find_field(item, "v");
      if (t_field == nullptr || !t_field->is_number()) {
        ctx.add_error(join_ptr(item_ptr, "t"), "INVALID_KEYFRAMES",
                      "Keyframe 't' must be a finite number.", "Provide numeric timestamp 't'.");
      } else {
        const double t_val = t_field->get<double>();
        if (!std::isfinite(t_val)) {
          ctx.add_error(join_ptr(item_ptr, "t"), "NON_FINITE_NUMBER",
                        "Keyframe timestamp 't' must be finite.", "Use a finite timestamp.");
        } else {
          if (prev_t.has_value() && t_val < *prev_t) {
            ctx.add_error(join_ptr(item_ptr, "t"), "KEYFRAME_TIME_DECREASING",
                          "Keyframe timestamps must be non-decreasing (" + std::to_string(t_val) +
                              " < " + std::to_string(*prev_t) + ").",
                          "Sort keyframes in ascending order of 't'.");
          }
          prev_t = t_val;
        }
      }
      if (v_field == nullptr) {
        ctx.add_error(join_ptr(item_ptr, "v"), "INVALID_KEYFRAMES",
                      "Keyframe is missing 'v'.", "Provide value 'v'.");
      } else {
        validate_anim_scalar_for_type(*v_field, *value_type, join_ptr(item_ptr, "v"), ctx);
      }
      validate_keyframe_timing(item, item_ptr, ctx);
    }
    return;
  }

  // value != nullptr
  if (!value_type.has_value()) {
    value_type = infer_literal_type(*val);
    if (!value_type.has_value()) {
      ctx.add_error(join_ptr(ptr, "value"), "INVALID_PARAM_VALUE",
                    "Cannot infer value type for effect argument.",
                    "Specify \"type\" explicitly or use a supported literal.");
      return;
    }
  }
  validate_anim_scalar_for_type(*val, *value_type, join_ptr(ptr, "value"), ctx);
}

bool validate_scalar_for_declared_type(const json& val, core::AnimValueType type,
                                       const std::string& ptr, ValidatorContext& ctx) {
  return validate_anim_scalar_for_type(val, type, ptr, ctx);
}

void validate_anim_color(const json& field, const std::string& ptr, ValidatorContext& ctx) {
  if (field.is_null()) {
    return;
  }
  if (!field.is_object()) {
    validate_anim_scalar_for_type(field, core::AnimValueType::color_rgba, ptr, ctx);
    return;
  }

  static constexpr std::array<std::string_view, 3> kAnimColorObjFields = {
      "type", "value", "keyframes",
  };
  validate_known_fields(field, ptr, kAnimColorObjFields, ctx,
                        "Allowed animated color fields: type, value, keyframes.");

  if (const json* tf = find_field(field, "type"); tf != nullptr) {
    if (!tf->is_string()) {
      ctx.add_error(join_ptr(ptr, "type"), "INVALID_ANIM_VALUE_TYPE",
                    "Color 'type' must be a string.", "Use \"rgba\" (or omit 'type').");
      return;
    }
    const auto parsed_t = core::parse_anim_value_type(tf->get<std::string>());
    if (!parsed_t.has_value() || *parsed_t != core::AnimValueType::color_rgba) {
      ctx.add_error(join_ptr(ptr, "type"), "INVALID_ANIM_VALUE_TYPE",
                    "Expected color type 'rgba' / 'color_rgba'.",
                    "Use \"type\": \"rgba\" or omit 'type'.");
      return;
    }
  }

  const json* kfs = find_field(field, "keyframes");
  const json* val = find_field(field, "value");
  if (kfs == nullptr && val == nullptr) {
    ctx.add_error(ptr, "INVALID_PARAM_VALUE",
                  "Color object must contain 'value' or 'keyframes'.",
                  "Provide \"value\": \"#38BDF8\" or \"keyframes\": [...].");
    return;
  }
  if (kfs != nullptr) {
    const std::string kfs_ptr = join_ptr(ptr, "keyframes");
    if (!kfs->is_array() || kfs->empty()) {
      ctx.add_error(kfs_ptr, "INVALID_KEYFRAMES", "'keyframes' must be a non-empty array.",
                    "Provide an array of {t, v} color keyframes.");
      return;
    }
    std::optional<double> prev_t;
    for (std::size_t i = 0; i < kfs->size(); ++i) {
      const json& item = (*kfs)[i];
      const std::string item_ptr = join_index(kfs_ptr, i);
      if (!item.is_object()) {
        ctx.add_error(item_ptr, "INVALID_KEYFRAMES", "Keyframe entry must be an object.",
                      "Provide {\"t\": <number>, \"v\": <color>}.");
        continue;
      }
      static constexpr std::array<std::string_view, 8> kColorKfFields = {
          "t", "v", "easing", "interp", "ease", "in_handle", "out_handle", "mode",
      };
      validate_known_fields(item, item_ptr, kColorKfFields, ctx,
                            "Allowed color keyframe fields: t, v, easing, ease, in_handle, "
                            "out_handle, mode.");
      const json* t_f = find_field(item, "t");
      const json* v_f = find_field(item, "v");
      if (t_f == nullptr || !t_f->is_number() || !std::isfinite(t_f->get<double>())) {
        ctx.add_error(join_ptr(item_ptr, "t"), "INVALID_KEYFRAMES",
                      "Keyframe 't' must be a finite number.", "Provide numeric timestamp 't'.");
      } else {
        const double tv = t_f->get<double>();
        if (prev_t.has_value() && tv < *prev_t) {
          ctx.add_error(join_ptr(item_ptr, "t"), "KEYFRAME_TIME_DECREASING",
                        "Keyframe timestamps must be non-decreasing.",
                        "Sort keyframes in ascending order of 't'.");
        }
        prev_t = tv;
      }
      if (v_f == nullptr) {
        ctx.add_error(join_ptr(item_ptr, "v"), "INVALID_KEYFRAMES",
                      "Keyframe is missing 'v'.", "Provide color value 'v'.");
      } else {
        validate_anim_scalar_for_type(*v_f, core::AnimValueType::color_rgba,
                                      join_ptr(item_ptr, "v"), ctx);
      }
      validate_keyframe_timing(item, item_ptr, ctx);
    }
    return;
  }
  validate_anim_scalar_for_type(*val, core::AnimValueType::color_rgba, join_ptr(ptr, "value"), ctx);
}

namespace {

bool is_unwrapped_json_arg_literal(const json& field) {
  if (field.is_array()) {
    return !infer_literal_type(field).has_value();
  }
  if (field.is_object()) {
    if (find_field(field, "type") != nullptr || find_field(field, "keyframes") != nullptr) {
      return false;
    }
    if (field.size() == 1U) {
      if (const json* vf = find_field(field, "value");
          vf != nullptr && infer_literal_type(*vf).has_value()) {
        return false;
      }
    }
    return true;
  }
  return false;
}

bool is_scalar_compatible_with_schema_type(const json& scalar_val, core::AnimValueType expected) {
  switch (expected) {
    case core::AnimValueType::f64:
      return scalar_val.is_number() && std::isfinite(scalar_val.get<double>());
    case core::AnimValueType::i64:
      return as_i64(scalar_val).has_value();
    case core::AnimValueType::big_number:
      return scalar_val.is_number() ||
             (scalar_val.is_string() &&
              core::BigNumber::from_string(scalar_val.get<std::string>()).has_value());
    case core::AnimValueType::boolean:
      return scalar_val.is_boolean();
    case core::AnimValueType::vec2:
      return infer_literal_type(scalar_val) == core::AnimValueType::vec2;
    case core::AnimValueType::vec3:
      return infer_literal_type(scalar_val) == core::AnimValueType::vec3;
    case core::AnimValueType::vec4:
      return infer_literal_type(scalar_val) == core::AnimValueType::vec4;
    case core::AnimValueType::color_rgba:
      return infer_literal_type(scalar_val) == core::AnimValueType::vec4 ||
             (scalar_val.is_string() && is_valid_hex_color_rgba(scalar_val.get<std::string>()));
    case core::AnimValueType::string:
      return scalar_val.is_string();
  }
  return false;
}

}  // namespace

void validate_arg_value_or_json(const json& field, const std::string& ptr,
                                const ValidatorContext::InlineParamMeta* schema,
                                ValidatorContext& ctx) {
  if (field.is_null()) {
    return;
  }

  // 1) Explicit {"type": "json", ...}
  if (field.is_object()) {
    if (const json* tf = find_field(field, "type");
        tf != nullptr && tf->is_string() && tf->get<std::string>() == "json") {
      static constexpr std::array<std::string_view, 3> kJsonArgFields = {
          "type", "value", "keyframes",
      };
      validate_known_fields(field, ptr, kJsonArgFields, ctx,
                            "Allowed 'json' arg fields are 'type' and 'value'.");
      if (find_field(field, "keyframes") != nullptr) {
        ctx.add_error(join_ptr(ptr, "keyframes"), "NON_ANIMATABLE_JSON_PARAM",
                      "Structured 'json' argument cannot use 'keyframes' interpolation.",
                      "Provide a static JSON value under '\"value\": ...' instead of 'keyframes'.");
        return;
      }
      if (find_field(field, "value") == nullptr) {
        ctx.add_error(ptr, "INVALID_PARAM_VALUE",
                      "Argument with '\"type\": \"json\"' must provide a 'value' field.",
                      "Add '\"value\": <json>'.");
        return;
      }
      if (schema != nullptr && !schema->is_json) {
        ctx.add_error(ptr, "MISMATCHED_EFFECT_PARAM_TYPE",
                      "Argument has type 'json', but inline_effect parameter expects '" +
                          std::string(core::anim_value_type_name(schema->type)) + "'.",
                      "Provide a value matching the declared inline_effect parameter type.");
      }
      return;
    }
  }

  // 2) Unwrapped plain JSON object {...} or structured JSON array [{...}, ...]
  if (is_unwrapped_json_arg_literal(field)) {
    if (schema != nullptr && !schema->is_json) {
      ctx.add_error(ptr, "MISMATCHED_EFFECT_PARAM_TYPE",
                    "Structured JSON object/array passed to non-json inline_effect parameter of type '" +
                        std::string(core::anim_value_type_name(schema->type)) + "'.",
                    "Provide a scalar/vector/keyframe value matching '" +
                        std::string(core::anim_value_type_name(schema->type)) + "'.");
    }
    return;
  }

  // 3) Standard AnimValue (scalar literal or {type?, value/keyframes})
  const std::size_t errors_before = ctx.report.issues.size();
  validate_anim_value(field, ptr, ctx);
  if (ctx.report.issues.size() > errors_before || schema == nullptr) {
    return;
  }

  if (schema->is_json) {
    ctx.add_error(
        ptr, "MISMATCHED_EFFECT_PARAM_TYPE",
        "Inline effect parameter is declared as type 'json', but received a non-json AnimValue.",
        "Wrap the value in '{\"type\": \"json\", \"value\": ...}' or pass a JSON object/structured array.");
    return;
  }

  if (field.is_object()) {
    const json* tf = find_field(field, "type");
    const json* kfs = find_field(field, "keyframes");
    const json* vf = find_field(field, "value");
    if (!schema->animatable && kfs != nullptr && kfs->is_array() && kfs->size() >= 2U) {
      ctx.add_error(join_ptr(ptr, "keyframes"), "NON_ANIMATABLE_PARAM",
                    "Parameter is declared with 'animatable': false and cannot use keyframes.",
                    "Pass a static value instead of 'keyframes'.");
      return;
    }
    if (tf != nullptr && tf->is_string()) {
      const auto explicit_t = core::parse_anim_value_type(tf->get<std::string>());
      if (explicit_t.has_value() && *explicit_t != schema->type) {
        ctx.add_error(ptr, "MISMATCHED_EFFECT_PARAM_TYPE",
                      "Argument explicitly declares type '" + tf->get<std::string>() +
                          "', which does not match inline_effect parameter type '" +
                          std::string(core::anim_value_type_name(schema->type)) + "'.",
                      "Use type '" + std::string(core::anim_value_type_name(schema->type)) + "'.");
      }
      return;
    }
    if (vf != nullptr && !is_scalar_compatible_with_schema_type(*vf, schema->type)) {
      ctx.add_error(join_ptr(ptr, "value"), "MISMATCHED_EFFECT_PARAM_TYPE",
                    "Argument value does not match inline_effect parameter type '" +
                        std::string(core::anim_value_type_name(schema->type)) + "'.",
                    "Provide a value compatible with '" +
                        std::string(core::anim_value_type_name(schema->type)) + "'.");
    } else if (kfs != nullptr && kfs->is_array()) {
      for (std::size_t i = 0; i < kfs->size(); ++i) {
        if (const json* kv = find_field((*kfs)[i], "v");
            kv != nullptr && !is_scalar_compatible_with_schema_type(*kv, schema->type)) {
          ctx.add_error(join_ptr(join_index(join_ptr(ptr, "keyframes"), i), "v"),
                        "MISMATCHED_EFFECT_PARAM_TYPE",
                        "Keyframe value does not match inline_effect parameter type '" +
                            std::string(core::anim_value_type_name(schema->type)) + "'.",
                        "Provide keyframe values compatible with '" +
                            std::string(core::anim_value_type_name(schema->type)) + "'.");
          break;
        }
      }
    }
    return;
  }

  if (!is_scalar_compatible_with_schema_type(field, schema->type)) {
    ctx.add_error(ptr, "MISMATCHED_EFFECT_PARAM_TYPE",
                  "Argument literal does not match inline_effect parameter type '" +
                      std::string(core::anim_value_type_name(schema->type)) + "'.",
                  "Provide a value compatible with '" +
                      std::string(core::anim_value_type_name(schema->type)) + "'.");
  }
}

}  // namespace yacut::draft::validator_detail
