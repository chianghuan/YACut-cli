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

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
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

// ---------- 字幕/字体/文本 JSON 编解码（实现于 draft_json_text.cpp） ----------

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

}  // namespace yacut::draft::detail
