// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/draft/draft_validator.hpp"

#include "yacut/core/animation/anim_track.hpp"
#include "yacut/draft/draft_loader.hpp"
#include "yacut/draft/draft_path.hpp"

#if !defined(__cpp_exceptions) && !defined(__EXCEPTIONS) && !defined(_CPPUNWIND)
#define JSON_NOEXCEPTION 1
#endif

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace yacut::draft {

bool ValidationReport::has_errors() const noexcept {
  return std::any_of(issues.begin(), issues.end(), [](const ValidationIssue& issue) noexcept {
    return issue.severity == ValidationSeverity::error;
  });
}

bool ValidationReport::has_warnings() const noexcept {
  return std::any_of(issues.begin(), issues.end(), [](const ValidationIssue& issue) noexcept {
    return issue.severity == ValidationSeverity::warning;
  });
}

namespace {

using nlohmann::json;

// RFC 6901 JSON Pointer token 转义与拼接。
std::string escape_pointer_token(std::string_view token) {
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

std::string join_ptr(const std::string& base, std::string_view token) {
  std::string out;
  const std::string escaped = escape_pointer_token(token);
  out.reserve(base.size() + 1U + escaped.size());
  out.append(base);
  out.push_back('/');
  out.append(escaped);
  return out;
}

std::string join_index(const std::string& base, std::size_t index) {
  return base + "/" + std::to_string(index);
}

const json* find_field(const json& obj, const char* key) {
  if (!obj.is_object()) {
    return nullptr;
  }
  const auto it = obj.find(key);
  return it == obj.end() ? nullptr : &*it;
}

std::optional<std::int64_t> as_i64(const json& val) {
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

bool is_valid_u32_positive(const json& val) {
  const auto parsed = as_i64(val);
  if (!parsed || *parsed <= 0) {
    return false;
  }
  return static_cast<std::uint64_t>(*parsed) <= std::numeric_limits<std::uint32_t>::max();
}

bool is_valid_u32_non_negative(const json& val) {
  const auto parsed = as_i64(val);
  if (!parsed || *parsed < 0) {
    return false;
  }
  return static_cast<std::uint64_t>(*parsed) <= std::numeric_limits<std::uint32_t>::max();
}

bool parse_positive_finite_double(std::string_view sv, double& out) noexcept {
  if (sv.empty()) {
    return false;
  }
  double val = 0.0;
  const char* begin = sv.data();
  const char* end = sv.data() + sv.size();
  const auto res = std::from_chars(begin, end, val);
  if (res.ec != std::errc{} || res.ptr != end || !std::isfinite(val) || val <= 0.0) {
    return false;
  }
  out = val;
  return true;
}

bool is_valid_transfer(std::string_view name) noexcept {
  return name == "linear" || name == "bt709" || name == "rec709" || name == "bt1886" ||
         name == "sdr" || name == "srgb" || name == "pq" || name == "hlg";
}

bool is_valid_primaries(std::string_view name) noexcept {
  return name == "bt709" || name == "rec709" || name == "bt601" || name == "display_p3" ||
         name == "p3" || name == "bt2020" || name == "rec2020" || name == "aces_ap0" ||
         name == "aces_ap1" || name == "acescg";
}

bool is_valid_color_matrix(std::string_view name) noexcept {
  return name == "bt709" || name == "rec709" || name == "bt601" || name == "bt2020" ||
         name == "bt2020_ncl" || name == "identity" || name == "rgb";
}

bool is_valid_color_range(std::string_view name) noexcept {
  return name == "limited" || name == "tv" || name == "video" || name == "full" || name == "pc";
}

bool is_valid_blend_mode(std::string_view name) noexcept {
  return name == "normal" || name == "source_over" || name == "add" || name == "multiply" ||
         name == "screen" || name == "overlay" || name == "soft_light";
}

bool is_valid_transition_layout(std::string_view name) noexcept {
  return name == "handle" || name == "ripple";
}

bool is_valid_overflow_policy(std::string_view name) noexcept {
  return name == "freeze_edge" || name == "transparent" || name == "loop";
}

bool file_exists_utf8(const std::string& utf8_path) {
  std::error_code ec;
  std::u8string u8s(utf8_path.size(), u8'\0');
  for (std::size_t i = 0; i < utf8_path.size(); ++i) {
    u8s[i] = static_cast<char8_t>(static_cast<unsigned char>(utf8_path[i]));
  }
  return std::filesystem::exists(std::filesystem::path(u8s), ec) && !ec;
}

struct ValidatorContext {
  const ValidationOptions& options;
  ValidationReport report;
  std::optional<PathResolver> path_resolver;
  std::unordered_set<std::string> declared_assets;

  struct ClipMeta {
    std::string track_id;
    TrackKind track_kind = TrackKind::video;
    std::string clip_id;
    ClipKind clip_kind = ClipKind::video;
    std::int64_t start_ms = 0;
    std::int64_t end_ms = 0;
  };
  std::unordered_map<std::string, TrackKind> tracks_by_id;
  std::unordered_map<std::string, std::unordered_map<std::string, ClipMeta>> clips_by_track;

  explicit ValidatorContext(const ValidationOptions& opts) : options(opts) {
    if (!opts.resource_root.empty()) {
      path_resolver.emplace(opts.resource_root);
    }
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

void validate_version(const json& root, ValidatorContext& ctx) {
  const json* ver = find_field(root, "version");
  if (ver == nullptr) {
    return;
  }
  const auto parsed = as_i64(*ver);
  if (!parsed || *parsed < 1 ||
      static_cast<std::uint64_t>(*parsed) > std::numeric_limits<std::uint32_t>::max()) {
    ctx.add_error("/version", "INVALID_VERSION",
                  "version must be a positive integer (>= 1).",
                  "Set \"version\": 1.");
    return;
  }
  if (*parsed > 1) {
    ctx.add_warning("/version", "UNKNOWN_VERSION",
                    "Draft version " + std::to_string(*parsed) +
                        " is newer than Draft v1; unknown fields may be ignored.",
                    "Use \"version\": 1 for Draft v1 compatibility.");
  }
}

void validate_canvas(const json& root, ValidatorContext& ctx) {
  const json* canvas = find_field(root, "canvas");
  if (canvas == nullptr) {
    ctx.add_error("/canvas", "MISSING_CANVAS", "Missing required 'canvas' object.",
                  "Add \"canvas\": {\"width\": 1920, \"height\": 1080} or {\"preset\": \"1080p\", \"aspect\": \"16:9\"}.");
    return;
  }
  if (!canvas->is_object()) {
    ctx.add_error("/canvas", "INVALID_CANVAS_TYPE", "'canvas' must be a JSON object.",
                  "Use an object with width/height or preset/aspect.");
    return;
  }

  const json* width_field = find_field(*canvas, "width");
  const json* height_field = find_field(*canvas, "height");
  const json* preset_field = find_field(*canvas, "preset");

  if (width_field != nullptr || height_field != nullptr) {
    bool ok_dims = true;
    if (width_field == nullptr || !is_valid_u32_positive(*width_field)) {
      ctx.add_error("/canvas/width", "INVALID_CANVAS_DIMENSION",
                    "canvas.width must be a positive integer in [1, 4294967295].",
                    "Set a positive integer width such as 1280 or 1920.");
      ok_dims = false;
    }
    if (height_field == nullptr || !is_valid_u32_positive(*height_field)) {
      ctx.add_error("/canvas/height", "INVALID_CANVAS_DIMENSION",
                    "canvas.height must be a positive integer in [1, 4294967295].",
                    "Set a positive integer height such as 720 or 1080.");
      ok_dims = false;
    }
    if (ok_dims) {
      return;
    }
    if (preset_field == nullptr) {
      return;
    }
  }

  if (preset_field != nullptr) {
    if (!preset_field->is_string()) {
      ctx.add_error("/canvas/preset", "INVALID_CANVAS_PRESET",
                    "canvas.preset must be a string.",
                    "Use one of: \"480p\", \"720p\", \"1080p\", \"1440p\", \"2k\", \"2160p\", \"4k\".");
    } else {
      std::string lower = preset_field->get<std::string>();
      for (char& ch : lower) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
      }
      const bool valid_preset = (lower == "480p" || lower == "720p" || lower == "1080p" ||
                                 lower == "1440p" || lower == "2k" || lower == "2160p" ||
                                 lower == "4k");
      if (!valid_preset) {
        ctx.add_error("/canvas/preset", "INVALID_CANVAS_PRESET",
                      "Unknown canvas preset '" + preset_field->get<std::string>() + "'.",
                      "Use one of: \"480p\", \"720p\", \"1080p\", \"1440p\", \"2k\", \"2160p\", \"4k\".");
      }
    }

    if (const json* aspect_field = find_field(*canvas, "aspect");
        aspect_field != nullptr && !aspect_field->is_null()) {
      if (!aspect_field->is_string()) {
        ctx.add_error("/canvas/aspect", "INVALID_CANVAS_ASPECT",
                      "canvas.aspect must be a 'W:H' string.",
                      "Set aspect such as \"16:9\", \"9:16\", \"1:1\", or \"4:3\".");
      } else {
        const std::string aspect = aspect_field->get<std::string>();
        const std::size_t colon = aspect.find(':');
        double ar_w = 0.0;
        double ar_h = 0.0;
        const bool valid_aspect =
            colon != std::string::npos && colon > 0U && colon + 1U < aspect.size() &&
            parse_positive_finite_double(std::string_view(aspect).substr(0U, colon), ar_w) &&
            parse_positive_finite_double(std::string_view(aspect).substr(colon + 1U), ar_h);
        if (!valid_aspect) {
          ctx.add_error("/canvas/aspect", "INVALID_CANVAS_ASPECT",
                        "Invalid canvas aspect ratio '" + aspect + "'.",
                        "Format as positive 'W:H', e.g. \"16:9\", \"9:16\", \"2.39:1\".");
        }
      }
    }
    return;
  }

  ctx.add_error("/canvas", "MISSING_CANVAS_SIZE",
                "canvas must specify either {width, height} or {preset, aspect?}.",
                "Provide positive integers width/height or a semantic preset like \"1080p\".");
}

void validate_asset_path(const std::string& path_str, const std::string& ptr,
                         const char* not_found_code, ValidatorContext& ctx) {
  const PathResolver dummy_resolver("");
  const auto normalized = dummy_resolver.resolve(path_str);
  if (!normalized) {
    ctx.add_error(ptr, "INVALID_ASSET_PATH",
                  "Asset path '" + path_str + "' must be a non-empty relative POSIX path.",
                  "Use forward slashes without leading '/' or drive letters (e.g. \"media/a.mp4\").");
    return;
  }
  if (ctx.options.check_asset_files && ctx.path_resolver.has_value()) {
    const auto resolved = ctx.path_resolver->resolve(path_str);
    if (resolved && !file_exists_utf8(resolved.value())) {
      ctx.add_error(ptr, not_found_code,
                    "Referenced file does not exist: '" + resolved.value() + "'.",
                    "Verify the relative path under resource_root '" + ctx.options.resource_root +
                        "'.");
    }
  }
}

void validate_assets(const json& root, ValidatorContext& ctx) {
  const json* assets = find_field(root, "assets");
  if (assets == nullptr) {
    ctx.add_warning("/assets", "MISSING_ASSETS",
                    "Top-level 'assets' object is missing; treated as empty.",
                    "Declare \"assets\": { ... } for all referenced media files.");
    return;
  }
  if (!assets->is_object()) {
    ctx.add_error("/assets", "INVALID_ASSETS_TYPE", "'assets' must be a JSON object.",
                  "Use an object mapping asset IDs to relative POSIX paths or asset objects.");
    return;
  }

  for (auto it = assets->begin(); it != assets->end(); ++it) {
    const std::string& id = it.key();
    const json& val = it.value();
    const std::string entry_ptr = join_ptr("/assets", id);

    if (id.empty()) {
      ctx.add_error(entry_ptr, "EMPTY_ASSET_ID", "Asset ID key must not be empty.",
                    "Use a non-empty identifier such as \"a1\".");
      continue;
    }

    if (val.is_string()) {
      ctx.declared_assets.insert(id);
      validate_asset_path(val.get<std::string>(), entry_ptr, "ASSET_FILE_NOT_FOUND", ctx);
      continue;
    }

    if (!val.is_object()) {
      ctx.add_error(entry_ptr, "INVALID_ASSET_ENTRY",
                    "Asset '" + id + "' must be a string path or an object.",
                    "Use \"media/a.mp4\" or {\"path\": \"media/a.mp4\"}.");
      continue;
    }

    const json* path_field = find_field(val, "path");
    if (path_field == nullptr || !path_field->is_string()) {
      ctx.add_error(join_ptr(entry_ptr, "path"), "INVALID_ASSET_PATH",
                    "Asset '" + id + "' is missing a valid string 'path'.",
                    "Add \"path\": \"media/file.mp4\".");
      continue;
    }
    ctx.declared_assets.insert(id);
    validate_asset_path(path_field->get<std::string>(), join_ptr(entry_ptr, "path"),
                        "ASSET_FILE_NOT_FOUND", ctx);

    if (const json* idt_obj = find_field(val, "idt"); idt_obj != nullptr && !idt_obj->is_null()) {
      const std::string idt_ptr = join_ptr(entry_ptr, "idt");
      if (!idt_obj->is_object()) {
        ctx.add_error(idt_ptr, "INVALID_IDT", "asset.idt must be an object.",
                      "Provide {\"lut\": \"luts/input.cube\", \"output_transfer\": \"bt709\"}.");
      } else {
        const json* lut_field = find_field(*idt_obj, "lut");
        if (lut_field == nullptr || !lut_field->is_string() || lut_field->get<std::string>().empty()) {
          ctx.add_error(join_ptr(idt_ptr, "lut"), "INVALID_IDT_LUT",
                        "asset.idt.lut must be a non-empty relative POSIX path.",
                        "Specify a .cube 3D LUT relative path.");
        } else {
          validate_asset_path(lut_field->get<std::string>(), join_ptr(idt_ptr, "lut"),
                              "IDT_LUT_NOT_FOUND", ctx);
        }
        if (const json* tf = find_field(*idt_obj, "output_transfer");
            tf != nullptr && !tf->is_null()) {
          if (!tf->is_string() || !is_valid_transfer(tf->get<std::string>())) {
            ctx.add_error(join_ptr(idt_ptr, "output_transfer"), "INVALID_IDT_TRANSFER",
                          "Invalid idt.output_transfer value.",
                          "Use one of: linear, bt709, rec709, bt1886, sdr, srgb, pq, hlg.");
          }
        }
        if (const json* pr = find_field(*idt_obj, "output_primaries");
            pr != nullptr && !pr->is_null()) {
          if (!pr->is_string() || !is_valid_primaries(pr->get<std::string>())) {
            ctx.add_error(join_ptr(idt_ptr, "output_primaries"), "INVALID_IDT_PRIMARIES",
                          "Invalid idt.output_primaries value.",
                          "Use one of: bt709, rec709, bt601, display_p3, p3, bt2020, rec2020, aces_ap0, aces_ap1, acescg.");
          }
        }
      }
    }

    if (const json* co_obj = find_field(val, "color_override");
        co_obj != nullptr && !co_obj->is_null()) {
      const std::string co_ptr = join_ptr(entry_ptr, "color_override");
      if (!co_obj->is_object()) {
        ctx.add_error(co_ptr, "INVALID_COLOR_OVERRIDE", "asset.color_override must be an object.",
                      "Provide primaries, transfer, matrix, and/or range fields.");
      } else {
        if (const json* pr = find_field(*co_obj, "primaries"); pr != nullptr && !pr->is_null()) {
          if (!pr->is_string() || !is_valid_primaries(pr->get<std::string>())) {
            ctx.add_error(join_ptr(co_ptr, "primaries"), "INVALID_IDT_PRIMARIES",
                          "Invalid color_override.primaries value.",
                          "Use bt709, bt601, display_p3, bt2020, aces_ap0, or aces_ap1.");
          }
        }
        if (const json* tf = find_field(*co_obj, "transfer"); tf != nullptr && !tf->is_null()) {
          if (!tf->is_string() || !is_valid_transfer(tf->get<std::string>())) {
            ctx.add_error(join_ptr(co_ptr, "transfer"), "INVALID_IDT_TRANSFER",
                          "Invalid color_override.transfer value.",
                          "Use linear, bt709, srgb, pq, or hlg.");
          }
        }
        if (const json* mx = find_field(*co_obj, "matrix"); mx != nullptr && !mx->is_null()) {
          if (!mx->is_string() || !is_valid_color_matrix(mx->get<std::string>())) {
            ctx.add_error(join_ptr(co_ptr, "matrix"), "INVALID_COLOR_MATRIX",
                          "Invalid color_override.matrix value.",
                          "Use bt709, bt601, bt2020_ncl, or identity.");
          }
        }
        if (const json* rg = find_field(*co_obj, "range"); rg != nullptr && !rg->is_null()) {
          if (!rg->is_string() || !is_valid_color_range(rg->get<std::string>())) {
            ctx.add_error(join_ptr(co_ptr, "range"), "INVALID_COLOR_RANGE",
                          "Invalid color_override.range value.",
                          "Use limited (tv/video) or full (pc).");
          }
        }
      }
    }
  }
}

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
    case core::AnimValueType::color_rgba:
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

std::optional<core::AnimValueType> infer_literal_type(const json& val) noexcept {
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

  for (std::size_t t_idx = 0; t_idx < tracks->size(); ++t_idx) {
    const json& track_obj = (*tracks)[t_idx];
    const std::string track_ptr = join_index("/tracks", t_idx);
    if (!track_obj.is_object()) {
      ctx.add_error(track_ptr, "INVALID_TRACK_ENTRY", "Track entry must be a JSON object.",
                    "Provide {\"id\": \"v1\", \"kind\": \"video\", \"clips\": []}.");
      continue;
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
      }
    }

    const json* kind_field = find_field(track_obj, "kind");
    std::optional<TrackKind> track_kind;
    if (kind_field != nullptr && kind_field->is_string()) {
      const std::string k = kind_field->get<std::string>();
      if (k == "video") {
        track_kind = TrackKind::video;
      } else if (k == "audio") {
        track_kind = TrackKind::audio;
      }
    }
    if (!track_kind.has_value()) {
      ctx.add_error(join_ptr(track_ptr, "kind"), "INVALID_TRACK_KIND",
                    "Track 'kind' must be \"video\" or \"audio\".",
                    "Set \"kind\": \"video\" or \"kind\": \"audio\".");
      continue;
    }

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
          const json& clip_obj = (*clips)[c_idx];
          const std::string clip_ptr = join_index(clips_ptr, c_idx);
          if (!clip_obj.is_object()) {
            ctx.add_error(clip_ptr, "INVALID_CLIP_ENTRY", "Clip entry must be an object.",
                          "Provide a clip object with id, type, asset, and timeline.");
            continue;
          }

          const json* clip_id_f = find_field(clip_obj, "id");
          std::string clip_id;
          if (clip_id_f == nullptr || !clip_id_f->is_string() ||
              clip_id_f->get<std::string>().empty()) {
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

          const json* type_f = find_field(clip_obj, "type");
          std::optional<ClipKind> clip_kind;
          if (type_f != nullptr && type_f->is_string()) {
            const std::string t_str = type_f->get<std::string>();
            if (*track_kind == TrackKind::video && t_str == "video") {
              clip_kind = ClipKind::video;
            } else if (*track_kind == TrackKind::video && t_str == "image") {
              clip_kind = ClipKind::image;
            } else if (*track_kind == TrackKind::audio && t_str == "audio") {
              clip_kind = ClipKind::audio;
            }
          }
          if (!clip_kind.has_value()) {
            ctx.add_error(join_ptr(clip_ptr, "type"), "INVALID_CLIP_TYPE",
                          "Clip 'type' is missing or incompatible with track kind.",
                          *track_kind == TrackKind::video
                              ? "Use \"video\" or \"image\" on a video track."
                              : "Use \"audio\" on an audio track.");
          }
          const bool is_image = clip_kind.has_value() && *clip_kind == ClipKind::image;

          const json* asset_f = find_field(clip_obj, "asset");
          if (asset_f == nullptr || !asset_f->is_string() || asset_f->get<std::string>().empty()) {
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

          if (const json* layer_f = find_field(clip_obj, "layer"); layer_f != nullptr) {
            if (!is_valid_u32_non_negative(*layer_f)) {
              ctx.add_error(join_ptr(clip_ptr, "layer"), "INVALID_CLIP_LAYER",
                            "Clip 'layer' must be an integer in [0, 4294967295].",
                            "Use a non-negative integer layer.");
            }
          }

          bool has_start = false;
          std::int64_t start_ms = 0;
          bool has_end = false;
          std::int64_t end_ms = 0;
          const json* tl_f = find_field(clip_obj, "timeline");
          const std::string tl_ptr = join_ptr(clip_ptr, "timeline");
          if (tl_f == nullptr || !tl_f->is_object()) {
            ctx.add_error(tl_ptr, "INVALID_TIMELINE",
                          "Clip 'timeline' must be an object with integer start and end.",
                          "Add \"timeline\": {\"start\": 0, \"end\": 3000}.");
          } else {
            const json* s_f = find_field(*tl_f, "start");
            const json* e_f = find_field(*tl_f, "end");
            const auto parsed_s = (s_f != nullptr) ? as_i64(*s_f) : std::nullopt;
            if (!parsed_s.has_value() || *parsed_s < 0) {
              ctx.add_error(join_ptr(tl_ptr, "start"), "INVALID_TIMELINE_START",
                            "timeline.start must be a non-negative integer (ms).",
                            "Set start >= 0.");
            } else {
              has_start = true;
              start_ms = *parsed_s;
            }
            const auto parsed_e = (e_f != nullptr) ? as_i64(*e_f) : std::nullopt;
            if (!parsed_e.has_value()) {
              ctx.add_error(join_ptr(tl_ptr, "end"), "INVALID_TIMELINE_END",
                            "timeline.end must be an integer (ms).",
                            "Set end > start.");
            } else {
              has_end = true;
              end_ms = *parsed_e;
              if (has_start && end_ms <= start_ms) {
                ctx.add_error(join_ptr(tl_ptr, "end"), "INVALID_TIMELINE_END",
                              "timeline.end (" + std::to_string(end_ms) +
                                  ") must be strictly greater than timeline.start (" +
                                  std::to_string(start_ms) + ").",
                              "Increase timeline.end so end > start.");
              }
            }
          }

          if (!is_image) {
            const json* src_f = find_field(clip_obj, "source");
            const std::string src_ptr = join_ptr(clip_ptr, "source");
            if (src_f == nullptr || !src_f->is_object()) {
              ctx.add_error(src_ptr, "INVALID_SOURCE",
                            "Video/audio clip must provide a 'source' object with 'in'.",
                            "Add \"source\": {\"in\": 0}.");
            } else {
              const json* in_f = find_field(*src_f, "in");
              const auto in_val = (in_f != nullptr) ? as_i64(*in_f) : std::nullopt;
              if (!in_val.has_value() || *in_val < 0) {
                ctx.add_error(join_ptr(src_ptr, "in"), "INVALID_SOURCE_IN",
                              "source.in must be a non-negative integer (ms).",
                              "Set source.in >= 0.");
              }
            }
          }

          double speed = 1.0;
          if (!is_image) {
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
          }

          if (clip_kind.has_value() && *clip_kind == ClipKind::video) {
            if (const json* ha_f = find_field(clip_obj, "has_audio");
                ha_f != nullptr && !ha_f->is_boolean()) {
              ctx.add_error(join_ptr(clip_ptr, "has_audio"), "INVALID_BOOLEAN_FIELD",
                            "Clip 'has_audio' must be a boolean.", "Set true or false.");
            }
          }

          if (has_start && has_end && end_ms > start_ms) {
            constexpr double kNsPerMs = 1'000'000.0;
            const double span_ns = static_cast<double>(end_ms - start_ms) * kNsPerMs * speed;
            if (!std::isfinite(span_ns) || span_ns < 1.0 ||
                span_ns >= static_cast<double>(std::numeric_limits<std::int64_t>::max())) {
              ctx.add_error(tl_ptr, "TIMELINE_SPEED_OVERFLOW",
                            "Clip duration multiplied by speed overflows or underflows nanosecond range.",
                            "Adjust timeline window or speed.");
            }
          }

          if (const json* fx_arr = find_field(clip_obj, "effects");
              fx_arr != nullptr && !fx_arr->is_null()) {
            const std::string fx_ptr = join_ptr(clip_ptr, "effects");
            if (*track_kind != TrackKind::video) {
              ctx.add_warning(fx_ptr, "INVALID_EFFECTS_FIELD",
                              "Clip 'effects' are only supported on video tracks and will be ignored.",
                              "Remove 'effects' from audio track clips.");
            } else if (!fx_arr->is_array()) {
              ctx.add_error(fx_ptr, "INVALID_EFFECTS_FIELD", "Clip 'effects' must be an array.",
                            "Provide an array of {\"id\": ..., \"asset\": ...} objects.");
            } else {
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
                if (fasset == nullptr || !fasset->is_string() ||
                    fasset->get<std::string>().empty()) {
                  ctx.add_error(join_ptr(item_ptr, "asset"), "INVALID_EFFECT_ENTRY",
                                "Effect 'asset' must be a non-empty string.",
                                "Reference an assets{} key or registered package_id.");
                }
              }
            }
          }

          if (!clip_id.empty() && clip_kind.has_value()) {
            ValidatorContext::ClipMeta meta;
            meta.track_id = track_id;
            meta.track_kind = *track_kind;
            meta.clip_id = clip_id;
            meta.clip_kind = *clip_kind;
            meta.start_ms = has_start ? start_ms : 0;
            meta.end_ms = has_end ? end_ms : 0;
            track_clips.emplace(clip_id, std::move(meta));
          }
        }
      }
    }

    if (const json* transitions = find_field(track_obj, "transitions"); transitions != nullptr) {
      const std::string trs_ptr = join_ptr(track_ptr, "transitions");
      if (*track_kind != TrackKind::video) {
        ctx.add_warning(trs_ptr, "INVALID_TRANSITIONS_FIELD",
                        "Track 'transitions' are only supported on video tracks and will be ignored.",
                        "Remove 'transitions' from audio tracks.");
      } else if (!transitions->is_array()) {
        ctx.add_error(trs_ptr, "INVALID_TRANSITIONS_FIELD",
                      "Track 'transitions' must be an array.",
                      "Provide an array of transition objects.");
      } else {
        for (std::size_t ti = 0; ti < transitions->size(); ++ti) {
          const json& tr = (*transitions)[ti];
          const std::string tr_ptr = join_index(trs_ptr, ti);
          if (!tr.is_object()) {
            ctx.add_error(tr_ptr, "INVALID_TRANSITION_ENTRY",
                          "Transition entry must be an object.",
                          "Provide {id, from_clip, to_clip, duration}.");
            continue;
          }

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

          if (const json* lay_f = find_field(tr, "layout");
              lay_f != nullptr && !lay_f->is_null()) {
            if (!lay_f->is_string() || !is_valid_transition_layout(lay_f->get<std::string>())) {
              ctx.add_error(join_ptr(tr_ptr, "layout"), "INVALID_TRANSITION_LAYOUT",
                            "Transition 'layout' must be \"handle\" or \"ripple\".",
                            "Set \"layout\": \"handle\" or \"ripple\".");
            }
          }

          if (const json* ov_f = find_field(tr, "overflow");
              ov_f != nullptr && !ov_f->is_null()) {
            if (!ov_f->is_string() || !is_valid_overflow_policy(ov_f->get<std::string>())) {
              ctx.add_error(join_ptr(tr_ptr, "overflow"), "INVALID_TRANSITION_OVERFLOW",
                            "Transition 'overflow' must be \"freeze_edge\", \"transparent\", or \"loop\".",
                            "Set a valid overflow policy.");
            }
          }
        }
      }
    }

    if (!track_id.empty()) {
      ctx.clips_by_track.emplace(track_id, std::move(track_clips));
    }
  }
}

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

  if (const json* p_tracks = find_field(*params, "tracks");
      p_tracks != nullptr && !p_tracks->is_null()) {
    if (!p_tracks->is_object()) {
      ctx.add_error("/params/tracks", "INVALID_PARAMS_TYPE", "'params.tracks' must be an object.",
                    "Map track IDs to {volume, mute}.");
    } else {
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
        if (const json* vol = find_field(it.value(), "volume"); vol != nullptr) {
          validate_anim_double(*vol, join_ptr(entry_ptr, "volume"), 1.0,
                               /*require_non_negative=*/true, ctx);
        }
        if (const json* mute = find_field(it.value(), "mute");
            mute != nullptr && !mute->is_null() && !mute->is_boolean()) {
          ctx.add_error(join_ptr(entry_ptr, "mute"), "INVALID_BOOLEAN_FIELD",
                        "Track params 'mute' must be a boolean or null.", "Set true or false.");
        }
      }
    }
  }

  if (const json* p_clips = find_field(*params, "clips");
      p_clips != nullptr && !p_clips->is_null()) {
    if (!p_clips->is_object()) {
      ctx.add_error("/params/clips", "INVALID_PARAMS_TYPE", "'params.clips' must be an object.",
                    "Map clip IDs to clip parameter objects.");
    } else {
      for (auto it = p_clips->begin(); it != p_clips->end(); ++it) {
        const std::string entry_ptr = join_ptr("/params/clips", it.key());
        const json& cp = it.value();
        if (cp.is_null()) {
          continue;
        }
        if (!cp.is_object()) {
          ctx.add_error(entry_ptr, "INVALID_PARAMS_TYPE",
                        "Clip params entry must be an object or null.",
                        "Provide clip parameter fields inside an object.");
          continue;
        }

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

        if (const json* vol = find_field(cp, "volume"); vol != nullptr) {
          validate_anim_double(*vol, join_ptr(entry_ptr, "volume"), 1.0,
                               /*require_non_negative=*/true, ctx);
        }

        for (const char* fkey : {"fade_in", "fade_out"}) {
          if (const json* ff = find_field(cp, fkey); ff != nullptr && !ff->is_null()) {
            const auto ms = as_i64(*ff);
            if (!ms.has_value() || *ms < 0) {
              ctx.add_error(join_ptr(entry_ptr, fkey), "INVALID_FADE_DURATION",
                            std::string("Clip param '") + fkey +
                                "' must be a non-negative integer (ms) or null.",
                            "Set a non-negative integer duration in milliseconds.");
            }
          }
        }
      }
    }
  }

  if (const json* p_effects = find_field(*params, "effects");
      p_effects != nullptr && !p_effects->is_null()) {
    if (!p_effects->is_object()) {
      ctx.add_error("/params/effects", "INVALID_PARAMS_TYPE",
                    "'params.effects' must be an object.",
                    "Map effect/transition IDs to {bypass, args}.");
    } else {
      for (auto it = p_effects->begin(); it != p_effects->end(); ++it) {
        const std::string entry_ptr = join_ptr("/params/effects", it.key());
        const json& ep = it.value();
        if (ep.is_null()) {
          continue;
        }
        if (!ep.is_object()) {
          ctx.add_error(entry_ptr, "INVALID_PARAMS_TYPE",
                        "Effect params entry must be an object or null.",
                        "Provide {\"bypass\": false, \"args\": {...}}.");
          continue;
        }
        if (const json* bp = find_field(ep, "bypass");
            bp != nullptr && !bp->is_null() && !bp->is_boolean()) {
          ctx.add_error(join_ptr(entry_ptr, "bypass"), "INVALID_BOOLEAN_FIELD",
                        "Effect param 'bypass' must be a boolean or null.",
                        "Set true or false.");
        }
        if (const json* args = find_field(ep, "args"); args != nullptr && !args->is_null()) {
          const std::string args_ptr = join_ptr(entry_ptr, "args");
          if (!args->is_object()) {
            ctx.add_error(args_ptr, "INVALID_PARAMS_TYPE",
                          "Effect param 'args' must be an object or null.",
                          "Provide named argument key-value pairs.");
          } else {
            for (auto ait = args->begin(); ait != args->end(); ++ait) {
              const std::string arg_ptr = join_ptr(args_ptr, ait.key());
              if (ait.key().empty()) {
                ctx.add_error(arg_ptr, "INVALID_PARAM_VALUE",
                              "Effect arg key must not be empty.",
                              "Use a non-empty argument name.");
                continue;
              }
              validate_anim_value(ait.value(), arg_ptr, ctx);
            }
          }
        }
      }
    }
  }
}

bool is_parser_warning_already_covered(const std::string& warning,
                                       const std::vector<ValidationIssue>& existing) {
  auto has_code = [&](std::string_view code) {
    return std::any_of(existing.begin(), existing.end(), [&](const ValidationIssue& i) {
      return i.code == code;
    });
  };
  auto has_path_substr = [&](std::string_view needle) {
    return std::any_of(existing.begin(), existing.end(), [&](const ValidationIssue& i) {
      return i.path.find(needle) != std::string::npos;
    });
  };

  if (warning.find("assets missing") != std::string::npos && has_code("MISSING_ASSETS")) {
    return true;
  }
  if (warning.find("assets must be an object") != std::string::npos &&
      has_code("INVALID_ASSETS_TYPE")) {
    return true;
  }
  if (warning.find("version") != std::string::npos && has_code("INVALID_VERSION")) {
    return true;
  }
  if (warning.find("duplicate id") != std::string::npos &&
      (has_code("DUPLICATE_TRACK_ID") || has_code("DUPLICATE_CLIP_ID") ||
       has_code("DUPLICATE_TRANSITION_ID") || has_code("DUPLICATE_EFFECT_ID"))) {
    return true;
  }
  if (warning.find("blend_mode") != std::string::npos && has_code("INVALID_BLEND_MODE")) {
    return true;
  }
  if (warning.find("speed") != std::string::npos && has_code("INVALID_SPEED")) {
    return true;
  }
  if (warning.find("timeline") != std::string::npos &&
      (has_code("INVALID_TIMELINE") || has_code("INVALID_TIMELINE_START") ||
       has_code("INVALID_TIMELINE_END") || has_code("TIMELINE_SPEED_OVERFLOW"))) {
    return true;
  }
  if (warning.find("source") != std::string::npos &&
      (has_code("INVALID_SOURCE") || has_code("INVALID_SOURCE_IN"))) {
    return true;
  }
  if (warning.find("easing") != std::string::npos && has_code("INVALID_EASING")) {
    return true;
  }
  if (warning.find("ease") != std::string::npos && has_code("INVALID_BEZIER_EASE")) {
    return true;
  }
  if (warning.find("in_handle") != std::string::npos ||
      warning.find("out_handle") != std::string::npos) {
    if (has_code("INVALID_KEYFRAME_HANDLE")) {
      return true;
    }
  }
  if (warning.find("keyframes") != std::string::npos &&
      (has_code("INVALID_KEYFRAMES") || has_code("KEYFRAME_TIME_DECREASING") ||
       has_code("NON_FINITE_NUMBER"))) {
    return true;
  }
  if (warning.find("fade_in") != std::string::npos ||
      warning.find("fade_out") != std::string::npos) {
    if (has_code("INVALID_FADE_DURATION")) {
      return true;
    }
  }
  if (warning.find("transitions") != std::string::npos &&
      (has_code("INVALID_TRANSITIONS_FIELD") || has_code("INVALID_TRANSITION_ENTRY") ||
       has_code("INVALID_TRANSITION_DURATION") || has_code("INVALID_TRANSITION_ALIGNMENT") ||
       has_code("INVALID_TRANSITION_LAYOUT") || has_code("INVALID_TRANSITION_OVERFLOW") ||
       has_code("INVALID_TRANSITION_CLIPS") || has_code("MISSING_TRANSITION_ID"))) {
    return true;
  }
  if (warning.find("effects") != std::string::npos &&
      (has_code("INVALID_EFFECTS_FIELD") || has_code("INVALID_EFFECT_ENTRY") ||
       has_code("DUPLICATE_EFFECT_ID"))) {
    return true;
  }
  if (warning.find("params") != std::string::npos && has_path_substr("/params")) {
    // 若已存在具体参数报错且 warning 仅是重复的通用类型拒绝，则避免重复噪声。
    if (warning.find("must be an object") != std::string::npos && has_code("INVALID_PARAMS_TYPE")) {
      return true;
    }
    if (warning.find("must be a boolean") != std::string::npos &&
        has_code("INVALID_BOOLEAN_FIELD")) {
      return true;
    }
    if (warning.find("must be a number or keyframe object") != std::string::npos &&
        has_code("INVALID_PARAM_VALUE")) {
      return true;
    }
    if (warning.find("unknown type") != std::string::npos && has_code("INVALID_ANIM_VALUE_TYPE")) {
      return true;
    }
  }
  if (warning.find("idt") != std::string::npos &&
      (has_code("INVALID_IDT") || has_code("INVALID_IDT_LUT") ||
       has_code("INVALID_IDT_TRANSFER") || has_code("INVALID_IDT_PRIMARIES"))) {
    return true;
  }
  if (warning.find("color_override") != std::string::npos &&
      (has_code("INVALID_COLOR_OVERRIDE") || has_code("INVALID_IDT_PRIMARIES") ||
       has_code("INVALID_IDT_TRANSFER") || has_code("INVALID_COLOR_MATRIX") ||
       has_code("INVALID_COLOR_RANGE"))) {
    return true;
  }
  if (warning.find("unknown kind") != std::string::npos && has_code("INVALID_TRACK_KIND")) {
    return true;
  }
  if (warning.find("mismatched type") != std::string::npos && has_code("INVALID_CLIP_TYPE")) {
    return true;
  }
  if (warning.find("missing asset") != std::string::npos && has_code("MISSING_CLIP_ASSET")) {
    return true;
  }
  if (warning.find("layer") != std::string::npos && has_code("INVALID_CLIP_LAYER")) {
    return true;
  }
  if ((warning.find("reversed") != std::string::npos ||
       warning.find("preserve_pitch") != std::string::npos ||
       warning.find("has_audio") != std::string::npos) &&
      has_code("INVALID_BOOLEAN_FIELD")) {
    return true;
  }
  if (warning.find("missing or empty id") != std::string::npos &&
      (has_code("MISSING_TRACK_ID") || has_code("MISSING_CLIP_ID") ||
       has_code("MISSING_TRANSITION_ID"))) {
    return true;
  }
  if (warning.find("not an object") != std::string::npos &&
      (has_code("INVALID_TRACK_ENTRY") || has_code("INVALID_CLIP_ENTRY") ||
       has_code("INVALID_TRANSITION_ENTRY"))) {
    return true;
  }
  if (warning.find("asset '") != std::string::npos &&
      (has_code("INVALID_ASSET_ENTRY") || has_code("INVALID_ASSET_PATH"))) {
    return true;
  }
  if (warning.find("asset: empty id") != std::string::npos && has_code("EMPTY_ASSET_ID")) {
    return true;
  }
  if (warning.find("clips must be an array") != std::string::npos &&
      has_code("INVALID_CLIPS_TYPE")) {
    return true;
  }
  return false;
}

}  // namespace

ValidationReport validate_draft_json(std::string_view json_text,
                                     const ValidationOptions& options) {
  ValidatorContext ctx(options);

  json root;
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS) || defined(_CPPUNWIND)
  try {
    root = json::parse(json_text.begin(), json_text.end());
  } catch (const json::parse_error& err) {
    ctx.add_error("/", "JSON_SYNTAX_ERROR",
                  std::string("JSON syntax error at byte ") + std::to_string(err.byte) + ": " +
                      err.what(),
                  "Fix malformed JSON syntax (quotes, commas, brackets, or braces).");
    return std::move(ctx.report);
  }
#else
  root = json::parse(json_text.begin(), json_text.end(), nullptr, false);
  if (root.is_discarded()) {
    ctx.add_error("/", "JSON_SYNTAX_ERROR", "Malformed JSON syntax.",
                  "Fix malformed JSON syntax (quotes, commas, brackets, or braces).");
    return std::move(ctx.report);
  }
#endif

  if (!root.is_object()) {
    ctx.add_error("/", "ROOT_NOT_OBJECT", "Draft root must be a JSON object.",
                  "Wrap the draft document in a top-level JSON object { ... }.");
    return std::move(ctx.report);
  }

  validate_version(root, ctx);
  validate_canvas(root, ctx);
  validate_assets(root, ctx);
  validate_tracks(root, ctx);
  validate_params(root, ctx);

  // 串联 parse_draft()，确保任何解析器告警都被结构化透出且不产生重复噪声。
  const auto parsed = parse_draft(json_text);
  if (!parsed) {
    if (!ctx.report.has_errors()) {
      ctx.add_error("/", "PARSER_ERROR",
                    "Draft rejected by parse_draft() with invalid_argument.",
                    "Ensure canvas and tracks are valid.");
    }
  } else {
    for (const std::string& warning : parsed.value().warnings) {
      if (!is_parser_warning_already_covered(warning, ctx.report.issues)) {
        ctx.add_warning("/", "PARSER_WARNING", warning,
                        "Review the referenced field in the draft.");
      }
    }
  }

  return std::move(ctx.report);
}

}  // namespace yacut::draft
