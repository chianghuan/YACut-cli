// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/numeric_cast.hpp"
#include "yacut/draft/draft_loader_internal.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace yacut::draft::detail {
namespace {

using nlohmann::json;

template <typename T>
void parse_keyframe_timing_fields(const json& item, core::AnimKeyframe<T>& kf,
                                  const std::string& kf_label,
                                  std::vector<std::string>* warnings) {
  const json* easing_field = find_field(item, "easing");
  if (easing_field == nullptr) {
    easing_field = find_field(item, "interp");
  }
  if (easing_field != nullptr) {
    if (easing_field->is_string()) {
      if (const auto parsed = core::parse_easing_kind(easing_field->get<std::string>());
          parsed.has_value()) {
        kf.easing = *parsed;
      } else {
        push_warning(warnings, kf_label + ": unknown easing; using linear");
      }
    } else {
      push_warning(warnings, kf_label + ": easing must be a string; ignored");
    }
  }
  if (const json* ease_field = find_field(item, "ease"); ease_field != nullptr) {
    if (ease_field->is_array() && ease_field->size() == 4U &&
        (*ease_field)[0].is_number() && (*ease_field)[1].is_number() &&
        (*ease_field)[2].is_number() && (*ease_field)[3].is_number()) {
      const auto x1 = core::try_double_to_float((*ease_field)[0].get<double>());
      const auto y1 = core::try_double_to_float((*ease_field)[1].get<double>());
      const auto x2 = core::try_double_to_float((*ease_field)[2].get<double>());
      const auto y2 = core::try_double_to_float((*ease_field)[3].get<double>());
      if (x1 && y1 && x2 && y2) {
        kf.ease = {*x1, *y1, *x2, *y2};
      } else {
        push_warning(warnings, kf_label + ": ease values out of float range; ignored");
      }
    } else {
      push_warning(warnings, kf_label + ": ease must be [x1,y1,x2,y2]; ignored");
    }
  }
  const auto read_handle = [&](const char* key, double& dt, double& dv) {
    const json* h = find_field(item, key);
    if (h == nullptr) {
      return;
    }
    if (h->is_array() && h->size() == 2U && (*h)[0].is_number() && (*h)[1].is_number()) {
      const double hdt = (*h)[0].get<double>();
      const double hdv = (*h)[1].get<double>();
      if (std::isfinite(hdt) && std::isfinite(hdv)) {
        dt = hdt;
        dv = hdv;
      }
    } else {
      push_warning(warnings, kf_label + "." + key + ": must be [dt, dv]; ignored");
    }
  };
  read_handle("in_handle", kf.in_dt, kf.in_dv);
  read_handle("out_handle", kf.out_dt, kf.out_dv);
}

template <typename T>
void serialize_keyframe_timing_fields(const core::AnimKeyframe<T>& kf, json& item) {
  if (kf.easing != core::EasingKind::linear) {
    item["easing"] = std::string(core::easing_kind_name(kf.easing));
  }
  if (kf.easing == core::EasingKind::bezier) {
    item["ease"] = json::array({kf.ease[0], kf.ease[1], kf.ease[2], kf.ease[3]});
  }
  if (kf.in_dt != 0.0 || kf.in_dv != 0.0) {
    item["in_handle"] = json::array({kf.in_dt, kf.in_dv});
  }
  if (kf.out_dt != 0.0 || kf.out_dv != 0.0) {
    item["out_handle"] = json::array({kf.out_dt, kf.out_dv});
  }
}

// ---------- 泛型 AnimValue JSON 解析与序列化（覆盖全部 9 种 AnimValueType） ----------

template <typename T>
std::optional<T> parse_scalar_json(const json& val);

template <>
std::optional<double> parse_scalar_json<double>(const json& val) {
  if (!val.is_number()) {
    return std::nullopt;
  }
  const double d = val.get<double>();
  return std::isfinite(d) ? std::optional<double>(d) : std::nullopt;
}

template <std::size_t N>
std::optional<std::array<double, N>> parse_double_array(const json& val) {
  if (!val.is_array() || val.size() != N) {
    return std::nullopt;
  }
  std::array<double, N> out{};
  for (std::size_t i = 0; i < N; ++i) {
    const auto elem = parse_scalar_json<double>(val[i]);
    if (!elem.has_value()) {
      return std::nullopt;
    }
    out[i] = *elem;
  }
  return out;
}

template <>
std::optional<std::int64_t> parse_scalar_json<std::int64_t>(const json& val) {
  if (val.is_number_unsigned()) {
    const auto raw = val.get<std::uint64_t>();
    if (raw > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
      return std::nullopt;
    }
    return static_cast<std::int64_t>(raw);
  }
  if (!val.is_number_integer()) {
    return std::nullopt;
  }
  return val.get<std::int64_t>();
}

template <>
std::optional<core::BigNumber> parse_scalar_json<core::BigNumber>(const json& val) {
  if (val.is_string()) {
    return core::BigNumber::from_string(val.get<std::string>());
  }
  // 优先检查无符号整型，避免 (INT64_MAX, UINT64_MAX] 转 int64_t 发生负回绕。
  if (val.is_number_unsigned()) {
    return core::BigNumber::from_string(std::to_string(val.get<std::uint64_t>()));
  }
  if (val.is_number_integer()) {
    return core::BigNumber::from_int64(val.get<std::int64_t>());
  }
  if (val.is_number()) {
    return core::BigNumber::from_string(val.dump());
  }
  return std::nullopt;
}

template <>
std::optional<bool> parse_scalar_json<bool>(const json& val) {
  if (!val.is_boolean()) {
    return std::nullopt;
  }
  return val.get<bool>();
}

template <>
std::optional<core::Vec2> parse_scalar_json<core::Vec2>(const json& val) {
  const auto arr = parse_double_array<2U>(val);
  return arr ? std::optional<core::Vec2>(core::Vec2{(*arr)[0], (*arr)[1]}) : std::nullopt;
}

template <>
std::optional<core::Vec3> parse_scalar_json<core::Vec3>(const json& val) {
  const auto arr = parse_double_array<3U>(val);
  return arr ? std::optional<core::Vec3>(core::Vec3{(*arr)[0], (*arr)[1], (*arr)[2]})
             : std::nullopt;
}

template <>
std::optional<core::Vec4> parse_scalar_json<core::Vec4>(const json& val) {
  const auto arr = parse_double_array<4U>(val);
  return arr ? std::optional<core::Vec4>(core::Vec4{(*arr)[0], (*arr)[1], (*arr)[2], (*arr)[3]})
             : std::nullopt;
}

template <>
std::optional<core::ColorRGBA> parse_scalar_json<core::ColorRGBA>(const json& val) {
  if (val.is_string()) {
    return parse_hex_color_rgba(val.get<std::string>());
  }
  const auto arr = parse_double_array<4U>(val);
  if (!arr) {
    return std::nullopt;
  }
  const auto r = core::try_double_to_float((*arr)[0]);
  const auto g = core::try_double_to_float((*arr)[1]);
  const auto b = core::try_double_to_float((*arr)[2]);
  const auto a = core::try_double_to_float((*arr)[3]);
  if (!r || !g || !b || !a) {
    return std::nullopt;
  }
  return core::ColorRGBA{*r, *g, *b, *a};
}

template <>
std::optional<std::string> parse_scalar_json<std::string>(const json& val) {
  if (!val.is_string()) {
    return std::nullopt;
  }
  return val.get<std::string>();
}

json serialize_scalar_json(double v) { return json(v); }
json serialize_scalar_json(std::int64_t v) { return json(v); }
json serialize_scalar_json(const core::BigNumber& v) { return json(v.to_string()); }
json serialize_scalar_json(bool v) { return json(v); }
json serialize_scalar_json(const core::Vec2& v) { return json::array({v.x, v.y}); }
json serialize_scalar_json(const core::Vec3& v) { return json::array({v.x, v.y, v.z}); }
json serialize_scalar_json(const core::Vec4& v) { return json::array({v.x, v.y, v.z, v.w}); }
json serialize_scalar_json(const core::ColorRGBA& v) {
  return json::array({v.r, v.g, v.b, v.a});
}
json serialize_scalar_json(const std::string& v) { return json(v); }

template <typename T>
std::optional<std::uint8_t> parse_interp_mode(const json& mode_field) {
  if (mode_field.is_number_unsigned() || mode_field.is_number_integer()) {
    const auto raw = mode_field.get<std::int64_t>();
    if (raw >= 0 && raw <= 255) {
      return static_cast<std::uint8_t>(raw);
    }
    return std::nullopt;
  }
  if (mode_field.is_string()) {
    const std::string s = mode_field.get<std::string>();
    if constexpr (std::is_same_v<T, core::ColorRGBA>) {
      if (s == "linear_rgba") return static_cast<std::uint8_t>(core::ColorInterpMode::linear_rgba);
      if (s == "oklab") return static_cast<std::uint8_t>(core::ColorInterpMode::oklab);
      if (s == "hsv") return static_cast<std::uint8_t>(core::ColorInterpMode::hsv);
      if (s == "srgb") return static_cast<std::uint8_t>(core::ColorInterpMode::srgb);
    } else if constexpr (std::is_same_v<T, std::string>) {
      if (s == "hold") return static_cast<std::uint8_t>(core::StringInterpMode::hold);
      if (s == "prefix") return static_cast<std::uint8_t>(core::StringInterpMode::prefix);
      if (s == "edit") return static_cast<std::uint8_t>(core::StringInterpMode::edit);
      if (s == "lex") return static_cast<std::uint8_t>(core::StringInterpMode::lex);
    } else if constexpr (std::is_same_v<T, std::int64_t>) {
      if (s == "linear") return std::uint8_t{0};
      if (s == "hold") return std::uint8_t{1};
    }
  }
  return std::nullopt;
}

template <typename T>
std::vector<core::AnimKeyframe<T>> parse_anim_keyframes_array(const json& kfs_arr,
                                                              const std::string& label,
                                                              std::vector<std::string>* warnings,
                                                              bool clamp_non_negative = false) {
  std::vector<core::AnimKeyframe<T>> frames;
  frames.reserve(kfs_arr.size());
  for (std::size_t i = 0; i < kfs_arr.size(); ++i) {
    const json& item = kfs_arr[i];
    const std::string kf_label = label + ".keyframes[" + std::to_string(i) + "]";
    if (!item.is_object()) {
      push_warning(warnings, kf_label + ": must be an object; skipped");
      continue;
    }
    const json* t_field = find_field(item, "t");
    const json* v_field = find_field(item, "v");
    if (t_field == nullptr || !t_field->is_number() || v_field == nullptr) {
      push_warning(warnings, kf_label + ": missing t or v; skipped");
      continue;
    }
    const double t_val = t_field->get<double>();
    if (!std::isfinite(t_val)) {
      push_warning(warnings, kf_label + ": non-finite t; skipped");
      continue;
    }
    auto parsed_v = parse_scalar_json<T>(*v_field);
    if (!parsed_v.has_value()) {
      push_warning(warnings, kf_label + ": invalid v for declared type; skipped");
      continue;
    }
    core::AnimKeyframe<T> kf;
    kf.t = t_val;
    if constexpr (std::is_same_v<T, double>) {
      kf.value = (clamp_non_negative && *parsed_v < 0.0) ? 0.0 : *parsed_v;
    } else {
      (void)clamp_non_negative;
      kf.value = std::move(*parsed_v);
    }
    parse_keyframe_timing_fields(item, kf, kf_label, warnings);

    if (const json* mode_field = find_field(item, "mode"); mode_field != nullptr) {
      if (const auto parsed_mode = parse_interp_mode<T>(*mode_field); parsed_mode.has_value()) {
        kf.mode = *parsed_mode;
      } else {
        push_warning(warnings, kf_label + ": invalid mode; ignored");
      }
    }

    if constexpr (std::is_same_v<T, core::Vec2> || std::is_same_v<T, core::Vec3>) {
      if (const json* in_sp = find_field(item, "in_spatial"); in_sp != nullptr) {
        if (auto parsed_sp = parse_scalar_json<T>(*in_sp); parsed_sp.has_value()) {
          kf.in_spatial = *parsed_sp;
          kf.has_spatial = true;
        } else {
          push_warning(warnings, kf_label + ".in_spatial: invalid vector; ignored");
        }
      }
      if (const json* out_sp = find_field(item, "out_spatial"); out_sp != nullptr) {
        if (auto parsed_sp = parse_scalar_json<T>(*out_sp); parsed_sp.has_value()) {
          kf.out_spatial = *parsed_sp;
          kf.has_spatial = true;
        } else {
          push_warning(warnings, kf_label + ".out_spatial: invalid vector; ignored");
        }
      }
    }

    frames.push_back(std::move(kf));
  }
  return frames;
}

template <typename T>
json serialize_anim_keyframes_json(const std::vector<core::AnimKeyframe<T>>& keyframes) {
  json arr = json::array();
  for (const auto& kf : keyframes) {
    json item = json{{"t", kf.t}, {"v", serialize_scalar_json(kf.value)}};
    serialize_keyframe_timing_fields(kf, item);
    if (kf.mode != 0U) {
      item["mode"] = static_cast<std::uint32_t>(kf.mode);
    }
    if constexpr (std::is_same_v<T, core::Vec2> || std::is_same_v<T, core::Vec3>) {
      if (kf.has_spatial) {
        item["in_spatial"] = serialize_scalar_json(kf.in_spatial);
        item["out_spatial"] = serialize_scalar_json(kf.out_spatial);
      }
    }
    arr.push_back(std::move(item));
  }
  return arr;
}

std::optional<core::AnimValueType> infer_anim_value_type(const json& val) {
  if (val.is_boolean()) {
    return core::AnimValueType::boolean;
  }
  if (val.is_number()) {
    return core::AnimValueType::f64;
  }
  if (val.is_string()) {
    return core::AnimValueType::string;
  }
  if (val.is_array()) {
    const auto all_numbers = [&val]() {
      for (const json& e : val) {
        if (!e.is_number()) {
          return false;
        }
      }
      return true;
    };
    if (all_numbers()) {
      if (val.size() == 2U) return core::AnimValueType::vec2;
      if (val.size() == 3U) return core::AnimValueType::vec3;
      if (val.size() == 4U) return core::AnimValueType::vec4;
    }
  }
  return std::nullopt;
}

template <typename T>
std::optional<core::AnimTrack<T>> parse_typed_anim_track(const json& field, bool is_wrapped_obj,
                                                         const std::string& label,
                                                         std::vector<std::string>* warnings) {
  if (!is_wrapped_obj) {
    auto scalar = parse_scalar_json<T>(field);
    if (!scalar.has_value()) {
      push_warning(warnings, label + ": invalid scalar value; ignored");
      return std::nullopt;
    }
    return core::AnimTrack<T>(std::move(*scalar));
  }

  if (const json* kfs = find_field(field, "keyframes"); kfs != nullptr) {
    if (!kfs->is_array()) {
      push_warning(warnings, label + ": keyframes must be an array; ignored");
      return std::nullopt;
    }
    auto frames = parse_anim_keyframes_array<T>(*kfs, label, warnings);
    if (frames.empty()) {
      push_warning(warnings, label + ": keyframes array has no valid entries; ignored");
      return std::nullopt;
    }
    return core::AnimTrack<T>::from_keyframes(std::move(frames));
  }

  const json* value_field = find_field(field, "value");
  if (value_field == nullptr) {
    push_warning(warnings, label + ": object must contain 'value' or 'keyframes'; ignored");
    return std::nullopt;
  }
  auto scalar = parse_scalar_json<T>(*value_field);
  if (!scalar.has_value()) {
    push_warning(warnings, label + ": invalid value for declared type; ignored");
    return std::nullopt;
  }
  return core::AnimTrack<T>(std::move(*scalar));
}

}  // namespace

std::optional<core::AnimTrack<double>> parse_anim_double(const json& field, double default_val,
                                                         bool clamp_non_negative,
                                                         const std::string& label,
                                                         std::vector<std::string>* warnings) {
  if (field.is_null()) {
    return core::AnimTrack<double>(default_val);
  }
  if (field.is_number()) {
    const auto parsed = parse_scalar_json<double>(field);
    if (!parsed.has_value()) {
      push_warning(warnings, label + ": non-finite number ignored");
      return std::nullopt;
    }
    const double v = (clamp_non_negative && *parsed < 0.0) ? 0.0 : *parsed;
    return core::AnimTrack<double>(v);
  }
  if (field.is_object()) {
    const json* kfs = find_field(field, "keyframes");
    if (kfs == nullptr || !kfs->is_array()) {
      push_warning(warnings, label + ": keyframe object must contain a keyframes array; ignored");
      return std::nullopt;
    }
    auto frames = parse_anim_keyframes_array<double>(*kfs, label, warnings, clamp_non_negative);
    if (frames.empty()) {
      return core::AnimTrack<double>(default_val);
    }
    return core::AnimTrack<double>::from_keyframes(std::move(frames));
  }
  push_warning(warnings, label + ": must be a number or keyframe object; ignored");
  return std::nullopt;
}

json serialize_anim_double(const core::AnimTrack<double>& track) {
  if (track.is_constant()) {
    return json(track.constant);
  }
  return json{{"keyframes", serialize_anim_keyframes_json(track.keyframes)}};
}

std::optional<core::AnimValue> parse_anim_value_json(const json& field, const std::string& label,
                                                     std::vector<std::string>* warnings) {
  std::optional<core::AnimValueType> type;
  bool is_wrapped_obj = false;

  if (field.is_object()) {
    is_wrapped_obj = true;
    if (const json* type_field = find_field(field, "type"); type_field != nullptr) {
      if (!type_field->is_string()) {
        push_warning(warnings, label + ": type must be a string; ignored");
        return std::nullopt;
      }
      type = core::parse_anim_value_type(type_field->get<std::string>());
      if (!type.has_value()) {
        push_warning(warnings, label + ": unknown type '" + type_field->get<std::string>() +
                                   "'; ignored");
        return std::nullopt;
      }
    } else if (const json* kfs = find_field(field, "keyframes");
               kfs != nullptr && kfs->is_array()) {
      for (const json& item : *kfs) {
        if (const json* v = find_field(item, "v"); v != nullptr) {
          type = infer_anim_value_type(*v);
          if (type.has_value()) {
            break;
          }
        }
      }
      if (!type.has_value()) {
        push_warning(warnings, label + ": cannot infer type from keyframes; ignored");
        return std::nullopt;
      }
    } else if (const json* val = find_field(field, "value"); val != nullptr) {
      type = infer_anim_value_type(*val);
      if (!type.has_value()) {
        push_warning(warnings, label + ": cannot infer type from value; ignored");
        return std::nullopt;
      }
    } else {
      push_warning(warnings, label + ": object must contain 'value' or 'keyframes'; ignored");
      return std::nullopt;
    }
  } else {
    type = infer_anim_value_type(field);
    if (!type.has_value()) {
      push_warning(warnings, label + ": unsupported literal type; ignored");
      return std::nullopt;
    }
  }

  auto dispatch = [&]<typename T>() -> std::optional<core::AnimValue> {
    auto track = parse_typed_anim_track<T>(field, is_wrapped_obj, label, warnings);
    if (!track.has_value()) {
      return std::nullopt;
    }
    return core::AnimValue{std::move(*track)};
  };

  switch (*type) {
    case core::AnimValueType::f64:
      return dispatch.template operator()<double>();
    case core::AnimValueType::i64:
      return dispatch.template operator()<std::int64_t>();
    case core::AnimValueType::big_number:
      return dispatch.template operator()<core::BigNumber>();
    case core::AnimValueType::boolean:
      return dispatch.template operator()<bool>();
    case core::AnimValueType::vec2:
      return dispatch.template operator()<core::Vec2>();
    case core::AnimValueType::vec3:
      return dispatch.template operator()<core::Vec3>();
    case core::AnimValueType::vec4:
      return dispatch.template operator()<core::Vec4>();
    case core::AnimValueType::color_rgba:
      return dispatch.template operator()<core::ColorRGBA>();
    case core::AnimValueType::string:
      return dispatch.template operator()<std::string>();
  }
  return std::nullopt;
}

json serialize_anim_value_json(const core::AnimValue& value) {
  const std::string type_name(core::anim_value_type_name(core::anim_value_type(value)));
  return std::visit(
      [&](const auto& track) -> json {
        json out = json::object();
        out["type"] = type_name;
        if (track.is_constant()) {
          out["value"] = serialize_scalar_json(track.constant);
          return out;
        }
        out["keyframes"] = serialize_anim_keyframes_json(track.keyframes);
        return out;
      },
      value);
}

std::optional<core::ColorRGBA> parse_hex_color_rgba(std::string_view hex) noexcept {
  if (hex.empty() || hex[0] != '#') {
    return std::nullopt;
  }
  const std::size_t n = hex.size() - 1U;
  if (n != 3U && n != 4U && n != 6U && n != 8U) {
    return std::nullopt;
  }
  auto hex_nibble = [](char ch) noexcept -> int {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
    if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
    return -1;
  };
  std::array<std::uint32_t, 8> nibs{};
  for (std::size_t i = 0; i < n; ++i) {
    const int d = hex_nibble(hex[i + 1U]);
    if (d < 0) {
      return std::nullopt;
    }
    nibs[i] = static_cast<std::uint32_t>(d);
  }
  std::uint32_t r = 0U;
  std::uint32_t g = 0U;
  std::uint32_t b = 0U;
  std::uint32_t a = 255U;
  if (n == 3U || n == 4U) {
    r = nibs[0] * 17U;
    g = nibs[1] * 17U;
    b = nibs[2] * 17U;
    if (n == 4U) {
      a = nibs[3] * 17U;
    }
  } else {
    r = (nibs[0] << 4U) | nibs[1];
    g = (nibs[2] << 4U) | nibs[3];
    b = (nibs[4] << 4U) | nibs[5];
    if (n == 8U) {
      a = (nibs[6] << 4U) | nibs[7];
    }
  }
  return core::ColorRGBA{
      static_cast<float>(r) / 255.0F,
      static_cast<float>(g) / 255.0F,
      static_cast<float>(b) / 255.0F,
      static_cast<float>(a) / 255.0F,
  };
}

std::optional<core::AnimTrack<core::ColorRGBA>> parse_anim_color(
    const json& field, const std::string& label, std::vector<std::string>* warnings) {
  if (field.is_object()) {
    if (const json* type_f = find_field(field, "type"); type_f != nullptr) {
      if (!type_f->is_string()) {
        push_warning(warnings, label + ": type must be a string; ignored");
        return std::nullopt;
      }
      const auto parsed_t = core::parse_anim_value_type(type_f->get<std::string>());
      if (!parsed_t.has_value() || *parsed_t != core::AnimValueType::color_rgba) {
        push_warning(warnings, label + ": expected rgba color type; ignored");
        return std::nullopt;
      }
    }
    return parse_typed_anim_track<core::ColorRGBA>(field, /*is_wrapped_obj=*/true, label, warnings);
  }
  return parse_typed_anim_track<core::ColorRGBA>(field, /*is_wrapped_obj=*/false, label, warnings);
}

json serialize_anim_color(const core::AnimTrack<core::ColorRGBA>& track) {
  if (track.is_constant()) {
    return serialize_scalar_json(track.constant);
  }
  return json{{"keyframes", serialize_anim_keyframes_json(track.keyframes)}};
}

std::optional<core::EvaluatedValue> parse_evaluated_default_json(const json& val,
                                                                 core::AnimValueType type) {
  auto try_type = [&]<typename T>() -> std::optional<core::EvaluatedValue> {
    auto parsed = parse_scalar_json<T>(val);
    if (!parsed.has_value()) {
      return std::nullopt;
    }
    return core::EvaluatedValue{std::move(*parsed)};
  };
  switch (type) {
    case core::AnimValueType::f64:
      return try_type.template operator()<double>();
    case core::AnimValueType::i64:
      return try_type.template operator()<std::int64_t>();
    case core::AnimValueType::big_number:
      return try_type.template operator()<core::BigNumber>();
    case core::AnimValueType::boolean:
      return try_type.template operator()<bool>();
    case core::AnimValueType::vec2:
      return try_type.template operator()<core::Vec2>();
    case core::AnimValueType::vec3:
      return try_type.template operator()<core::Vec3>();
    case core::AnimValueType::vec4:
      return try_type.template operator()<core::Vec4>();
    case core::AnimValueType::color_rgba:
      return try_type.template operator()<core::ColorRGBA>();
    case core::AnimValueType::string:
      return try_type.template operator()<std::string>();
  }
  return std::nullopt;
}

json serialize_evaluated_default_json(const core::EvaluatedValue& val) {
  return std::visit([](const auto& v) -> json { return serialize_scalar_json(v); }, val);
}

namespace {

bool is_structured_json_arg_literal(const json& arg_val) {
  if (arg_val.is_array()) {
    return !infer_anim_value_type(arg_val).has_value();
  }
  if (arg_val.is_object()) {
    if (find_field(arg_val, "type") != nullptr || find_field(arg_val, "keyframes") != nullptr) {
      return false;
    }
    if (arg_val.size() == 1U) {
      if (const json* vf = find_field(arg_val, "value");
          vf != nullptr && infer_anim_value_type(*vf).has_value()) {
        return false;
      }
    }
    return true;
  }
  return false;
}

}  // namespace

void apply_args_with_json_support(const json& args_obj, const std::string& label,
                                  std::map<std::string, core::AnimValue>& args,
                                  std::set<std::string>& json_arg_keys,
                                  std::vector<std::string>* warnings) {
  for (auto it = args_obj.begin(); it != args_obj.end(); ++it) {
    const std::string& arg_name = it.key();
    const json& arg_val = it.value();
    if (arg_name.empty()) {
      push_warning(warnings, label + ".args: empty key; skipped");
      continue;
    }
    if (arg_val.is_null()) {
      args.erase(arg_name);
      json_arg_keys.erase(arg_name);
      continue;
    }
    std::string arg_label = label;
    arg_label += ".args['";
    arg_label += arg_name;
    arg_label += "']";

    if (arg_val.is_object()) {
      if (const json* tf = find_field(arg_val, "type");
          tf != nullptr && tf->is_string() && tf->get<std::string>() == "json") {
        if (find_field(arg_val, "keyframes") != nullptr) {
          push_warning(warnings, arg_label + ": type 'json' does not support keyframes; ignored");
          continue;
        }
        const json* vf = find_field(arg_val, "value");
        if (vf == nullptr) {
          push_warning(warnings, arg_label + ": type 'json' requires a 'value' field; ignored");
          continue;
        }
        const std::string dumped =
            vf->dump(-1, ' ', false, json::error_handler_t::replace);
        args.insert_or_assign(arg_name, core::AnimValue{core::AnimTrack<std::string>{dumped}});
        json_arg_keys.insert(arg_name);
        continue;
      }
    }

    if (is_structured_json_arg_literal(arg_val)) {
      const std::string dumped =
          arg_val.dump(-1, ' ', false, json::error_handler_t::replace);
      args.insert_or_assign(arg_name, core::AnimValue{core::AnimTrack<std::string>{dumped}});
      json_arg_keys.insert(arg_name);
      continue;
    }

    if (auto parsed = parse_anim_value_json(arg_val, arg_label, warnings); parsed.has_value()) {
      args.insert_or_assign(arg_name, std::move(*parsed));
      json_arg_keys.erase(arg_name);
    }
  }
}

json serialize_args_with_json_support(const std::map<std::string, core::AnimValue>& args,
                                      const std::set<std::string>& json_arg_keys) {
  json args_out = json::object();
  for (const auto& [arg_name, anim_val] : args) {
    if (json_arg_keys.count(arg_name) > 0U) {
      if (const auto* str_track = std::get_if<core::AnimTrack<std::string>>(&anim_val);
          str_track != nullptr) {
        json parsed_json = json::parse(str_track->constant.begin(), str_track->constant.end(),
                                       nullptr, /*allow_exceptions=*/false);
        if (!parsed_json.is_discarded()) {
          args_out[arg_name] = json{{"type", "json"}, {"value", std::move(parsed_json)}};
          continue;
        }
      }
    }
    args_out[arg_name] = serialize_anim_value_json(anim_val);
  }
  return args_out;
}

}  // namespace yacut::draft::detail
