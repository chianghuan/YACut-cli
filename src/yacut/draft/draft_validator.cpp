// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/draft/draft_validator.hpp"
#include "yacut/draft/draft_validator_internal.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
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

using namespace validator_detail;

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
    ctx.enforce_known_fields = false;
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

  static constexpr std::array<std::string_view, 4> kCanvasFields = {
      "width", "height", "preset", "aspect",
  };
  validate_known_fields(
      *canvas, "/canvas", kCanvasFields, ctx,
      "Allowed canvas fields are width, height, preset, and aspect.",
      [](std::string_view key) -> std::string {
        if (key == "fps" || key == "frame_rate" || key == "framerate") {
          return "Draft v1 canvas does not store FPS; pass '--fps <N>' (or '--workflow' / "
                 "'--preset') to 'yacut export'.";
        }
        return {};
      });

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
                         const char* not_found_code, bool allow_effect_dir,
                         ValidatorContext& ctx) {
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
    if (!resolved) {
      return;
    }
    std::error_code ec;
    const std::filesystem::path target_path = utf8_to_fs_path(resolved.value());
    if (!std::filesystem::exists(target_path, ec) || ec) {
      ctx.add_error(ptr, not_found_code,
                    "Referenced file or effect directory does not exist: '" + resolved.value() +
                        "'.",
                    "Verify the relative path under resource_root '" + ctx.options.resource_root +
                        "'.");
      return;
    }
    if (std::filesystem::is_regular_file(target_path, ec) && !ec) {
      return;
    }
    if (std::filesystem::is_directory(target_path, ec) && !ec) {
      const std::filesystem::path root_path = utf8_to_fs_path(ctx.options.resource_root);
      const std::filesystem::path canonical_root = std::filesystem::weakly_canonical(root_path, ec);
      if (ec) {
        ctx.add_error(ptr, not_found_code,
                      "Unable to canonicalize resource_root '" + ctx.options.resource_root + "'.",
                      "Ensure resource_root is a readable directory.");
        return;
      }
      const std::filesystem::path canonical_target =
          std::filesystem::weakly_canonical(target_path, ec);
      if (ec || !is_path_within_root(canonical_root, canonical_target)) {
        ctx.add_error(ptr, "INVALID_ASSET_PATH",
                      "Effect directory path '" + path_str + "' escapes resource_root '" +
                          ctx.options.resource_root + "' via traversal or symlink.",
                      "Keep bare effect directories strictly inside resource_root.");
        return;
      }
      if (!allow_effect_dir) {
        ctx.add_error(ptr, "INVALID_ASSET_DIRECTORY",
                      "Referenced path '" + resolved.value() +
                          "' is a directory, but this asset requires a regular file.",
                      "Provide a regular file path instead of a directory.");
        return;
      }
      auto has_safe_manifest = [&](const char* filename) {
        std::error_code mec;
        const std::filesystem::path candidate = canonical_target / filename;
        if (!std::filesystem::exists(candidate, mec) || mec) {
          return false;
        }
        const std::filesystem::path canon_manifest = std::filesystem::weakly_canonical(candidate, mec);
        if (mec || !is_path_within_root(canonical_target, canon_manifest)) {
          return false;
        }
        return std::filesystem::is_regular_file(canon_manifest, mec) && !mec;
      };
      if (has_safe_manifest("manifest.json") || has_safe_manifest("package.json")) {
        return;
      }
      ctx.add_error(ptr, "INVALID_EFFECT_DIRECTORY",
                    "Referenced directory '" + resolved.value() +
                        "' is not a valid bare effect directory (missing 'manifest.json' or "
                        "'package.json').",
                    "Point 'path' to a regular media file, a .yafx archive, or an effect directory "
                    "containing 'manifest.json' or 'package.json'.");
      return;
    }
    ctx.add_error(ptr, not_found_code,
                  "Referenced path '" + resolved.value() +
                      "' is neither a regular file nor a valid effect directory.",
                  "Verify the relative path under resource_root '" + ctx.options.resource_root +
                      "'.");
  }
}

void validate_asset_idt_and_color_override(const json& val, const std::string& entry_ptr,
                                           ValidatorContext& ctx) {
  if (const json* idt_obj = find_field(val, "idt"); idt_obj != nullptr && !idt_obj->is_null()) {
    const std::string idt_ptr = join_ptr(entry_ptr, "idt");
    if (!idt_obj->is_object()) {
      ctx.add_error(idt_ptr, "INVALID_IDT", "asset.idt must be an object.",
                    "Provide {\"lut\": \"luts/input.cube\", \"output_transfer\": \"bt709\"}.");
    } else {
      static constexpr std::array<std::string_view, 3> kIdtFields = {
          "lut", "output_transfer", "output_primaries",
      };
      validate_known_fields(*idt_obj, idt_ptr, kIdtFields, ctx,
                            "Allowed asset.idt fields: lut, output_transfer, output_primaries.");
      const json* lut_field = find_field(*idt_obj, "lut");
      if (lut_field == nullptr || !lut_field->is_string() ||
          lut_field->get<std::string>().empty()) {
        ctx.add_error(join_ptr(idt_ptr, "lut"), "INVALID_IDT_LUT",
                      "asset.idt.lut must be a non-empty relative POSIX path.",
                      "Specify a .cube 3D LUT relative path.");
      } else {
        validate_asset_path(lut_field->get<std::string>(), join_ptr(idt_ptr, "lut"),
                            "IDT_LUT_NOT_FOUND", /*allow_effect_dir=*/false, ctx);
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
          ctx.add_error(
              join_ptr(idt_ptr, "output_primaries"), "INVALID_IDT_PRIMARIES",
              "Invalid idt.output_primaries value.",
              "Use one of: bt709, rec709, bt601, display_p3, p3, bt2020, rec2020, aces_ap0, "
              "aces_ap1, acescg.");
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
      static constexpr std::array<std::string_view, 4> kColorOverrideFields = {
          "primaries", "transfer", "matrix", "range",
      };
      validate_known_fields(
          *co_obj, co_ptr, kColorOverrideFields, ctx,
          "Allowed asset.color_override fields: primaries, transfer, matrix, range.");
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
      ctx.asset_kinds[id] = AssetKind::media;
      const std::string path_str = val.get<std::string>();
      ctx.asset_paths[id] = path_str;
      validate_asset_path(path_str, entry_ptr, "ASSET_FILE_NOT_FOUND", /*allow_effect_dir=*/true,
                          ctx);
      continue;
    }

    if (!val.is_object()) {
      ctx.add_error(entry_ptr, "INVALID_ASSET_ENTRY",
                    "Asset '" + id + "' must be a string path or an object.",
                    "Use \"media/a.mp4\" or {\"path\": \"media/a.mp4\"}.");
      continue;
    }

    static constexpr std::array<std::string_view, 8> kAssetFields = {
        "path", "idt", "color_override", "kind", "font_family", "face_index", "license_ack",
        "language",
    };
    validate_known_fields(
        val, entry_ptr, kAssetFields, ctx,
        "Allowed asset fields: path, kind, idt, color_override, font_family, "
        "face_index, license_ack, language.",
        [](std::string_view key) -> std::string {
          if (key == "svg") {
            return "Draft v1 is pure path-based: save SVG content to an external .svg file and "
                   "reference it via \"path\".";
          }
          if (key == "effect_kind" || key == "glsl" || key == "lua" || key == "shaders" ||
              key == "outputs" || key == "view_box" || key == "bounds_padding") {
            return "Draft v1 is pure path-based: package effects as a .yafx archive or bare effect "
                   "directory (containing manifest.json/package.json) and reference it via \"path\".";
          }
          return {};
        });

    const json* path_field = find_field(val, "path");
    if (path_field == nullptr || !path_field->is_string()) {
      ctx.add_error(join_ptr(entry_ptr, "path"), "INVALID_ASSET_PATH",
                    "Asset '" + id + "' is missing a valid string 'path'.",
                    "Add \"path\": \"media/file.mp4\".");
      continue;
    }
    ctx.declared_assets.insert(id);
    const std::string path_str = path_field->get<std::string>();
    ctx.asset_paths[id] = path_str;
    validate_asset_text_fields(val, id, path_str, entry_ptr, ctx);
    const bool allow_effect_dir = (ctx.asset_kinds[id] == AssetKind::media);
    validate_asset_path(path_str, join_ptr(entry_ptr, "path"), "ASSET_FILE_NOT_FOUND",
                        allow_effect_dir, ctx);
    validate_asset_idt_and_color_override(val, entry_ptr, ctx);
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
      (has_code("INVALID_ASSET_ENTRY") || has_code("INVALID_ASSET_PATH") ||
       has_code("CONFLICTING_ASSET_SOURCE") || has_code("MISSING_VECTOR_SOURCE") ||
       has_code("INVALID_INLINE_SVG") || has_code("INVALID_VIEW_BOX") ||
       has_code("INVALID_BOUNDS_PADDING") || has_code("INVALID_EFFECT_OUTPUTS") ||
       has_code("INVALID_INLINE_EFFECT_KIND") || has_code("INVALID_INLINE_PARAM") ||
       has_code("DUPLICATE_EFFECT_PARAM") || has_code("INVALID_INLINE_SHADER") ||
       has_code("INVALID_INLINE_LUA") || has_code("INVALID_INLINE_TEXTURES") ||
       has_code("INVALID_UNIFORM_MAP") || has_code("NON_ANIMATABLE_JSON_PARAM") ||
       has_code("INVALID_ANIM_VALUE_TYPE") || has_code("INVALID_PARAM_VALUE") ||
       has_code("UNKNOWN_FIELD"))) {
    return true;
  }
  if (warning.find("asset: empty id") != std::string::npos && has_code("EMPTY_ASSET_ID")) {
    return true;
  }
  if (warning.find("clips must be an array") != std::string::npos &&
      has_code("INVALID_CLIPS_TYPE")) {
    return true;
  }
  if (warning.find(".kind:") != std::string::npos && has_code("INVALID_ASSET_KIND")) {
    return true;
  }
  if (warning.find("text_style") != std::string::npos &&
      (has_code("INVALID_TEXT_STYLE") || has_code("INVALID_FONT_WEIGHT") ||
       has_code("INVALID_TEXT_ALIGN") || has_code("INVALID_TEXT_STYLE_NUMBER") ||
       has_code("INVALID_TEXT_CONTENT") || has_code("INVALID_FONT_FAMILY") ||
       has_code("INVALID_FONT_ASSET") || has_code("INVALID_BOOLEAN_FIELD") ||
       has_code("INVALID_TEXT_ENUM") || has_code("INVALID_TEXT_SPAN") ||
       has_code("INVALID_ANIMATOR") || has_code("INVALID_ANIMATOR_EASING") ||
       has_code("CONFLICTING_FONT_ASSET_FIELD") || has_code("INVALID_UTF8"))) {
    return true;
  }
  if (warning.find("subtitle_position") != std::string::npos &&
      (has_code("INVALID_SUBTITLE_POSITION") || has_code("INVALID_TEXT_ENUM") ||
       has_code("INVALID_TEXT_STYLE_NUMBER"))) {
    return true;
  }
  if (warning.find("font_asset") != std::string::npos &&
      has_code("CONFLICTING_FONT_ASSET_FIELD")) {
    return true;
  }
  if ((warning.find("offset_ms") != std::string::npos ||
       warning.find("source_in_ms") != std::string::npos) &&
      has_code("INVALID_SUBTITLE_OFFSET")) {
    return true;
  }
  if (warning.find("words") != std::string::npos && has_code("INVALID_SUBTITLE_WORD")) {
    return true;
  }
  if (warning.find("face_index") != std::string::npos && has_code("INVALID_FACE_INDEX")) {
    return true;
  }
  if (warning.find("invalid span [start, end)") != std::string::npos &&
      (has_code("INVALID_EFFECT_SPAN") || has_code("UNKNOWN_FIELD"))) {
    return true;
  }
  if (warning.find("guide") != std::string::npos &&
      (has_code("INVALID_GUIDE_TRACK") || has_code("INVALID_BOOLEAN_FIELD") ||
       has_code("CONFLICTING_TRACK_ROLE"))) {
    return true;
  }
  if (warning.find("adjustment") != std::string::npos &&
      (has_code("INVALID_ADJUSTMENT_TRACK") || has_code("INVALID_ADJUSTMENT_CLIP") ||
       has_code("INVALID_BOOLEAN_FIELD") || has_code("CONFLICTING_TRACK_ROLE") ||
       has_code("INVALID_CLIP_TYPE") || has_code("INVALID_EFFECTS_FIELD"))) {
    return true;
  }
  if (warning.find(".matte") != std::string::npos &&
      (has_code("INVALID_MATTE_FIELD") || has_code("MISSING_MATTE_TRACK") ||
       has_code("INVALID_MATTE_MODE") || has_code("INVALID_MATTE_PORT") ||
       has_code("UNKNOWN_MATTE_PORT") || has_code("DANGLING_MATTE_EFFECT") ||
       has_code("INVALID_MATTE_EFFECT") || has_code("DUPLICATE_EFFECT_ID") ||
       has_code("MATTE_DEPENDENCY_CYCLE") || has_code("CONFLICTING_TRACK_ROLE"))) {
    return true;
  }
  if (warning.find("sizing_mode") != std::string::npos && has_code("INVALID_SIZING_MODE")) {
    return true;
  }
  if (warning.find("vector_style") != std::string::npos &&
      (has_code("INVALID_VECTOR_STYLE") || has_code("INVALID_PARAM_VALUE") ||
       has_code("INVALID_KEYFRAMES") || has_code("INVALID_BOOLEAN_FIELD"))) {
    return true;
  }
  if (warning.find("type 'json'") != std::string::npos &&
      (has_code("NON_ANIMATABLE_JSON_PARAM") || has_code("INVALID_PARAM_VALUE"))) {
    return true;
  }
  return false;
}

}  // namespace

ValidationReport validate_draft_json(std::string_view json_text,
                                     const ValidationOptions& options) {
  validator_detail::ValidatorContext ctx(options);

  validator_detail::json root;
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS) || defined(_CPPUNWIND)
  try {
    root = validator_detail::json::parse(json_text.begin(), json_text.end());
  } catch (const validator_detail::json::parse_error& err) {
    ctx.add_error("/", "JSON_SYNTAX_ERROR",
                  std::string("JSON syntax error at byte ") + std::to_string(err.byte) + ": " +
                      err.what(),
                  "Fix malformed JSON syntax (quotes, commas, brackets, or braces).");
    return std::move(ctx.report);
  }
#else
  root = validator_detail::json::parse(json_text.begin(), json_text.end(), nullptr, false);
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
  static constexpr std::array<std::string_view, 6> kRootFields = {
      "$schema", "version", "canvas", "assets", "tracks", "params",
  };
  validator_detail::validate_known_fields(
      root, "/", kRootFields, ctx,
      "Top-level Draft v1 fields are version, canvas, assets, tracks, and params.");
  validate_canvas(root, ctx);
  validate_assets(root, ctx);
  validator_detail::validate_tracks(root, ctx);
  validator_detail::validate_params(root, ctx);
  validator_detail::validate_font_requirements(ctx);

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
