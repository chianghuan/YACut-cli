// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// draft_loader 内部共享声明：仅供 draft_anim_codec.cpp 与 draft_json_codec.cpp 包含，
// 将 nlohmann/json.hpp 与字段助手严格隔离在 draft JSON 编解码实现内部。

#include "yacut/draft/draft_loader.hpp"

// 异常可能被关闭（Android -fno-exceptions）：解析一律走非抛出重载，字段访问
// 全部经过本文件的类型检查助手。
#if !defined(__cpp_exceptions) && !defined(__EXCEPTIONS) && !defined(_CPPUNWIND)
#define JSON_NOEXCEPTION 1
#endif

#include <nlohmann/json.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace yacut::draft::detail {

// ---------- 字段助手：先检查类型再取值，禁止未检查的 get/at ----------

inline const nlohmann::json* find_field(const nlohmann::json& object, const char* key) {
  if (!object.is_object()) {
    return nullptr;
  }
  const auto it = object.find(key);
  return it == object.end() ? nullptr : &*it;
}

inline std::optional<std::int64_t> read_int(const nlohmann::json& object, const char* key) {
  const nlohmann::json* value = find_field(object, key);
  if (value == nullptr) {
    return std::nullopt;
  }
  if (value->is_number_unsigned()) {
    const auto raw = value->get<std::uint64_t>();
    if (raw > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
      return std::nullopt;
    }
    return static_cast<std::int64_t>(raw);
  }
  if (!value->is_number_integer()) {
    return std::nullopt;
  }
  return value->get<std::int64_t>();
}

inline std::optional<double> read_number(const nlohmann::json& object, const char* key) {
  const nlohmann::json* value = find_field(object, key);
  if (value == nullptr || !value->is_number()) {
    return std::nullopt;
  }
  return value->get<double>();
}

inline std::optional<std::string> read_string(const nlohmann::json& object, const char* key) {
  const nlohmann::json* value = find_field(object, key);
  if (value == nullptr || !value->is_string()) {
    return std::nullopt;
  }
  return value->get<std::string>();
}

inline std::optional<bool> read_bool(const nlohmann::json& object, const char* key) {
  const nlohmann::json* value = find_field(object, key);
  if (value == nullptr || !value->is_boolean()) {
    return std::nullopt;
  }
  return value->get<bool>();
}

inline void push_warning(std::vector<std::string>* warnings, std::string msg) {
  if (warnings != nullptr) {
    warnings->push_back(std::move(msg));
  }
}

// ---------- AnimTrack<double> / 9 种 AnimValue JSON 编解码（实现于 draft_anim_codec.cpp） ----------

std::optional<core::AnimTrack<double>> parse_anim_double(const nlohmann::json& field,
                                                         double default_val,
                                                         bool clamp_non_negative,
                                                         const std::string& label,
                                                         std::vector<std::string>* warnings);

nlohmann::json serialize_anim_double(const core::AnimTrack<double>& track);

std::optional<core::AnimValue> parse_anim_value_json(const nlohmann::json& field,
                                                     const std::string& label,
                                                     std::vector<std::string>* warnings);

nlohmann::json serialize_anim_value_json(const core::AnimValue& value);

std::optional<core::ColorRGBA> parse_hex_color_rgba(std::string_view hex) noexcept;

std::optional<core::AnimTrack<core::ColorRGBA>> parse_anim_color(
    const nlohmann::json& field, const std::string& label, std::vector<std::string>* warnings);

nlohmann::json serialize_anim_color(const core::AnimTrack<core::ColorRGBA>& track);

std::optional<core::EvaluatedValue> parse_evaluated_default_json(const nlohmann::json& val,
                                                                 core::AnimValueType type);

nlohmann::json serialize_evaluated_default_json(const core::EvaluatedValue& val);

void apply_args_with_json_support(const nlohmann::json& args_obj, const std::string& label,
                                  std::map<std::string, core::AnimValue>& args,
                                  std::set<std::string>& json_arg_keys,
                                  std::vector<std::string>* warnings);

nlohmann::json serialize_args_with_json_support(const std::map<std::string, core::AnimValue>& args,
                                                const std::set<std::string>& json_arg_keys);

// ---------- 共享枚举与确定/稀疏槽位读写助手（供 draft_json_text*.cpp 共用） ----------

template <typename EnumT, std::size_t N>
inline std::optional<EnumT> parse_enum(
    const std::array<std::pair<std::string_view, EnumT>, N>& table,
    std::string_view name) noexcept {
  for (const auto& [k, v] : table) {
    if (k == name) return v;
  }
  return std::nullopt;
}

template <typename EnumT, std::size_t N>
inline const char* enum_name(const std::array<std::pair<std::string_view, EnumT>, N>& table,
                             EnumT val, const char* fallback) noexcept {
  for (const auto& [k, v] : table) {
    if (v == val) return k.data();
  }
  return fallback;
}

template <typename T>
inline void set_slot(T& dst, T val) { dst = std::move(val); }
template <typename T>
inline void set_slot(std::optional<T>& dst, T val) { dst = std::move(val); }

template <typename T>
inline void reset_slot(T& dst, const T& def) { dst = def; }
template <typename T>
inline void reset_slot(std::optional<T>& dst, const T&) { dst.reset(); }

template <typename T>
inline void emit_slot(nlohmann::json& out, const char* key, const T& val, const T& def) {
  if (val != def) out[key] = val;
}
template <typename T>
inline void emit_slot(nlohmann::json& out, const char* key, const std::optional<T>& val, const T&) {
  if (val.has_value()) out[key] = *val;
}

template <typename EnumT, std::size_t N>
inline void emit_enum_slot(nlohmann::json& out, const char* key, EnumT val, EnumT def,
                           const std::array<std::pair<std::string_view, EnumT>, N>& table,
                           const char* fallback) {
  if (val != def) out[key] = enum_name(table, val, fallback);
}
template <typename EnumT, std::size_t N>
inline void emit_enum_slot(nlohmann::json& out, const char* key, const std::optional<EnumT>& val,
                           EnumT, const std::array<std::pair<std::string_view, EnumT>, N>& table,
                           const char* fallback) {
  if (val.has_value()) out[key] = enum_name(table, *val, fallback);
}

template <typename SlotT>
inline void read_string_slot(const nlohmann::json& obj, const char* key, SlotT& dst,
                             const std::string& def, const std::string& label,
                             std::vector<std::string>* warnings) {
  const nlohmann::json* f = find_field(obj, key);
  if (f == nullptr) return;
  if (f->is_null()) {
    reset_slot(dst, def);
  } else if (f->is_string()) {
    set_slot(dst, f->get<std::string>());
  } else {
    push_warning(warnings, label + "." + key + ": must be a string; ignored");
  }
}

template <typename SlotT>
inline void read_font_asset_slot(const nlohmann::json& obj, SlotT& dst, const std::string& def,
                                 const std::string& label, std::vector<std::string>* warnings) {
  const nlohmann::json* fa = find_field(obj, "font_asset");
  const nlohmann::json* fai = find_field(obj, "font_asset_id");
  const bool has_fa = (fa != nullptr && !fa->is_null());
  const bool has_fai = (fai != nullptr && !fai->is_null());
  if (has_fa && has_fai) {
    push_warning(warnings, label + ": both font_asset and font_asset_id specified; using font_asset");
    read_string_slot(obj, "font_asset", dst, def, label, warnings);
    return;
  }
  if (fa != nullptr) {
    read_string_slot(obj, "font_asset", dst, def, label, warnings);
  } else if (fai != nullptr) {
    read_string_slot(obj, "font_asset_id", dst, def, label, warnings);
  }
}

template <typename SlotT>
inline void read_bool_slot(const nlohmann::json& obj, const char* key, SlotT& dst, bool def,
                           const std::string& label, std::vector<std::string>* warnings) {
  const nlohmann::json* f = find_field(obj, key);
  if (f == nullptr) return;
  if (f->is_null()) {
    reset_slot(dst, def);
  } else if (f->is_boolean()) {
    set_slot(dst, f->get<bool>());
  } else {
    push_warning(warnings, label + "." + key + ": must be a boolean; ignored");
  }
}

template <typename SlotT>
inline void read_double_slot(const nlohmann::json& obj, const char* key, SlotT& dst, double def,
                             bool require_non_negative, bool require_positive,
                             const std::string& label, std::vector<std::string>* warnings,
                             double max_val = std::numeric_limits<double>::infinity()) {
  const nlohmann::json* f = find_field(obj, key);
  if (f == nullptr) return;
  if (f->is_null()) {
    reset_slot(dst, def);
    return;
  }
  if (!f->is_number()) {
    push_warning(warnings, label + "." + key + ": must be a number; ignored");
    return;
  }
  const double v = f->get<double>();
  if (!std::isfinite(v) || (require_positive && v <= 0.0) || (require_non_negative && v < 0.0) ||
      v > max_val) {
    push_warning(warnings, label + "." + key + ": out of range; ignored");
    return;
  }
  set_slot(dst, v);
}

template <typename SlotT>
inline void read_u32_slot(const nlohmann::json& obj, const char* key, SlotT& dst,
                          std::uint32_t def, const std::string& label,
                          std::vector<std::string>* warnings) {
  const nlohmann::json* f = find_field(obj, key);
  if (f == nullptr) return;
  if (f->is_null()) {
    reset_slot(dst, def);
    return;
  }
  const auto v = read_int(obj, key);
  if (!v || *v < 0 || static_cast<std::uint64_t>(*v) > std::numeric_limits<std::uint32_t>::max()) {
    push_warning(warnings, label + "." + key + ": must be a non-negative integer; ignored");
    return;
  }
  set_slot(dst, static_cast<std::uint32_t>(*v));
}

template <typename SlotT, typename EnumT, std::size_t N>
inline void read_enum_slot(const nlohmann::json& obj, const char* key, SlotT& dst, EnumT def,
                           const std::array<std::pair<std::string_view, EnumT>, N>& table,
                           const std::string& label, std::vector<std::string>* warnings) {
  const nlohmann::json* f = find_field(obj, key);
  if (f == nullptr) return;
  if (f->is_null()) {
    reset_slot(dst, def);
    return;
  }
  if (!f->is_string()) {
    push_warning(warnings, label + "." + key + ": must be a string; ignored");
    return;
  }
  if (const auto parsed = parse_enum(table, f->get<std::string>()); parsed.has_value()) {
    set_slot(dst, *parsed);
  } else {
    push_warning(warnings, label + "." + key + ": unknown value; ignored");
  }
}

// ---------- 字幕/字体/文本 JSON 编解码（实现于 draft_json_text.cpp / draft_json_text_rich.cpp） ----------

void parse_animators_array(const nlohmann::json& field, const std::string& label,
                           std::vector<TextAnimator>& dst, std::vector<std::string>* warnings);

nlohmann::json serialize_animators_array(const std::vector<TextAnimator>& animators);

void parse_spans_array(const nlohmann::json& field, const std::string& label,
                       std::vector<TextSpan>& dst, std::vector<std::string>* warnings);

nlohmann::json serialize_spans_array(const std::vector<TextSpan>& spans);

void parse_words_array(const nlohmann::json& clip_obj, const std::string& label,
                       std::vector<DraftSubtitleWord>& dst, std::vector<std::string>& warnings);

void serialize_words_array(const std::vector<DraftSubtitleWord>& words,
                           nlohmann::json& out_clip_obj);

void parse_asset_text_fields(const nlohmann::json& obj, const std::string& asset_id,
                             DraftAsset& out_asset, std::vector<std::string>& warnings);

void serialize_asset_text_fields(const DraftAsset& asset, nlohmann::json& out_entry);

void parse_subtitle_track_fields(const nlohmann::json& track_obj, const std::string& track_id,
                                 DraftTrack& out_track, std::vector<std::string>& warnings);

void serialize_subtitle_track_fields(const DraftTrack& track, nlohmann::json& out_track_obj);

void parse_text_clip_fields(const nlohmann::json& clip_obj, const std::string& label,
                            DraftClip& out_clip, std::vector<std::string>& warnings);

void serialize_text_clip_fields(const DraftClip& clip, nlohmann::json& out_clip_obj);

void apply_text_style_params_obj(const nlohmann::json& field, const std::string& label,
                                 TextStyleParams& dst, std::vector<std::string>* warnings);

void serialize_text_style_params(const TextStyleParams& style, nlohmann::json& out_entry);

void apply_text_style_override_obj(const nlohmann::json& field, const std::string& label,
                                   TextStyleOverride& dst, std::vector<std::string>* warnings);

void serialize_text_style_override(const TextStyleOverride& style, nlohmann::json& out_entry);

void apply_subtitle_position_obj(const nlohmann::json& field, const std::string& label,
                                 SubtitlePositionParams& dst, std::vector<std::string>* warnings);

void serialize_subtitle_position(const SubtitlePositionParams& pos, nlohmann::json& out_entry);

}  // namespace yacut::draft::detail
