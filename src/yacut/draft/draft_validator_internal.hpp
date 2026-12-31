// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// draft_validator 内部共享声明：仅供 draft_validator*.cpp 包含，
// 将 nlohmann/json.hpp 与校验上下文隔离在校验器实现内部。

#include "yacut/core/parse_number.hpp"
#include "yacut/draft/draft_validator.hpp"

#include "yacut/core/animation/anim_track.hpp"
#include "yacut/draft/draft_loader.hpp"
#include "yacut/draft/draft_path.hpp"

#if !defined(__cpp_exceptions) && !defined(__EXCEPTIONS) && !defined(_CPPUNWIND)
#define JSON_NOEXCEPTION 1
#endif

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace yacut::draft::validator_detail {

using nlohmann::json;

// RFC 6901 JSON Pointer token 转义与拼接。
inline std::string escape_pointer_token(std::string_view token) {
  std::string out;
  out.reserve(token.size());
  for (const char ch : token) {
    if (ch == '~') {
      out.append("~0");
    } else if (ch == '/') {
      out.append("~1");
    } else {
      out.push_back(ch);
    }
  }
  return out;
}

inline std::string join_ptr(const std::string& base, std::string_view token) {
  std::string out;
  const std::string escaped = escape_pointer_token(token);
  out.reserve(base.size() + 1U + escaped.size());
  out.append(base);
  out.push_back('/');
  out.append(escaped);
  return out;
}

inline std::string join_index(const std::string& base, std::size_t index) {
  return base + "/" + std::to_string(index);
}

inline const json* find_field(const json& obj, const char* key) {
  if (!obj.is_object()) {
    return nullptr;
  }
  const auto it = obj.find(key);
  return it == obj.end() ? nullptr : &*it;
}

inline std::optional<std::int64_t> as_i64(const json& val) {
  if (val.is_number_unsigned()) {
    const auto raw = val.get<std::uint64_t>();
    if (raw > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
      return std::nullopt;
    }
    return static_cast<std::int64_t>(raw);
  }
  if (val.is_number_integer()) {
    return val.get<std::int64_t>();
  }
  return std::nullopt;
}

inline bool is_valid_u32_positive(const json& val) {
  const auto parsed = as_i64(val);
  if (!parsed || *parsed <= 0) {
    return false;
  }
  return static_cast<std::uint64_t>(*parsed) <= std::numeric_limits<std::uint32_t>::max();
}

inline bool is_valid_u32_non_negative(const json& val) {
  const auto parsed = as_i64(val);
  if (!parsed || *parsed < 0) {
    return false;
  }
  return static_cast<std::uint64_t>(*parsed) <= std::numeric_limits<std::uint32_t>::max();
}

inline bool parse_positive_finite_double(std::string_view sv, double& out) noexcept {
  double val = 0.0;
  if (!core::parse_finite_double(sv, val) || val <= 0.0) {
    return false;
  }
  out = val;
  return true;
}

inline bool is_valid_transfer(std::string_view name) noexcept {
  return name == "linear" || name == "bt709" || name == "rec709" || name == "bt1886" ||
         name == "sdr" || name == "srgb" || name == "pq" || name == "hlg";
}

inline bool is_valid_primaries(std::string_view name) noexcept {
  return name == "bt709" || name == "rec709" || name == "bt601" || name == "display_p3" ||
         name == "p3" || name == "bt2020" || name == "rec2020" || name == "aces_ap0" ||
         name == "aces_ap1" || name == "acescg";
}

inline bool is_valid_color_matrix(std::string_view name) noexcept {
  return name == "bt709" || name == "rec709" || name == "bt601" || name == "bt2020" ||
         name == "bt2020_ncl" || name == "identity" || name == "rgb";
}

inline bool is_valid_color_range(std::string_view name) noexcept {
  return name == "limited" || name == "tv" || name == "video" || name == "full" || name == "pc";
}

inline bool is_valid_blend_mode(std::string_view name) noexcept {
  return name == "normal" || name == "source_over" || name == "add" || name == "multiply" ||
         name == "screen" || name == "overlay" || name == "soft_light";
}

inline bool is_valid_transition_layout(std::string_view name) noexcept {
  return name == "handle" || name == "ripple";
}

inline bool is_valid_overflow_policy(std::string_view name) noexcept {
  return name == "freeze_edge" || name == "transparent" || name == "loop";
}

inline bool is_valid_sizing_mode(std::string_view name) noexcept {
  return name == "fit_canvas" || name == "native_size";
}

inline bool is_valid_builtin_effect(std::string_view name) noexcept {
  return name == "color_grade" || name == "clahe";
}

inline bool is_valid_color_grade_arg(std::string_view name) noexcept {
  return name == "wb_gain" || name == "in_black" || name == "in_white" || name == "gamma" ||
         name == "out_black" || name == "out_white" || name == "lut_space" ||
         name == "lut_intensity" || name == "intensity";
}

inline bool is_valid_clahe_arg(std::string_view name) noexcept {
  return name == "clip_limit" || name == "tiles_x" || name == "tiles_y" || name == "strength" ||
         name == "global_blend";
}

inline bool is_valid_look_lut_space(std::string_view name) noexcept {
  return name == "srgb" || name == "bt709" || name == "acescct" || name == "linear";
}

inline bool path_ends_with_cube_icase(std::string_view path) noexcept {
  if (path.size() < 5U) {
    return false;
  }
  const std::size_t base = path.size() - 5U;
  auto eq_icase = [](char a, char b) noexcept {
    const auto la = (a >= 'A' && a <= 'Z') ? static_cast<char>(a - 'A' + 'a') : a;
    const auto lb = (b >= 'A' && b <= 'Z') ? static_cast<char>(b - 'A' + 'a') : b;
    return la == lb;
  };
  constexpr std::string_view kExt = ".cube";
  for (std::size_t i = 0; i < 5U; ++i) {
    if (!eq_icase(path[base + i], kExt[i])) {
      return false;
    }
  }
  return true;
}

inline bool is_valid_hex_color_rgba(std::string_view s) noexcept {
  if (s.empty() || s[0] != '#') {
    return false;
  }
  const std::size_t n = s.size() - 1U;
  if (n != 3U && n != 4U && n != 6U && n != 8U) {
    return false;
  }
  for (std::size_t i = 1U; i < s.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    const bool is_hex =
        (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    if (!is_hex) {
      return false;
    }
  }
  return true;
}

inline std::filesystem::path utf8_to_fs_path(const std::string& utf8_path) {
  std::u8string u8s(utf8_path.size(), u8'\0');
  for (std::size_t i = 0; i < utf8_path.size(); ++i) {
    u8s[i] = static_cast<char8_t>(static_cast<unsigned char>(utf8_path[i]));
  }
  return std::filesystem::path(u8s);
}

inline bool is_path_within_root(const std::filesystem::path& canonical_root,
                                const std::filesystem::path& canonical_target) {
  auto root_it = canonical_root.begin();
  auto target_it = canonical_target.begin();
  for (; root_it != canonical_root.end(); ++root_it, ++target_it) {
    if (target_it == canonical_target.end() || *target_it != *root_it) {
      return false;
    }
  }
  return true;
}

struct ValidatorContext {
  const ValidationOptions& options;
  ValidationReport report;
  std::optional<PathResolver> path_resolver;
  std::unordered_set<std::string> declared_assets;
  std::unordered_map<std::string, AssetKind> asset_kinds;
  std::unordered_set<std::string> registered_effect_packages;
  std::unordered_map<std::string, bool> asset_license_ack;
  std::unordered_map<std::string, std::string> asset_paths;
  bool enforce_known_fields = true;
  std::size_t bundled_font_count = 0;
  std::size_t default_subtitle_track_count = 0;

  struct TextClipFontCheck {
    std::string path;
    std::string track_id;
    std::string clip_id;
    bool is_video_track = false;
    bool has_text_content = false;
  };
  struct SubtitleTrackFontCheck {
    std::string path;
    bool has_external_asset = false;
    bool has_inline_text = false;
  };
  std::vector<TextClipFontCheck> text_clip_checks;
  std::vector<SubtitleTrackFontCheck> subtitle_track_checks;
  std::unordered_set<std::string> clip_params_with_text;

  struct EffectInstanceMeta {
    std::string owner_track_id;
    std::string asset_id;
    std::string builtin;
    std::string json_ptr;
    bool is_adjustment_track = false;
    bool is_transition = false;
    std::size_t duplicate_count = 1;
  };

  struct ClipMeta {
    std::string track_id;
    TrackKind track_kind = TrackKind::video;
    std::string clip_id;
    ClipKind clip_kind = ClipKind::video;
    std::string asset_id;
    std::int64_t start_ms = 0;
    std::int64_t end_ms = 0;
  };
  std::unordered_map<std::string, EffectInstanceMeta> effect_instances;
  std::unordered_map<std::string, TrackKind> tracks_by_id;
  std::unordered_map<std::string, std::unordered_map<std::string, ClipMeta>> clips_by_track;
  std::unordered_map<std::string, std::vector<ClipMeta>> clips_by_flat_id;
  std::unordered_map<std::string, ClipMeta> clips_by_scoped_key;

  explicit ValidatorContext(const ValidationOptions& opts) : options(opts) {
    if (!opts.resource_root.empty()) {
      path_resolver.emplace(opts.resource_root);
    }
    registered_effect_packages.insert(opts.registered_effect_packages.begin(),
                                      opts.registered_effect_packages.end());
  }

  void add_issue(ValidationSeverity sev, std::string path, std::string code, std::string message,
                 std::string hint = {}) {
    report.issues.push_back(ValidationIssue{sev, std::move(path), std::move(code),
                                            std::move(message), std::move(hint)});
  }

  void add_error(std::string path, std::string code, std::string message, std::string hint = {}) {
    add_issue(ValidationSeverity::error, std::move(path), std::move(code), std::move(message),
              std::move(hint));
  }

  void add_warning(std::string path, std::string code, std::string message, std::string hint = {}) {
    add_issue(ValidationSeverity::warning, std::move(path), std::move(code), std::move(message),
              std::move(hint));
  }
};

// 校验 AnimDouble，并在有效时可选返回解析后的 AnimTrack<double> 供裁剪不变量检查。
std::optional<core::AnimTrack<double>> validate_anim_double(
    const json& field, const std::string& ptr, double default_val, bool require_non_negative,
    ValidatorContext& ctx);

void validate_anim_value(const json& field, const std::string& ptr, ValidatorContext& ctx);

void validate_anim_color(const json& field, const std::string& ptr, ValidatorContext& ctx);

void validate_arg_value_or_json(const json& field, const std::string& ptr, ValidatorContext& ctx);

void validate_tracks(const json& root, ValidatorContext& ctx);

void validate_params(const json& root, ValidatorContext& ctx);

bool validate_strict_utf8(std::string_view s) noexcept;

void emit_font_license_warnings(const std::string& label_name, const std::string& path_str,
                                bool has_font_asset, bool license_ack, const std::string& ptr,
                                ValidatorContext& ctx);

void validate_font_asset_ref(const json& obj, const std::string& base_ptr, bool& out_has_font_asset,
                             bool& out_license_ack, ValidatorContext& ctx);

void validate_text_and_font_fields(const json& obj, const std::string& base_ptr,
                                   ValidatorContext& ctx);

void validate_asset_text_fields(const json& val, const std::string& asset_id,
                                const std::string& path_str, const std::string& entry_ptr,
                                ValidatorContext& ctx);

void validate_subtitle_track_fields(const json& track_obj, const std::string& track_ptr,
                                    ValidatorContext& ctx);

void validate_text_clip_fields(const json& clip_obj, const std::string& clip_ptr,
                               ValidatorContext& ctx);

void validate_text_style_params(const json& field, const std::string& ptr, bool allow_spans,
                                ValidatorContext& ctx);

void validate_subtitle_position(const json& field, const std::string& ptr, ValidatorContext& ctx);

inline void validate_known_fields(
    const json& obj, const std::string& base_ptr, std::span<const std::string_view> allowed,
    ValidatorContext& ctx, std::string_view default_hint = {},
    const std::function<std::string(std::string_view)>& custom_hint = {}) {
  if (!ctx.enforce_known_fields || !obj.is_object()) {
    return;
  }
  for (auto it = obj.begin(); it != obj.end(); ++it) {
    const std::string& key = it.key();
    const bool known = std::any_of(allowed.begin(), allowed.end(),
                                   [&](std::string_view k) { return k == key; });
    if (known) {
      continue;
    }
    std::string hint;
    if (custom_hint) {
      hint = custom_hint(key);
    }
    if (hint.empty()) {
      hint = std::string(default_hint);
    }
    const std::string field_ptr =
        (base_ptr.empty() || base_ptr == "/") ? join_ptr("", key) : join_ptr(base_ptr, key);
    ctx.add_error(field_ptr, "UNKNOWN_FIELD",
                  "Unknown or misplaced field '" + key + "' is not valid at this location in Draft v1.",
                  std::move(hint));
  }
}

void validate_font_requirements(ValidatorContext& ctx);

void validate_clip_local_effects(const json& fx_arr, const std::string& fx_ptr, bool is_text_clip,
                                 ValidatorContext& ctx);

}  // namespace yacut::draft::validator_detail
