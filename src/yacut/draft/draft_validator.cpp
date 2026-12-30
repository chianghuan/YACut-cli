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

void validate_view_box_json(const json& vb, const std::string& vb_ptr, ValidatorContext& ctx) {
  if (vb.is_array()) {
    if (vb.size() != 2U || !is_valid_u32_positive(vb[0]) || !is_valid_u32_positive(vb[1])) {
      ctx.add_error(vb_ptr, "INVALID_VIEW_BOX",
                    "view_box array must contain 2 positive integers [width, height].",
                    "Example: \"view_box\": [400, 200].");
    }
    return;
  }
  if (vb.is_object()) {
    static constexpr std::array<std::string_view, 2> kVbFields = {"width", "height"};
    validate_known_fields(vb, vb_ptr, kVbFields, ctx,
                          "Allowed view_box object fields are 'width' and 'height'.");
    const json* wf = find_field(vb, "width");
    const json* hf = find_field(vb, "height");
    if (wf == nullptr || !is_valid_u32_positive(*wf) || hf == nullptr ||
        !is_valid_u32_positive(*hf)) {
      ctx.add_error(vb_ptr, "INVALID_VIEW_BOX",
                    "view_box.width and view_box.height must be positive uint32 integers.",
                    "Example: \"view_box\": {\"width\": 400, \"height\": 200}.");
    }
    return;
  }
  ctx.add_error(vb_ptr, "INVALID_VIEW_BOX",
                "view_box must be [width, height] or {\"width\": ..., \"height\": ...}.",
                "Example: \"view_box\": [400, 200].");
}

bool contains_svg_root_tag(std::string_view xml) noexcept {
  for (std::size_t i = 0; i + 4U <= xml.size(); ++i) {
    if (xml[i] == '<') {
      std::size_t j = i + 1U;
      if (const std::size_t colon = xml.find(':', j);
          colon != std::string_view::npos && colon < j + 16U &&
          xml.find_first_of(" \t\r\n>/", j) > colon) {
        j = colon + 1U;
      }
      if (j + 3U <= xml.size() &&
          std::tolower(static_cast<unsigned char>(xml[j])) == 's' &&
          std::tolower(static_cast<unsigned char>(xml[j + 1U])) == 'v' &&
          std::tolower(static_cast<unsigned char>(xml[j + 2U])) == 'g') {
        if (j + 3U == xml.size()) return true;
        const char next = xml[j + 3U];
        if (next == ' ' || next == '\t' || next == '\r' || next == '\n' || next == '>' ||
            next == '/') {
          return true;
        }
      }
    }
  }
  return false;
}

void validate_inline_textures(const json& tex_arr, const std::string& tex_ptr,
                              ValidatorContext& ctx) {
  if (!tex_arr.is_array()) {
    ctx.add_error(tex_ptr, "INVALID_INLINE_TEXTURES",
                  "inline_effect 'textures' must be an array.",
                  "Provide an array of texture binding objects.");
    return;
  }
  std::unordered_set<std::uint32_t> seen_bindings;
  std::unordered_set<std::string> seen_names;
  for (std::size_t i = 0; i < tex_arr.size(); ++i) {
    const json& item = tex_arr[i];
    const std::string i_ptr = join_index(tex_ptr, i);
    if (!item.is_object()) {
      ctx.add_error(i_ptr, "INVALID_INLINE_TEXTURES",
                    "Texture binding entry must be an object.",
                    "Provide {\"binding\": 1, \"name\": \"u_input_a\", \"source\": \"input_a\"}.");
      continue;
    }
    static constexpr std::array<std::string_view, 7> kTexFields = {
        "binding", "name", "source", "path", "color_mode", "filter", "address",
    };
    validate_known_fields(item, i_ptr, kTexFields, ctx,
                          "Allowed texture fields: binding, name, source, path, color_mode, "
                          "filter, address.");
    const json* bf = find_field(item, "binding");
    const std::optional<std::int64_t> bi = (bf != nullptr) ? as_i64(*bf) : std::nullopt;
    if (bf == nullptr || !bi.has_value() || !is_valid_u32_positive(*bf)) {
      ctx.add_error(join_ptr(i_ptr, "binding"), "INVALID_INLINE_TEXTURES",
                    "Texture 'binding' must be an integer >= 1 (binding 0 is reserved for UBO).",
                    "Set binding >= 1.");
    } else {
      const auto b_val = static_cast<std::uint32_t>(*bi);
      if (!seen_bindings.insert(b_val).second) {
        ctx.add_error(join_ptr(i_ptr, "binding"), "INVALID_INLINE_TEXTURES",
                      "Duplicate texture binding slot " + std::to_string(b_val) + ".",
                      "Assign a unique binding slot per shader.");
      }
    }
    const json* nf = find_field(item, "name");
    if (nf == nullptr || !nf->is_string() || nf->get<std::string>().empty()) {
      ctx.add_error(join_ptr(i_ptr, "name"), "INVALID_INLINE_TEXTURES",
                    "Texture 'name' must be a non-empty string.",
                    "Set sampler variable name.");
    } else if (!seen_names.insert(nf->get<std::string>()).second) {
      ctx.add_error(join_ptr(i_ptr, "name"), "INVALID_INLINE_TEXTURES",
                    "Duplicate texture sampler name '" + nf->get<std::string>() + "'.",
                    "Assign a unique sampler name.");
    }
    if (const json* sf = find_field(item, "source"); sf != nullptr && !sf->is_null()) {
      const bool ok = sf->is_string() &&
                      (sf->get<std::string>() == "input_a" || sf->get<std::string>() == "input_b" ||
                       sf->get<std::string>() == "package_asset" ||
                       sf->get<std::string>() == "prev_pass" ||
                       sf->get<std::string>() == "builtin");
      if (!ok) {
        ctx.add_error(join_ptr(i_ptr, "source"), "INVALID_INLINE_TEXTURES",
                      "Invalid texture 'source' value.",
                      "Use input_a, input_b, package_asset, prev_pass, or builtin.");
      }
    }
    if (const json* cm = find_field(item, "color_mode"); cm != nullptr && !cm->is_null()) {
      if (!cm->is_string() ||
          (cm->get<std::string>() != "data" && cm->get<std::string>() != "working_color")) {
        ctx.add_error(join_ptr(i_ptr, "color_mode"), "INVALID_INLINE_TEXTURES",
                      "Invalid texture 'color_mode'.", "Use 'data' or 'working_color'.");
      }
    }
    if (const json* flt = find_field(item, "filter"); flt != nullptr && !flt->is_null()) {
      if (!flt->is_string() ||
          (flt->get<std::string>() != "linear" && flt->get<std::string>() != "nearest")) {
        ctx.add_error(join_ptr(i_ptr, "filter"), "INVALID_INLINE_TEXTURES",
                      "Invalid texture 'filter'.", "Use 'linear' or 'nearest'.");
      }
    }
    if (const json* addr = find_field(item, "address"); addr != nullptr && !addr->is_null()) {
      if (!addr->is_string() ||
          (addr->get<std::string>() != "clamp_to_edge" && addr->get<std::string>() != "repeat" &&
           addr->get<std::string>() != "mirrored_repeat")) {
        ctx.add_error(join_ptr(i_ptr, "address"), "INVALID_INLINE_TEXTURES",
                      "Invalid texture 'address'.",
                      "Use 'clamp_to_edge', 'repeat', or 'mirrored_repeat'.");
      }
    }
  }
}

void validate_inline_uniform_map(const json& umap, const std::string& umap_ptr,
                                 ValidatorContext& ctx) {
  if (!umap.is_object()) {
    ctx.add_error(umap_ptr, "INVALID_UNIFORM_MAP", "uniform_map must be a JSON object.",
                  "Map GLSL uniform names to parameter names (or null).");
    return;
  }
  for (auto it = umap.begin(); it != umap.end(); ++it) {
    if (it.key().empty() || (!it.value().is_string() && !it.value().is_null())) {
      ctx.add_error(join_ptr(umap_ptr, it.key()), "INVALID_UNIFORM_MAP",
                    "uniform_map entry must have a non-empty key and string or null value.",
                    "Map uniform name to parameter name string or null.");
    }
  }
}

void validate_inline_effect_asset(const json& val, const std::string& id,
                                  const std::string& entry_ptr, ValidatorContext& ctx) {
  static constexpr std::array<std::string_view, 15> kInlineFxFields = {
      "kind",         "effect_kind",   "view_box", "bounds_padding", "outputs",
      "params",       "glsl",          "entry_point", "entry_shader", "shaders",
      "lua",          "lua_function",  "svgs",     "textures",       "uniform_map",
  };
  validate_known_fields(
      val, entry_ptr, kInlineFxFields, ctx,
      "Allowed inline_effect fields: kind, effect_kind, view_box, bounds_padding, outputs, params, "
      "glsl, entry_point, entry_shader, shaders, lua, lua_function, svgs, textures, uniform_map.",
      [](std::string_view key) -> std::string {
        if (key == "path") {
          return "Inline effects do not take an external 'path'; use \"kind\": \"media\" for "
                 "external .yafx files.";
        }
        return {};
      });

  ValidatorContext::InlineEffectMeta meta;
  if (const json* ek = find_field(val, "effect_kind"); ek != nullptr && !ek->is_null()) {
    if (!ek->is_string()) {
      ctx.add_error(join_ptr(entry_ptr, "effect_kind"), "INVALID_INLINE_EFFECT_KIND",
                    "effect_kind must be a string.",
                    "Use \"generator\", \"filter\", or \"transition\".");
    } else if (const std::string eks = ek->get<std::string>(); eks == "generator") {
      meta.effect_kind = DraftInlineEffectKind::generator;
    } else if (eks == "filter") {
      meta.effect_kind = DraftInlineEffectKind::filter;
    } else if (eks == "transition") {
      meta.effect_kind = DraftInlineEffectKind::transition;
    } else {
      ctx.add_error(join_ptr(entry_ptr, "effect_kind"), "INVALID_INLINE_EFFECT_KIND",
                    "Unknown inline_effect effect_kind '" + eks + "'.",
                    "Use \"generator\", \"filter\", or \"transition\".");
    }
  }

  if (const json* vb = find_field(val, "view_box"); vb != nullptr && !vb->is_null()) {
    validate_view_box_json(*vb, join_ptr(entry_ptr, "view_box"), ctx);
  }

  if (const json* bp = find_field(val, "bounds_padding"); bp != nullptr && !bp->is_null()) {
    const std::string bp_ptr = join_ptr(entry_ptr, "bounds_padding");
    auto valid_pad = [](const json& v) {
      return v.is_number() && std::isfinite(v.get<double>()) && v.get<double>() >= 0.0 &&
             v.get<double>() <= 2048.0;
    };
    if (bp->is_number()) {
      if (!valid_pad(*bp)) {
        ctx.add_error(bp_ptr, "INVALID_BOUNDS_PADDING",
                      "bounds_padding must be in [0.0, 2048.0].",
                      "Use a non-negative padding <= 2048.0.");
      }
    } else if (bp->is_array()) {
      if (bp->size() != 4U || !valid_pad((*bp)[0]) || !valid_pad((*bp)[1]) ||
          !valid_pad((*bp)[2]) || !valid_pad((*bp)[3])) {
        ctx.add_error(bp_ptr, "INVALID_BOUNDS_PADDING",
                      "bounds_padding array must be [top, right, bottom, left] in [0.0, 2048.0].",
                      "Provide 4 numbers in [0.0, 2048.0].");
      }
    } else if (bp->is_object()) {
      static constexpr std::array<std::string_view, 4> kPadFields = {
          "top", "right", "bottom", "left",
      };
      validate_known_fields(*bp, bp_ptr, kPadFields, ctx,
                            "Allowed bounds_padding fields: top, right, bottom, left.");
      for (const char* k : {"top", "right", "bottom", "left"}) {
        if (const json* sf = find_field(*bp, k);
            sf != nullptr && !sf->is_null() && !valid_pad(*sf)) {
          ctx.add_error(join_ptr(bp_ptr, k), "INVALID_BOUNDS_PADDING",
                        "bounds_padding side must be in [0.0, 2048.0].",
                        "Use a non-negative number <= 2048.0.");
        }
      }
    } else {
      ctx.add_error(bp_ptr, "INVALID_BOUNDS_PADDING",
                    "bounds_padding must be a number, 4-element array, or {top,right,bottom,left}.",
                    "Use a number or [top, right, bottom, left].");
    }
  }

  if (const json* outs = find_field(val, "outputs"); outs != nullptr && !outs->is_null()) {
    const std::string outs_ptr = join_ptr(entry_ptr, "outputs");
    if (!outs->is_array() || outs->empty() || outs->size() > 8U) {
      ctx.add_error(outs_ptr, "INVALID_EFFECT_OUTPUTS",
                    "inline_effect 'outputs' must be an array of 1..8 port names.",
                    "Example: \"outputs\": [\"final\", \"mask\"].");
    } else {
      std::vector<std::string> parsed_outs;
      std::unordered_set<std::string> seen_ports;
      bool all_ok = true;
      for (std::size_t i = 0; i < outs->size(); ++i) {
        const json& p = (*outs)[i];
        if (!p.is_string()) {
          ctx.add_error(join_index(outs_ptr, i), "INVALID_EFFECT_OUTPUTS",
                        "Output port name must be a string.", "Provide a non-empty port name.");
          all_ok = false;
          continue;
        }
        const std::string pname = p.get<std::string>();
        if (pname.empty() || pname == "input_a" || pname == "input_b" ||
            pname.starts_with("rt_") || pname.starts_with("builtin:")) {
          ctx.add_error(join_index(outs_ptr, i), "INVALID_EFFECT_OUTPUTS",
                        "Reserved or empty output port name '" + pname + "'.",
                        "Port names must not be empty, 'input_a', 'input_b', or start with 'rt_' / 'builtin:'.");
          all_ok = false;
          continue;
        }
        if (!seen_ports.insert(pname).second) {
          ctx.add_error(join_index(outs_ptr, i), "INVALID_EFFECT_OUTPUTS",
                        "Duplicate output port name '" + pname + "'.",
                        "Each output port in 'outputs' must be unique.");
          all_ok = false;
          continue;
        }
        parsed_outs.push_back(pname);
      }
      if (all_ok && !parsed_outs.empty()) {
        meta.outputs = std::move(parsed_outs);
      }
    }
  }

  if (const json* parr = find_field(val, "params"); parr != nullptr && !parr->is_null()) {
    const std::string p_ptr = join_ptr(entry_ptr, "params");
    if (!parr->is_array()) {
      ctx.add_error(p_ptr, "INVALID_INLINE_PARAM", "inline_effect 'params' must be an array.",
                    "Provide an array of {name, type, default} parameter declarations.");
    } else {
      for (std::size_t i = 0; i < parr->size(); ++i) {
        const json& pitem = (*parr)[i];
        const std::string item_ptr = join_index(p_ptr, i);
        if (!pitem.is_object()) {
          ctx.add_error(item_ptr, "INVALID_INLINE_PARAM",
                        "Inline param declaration must be an object.",
                        "Provide {\"name\": ..., \"type\": ..., \"default\": ...}.");
          continue;
        }
        static constexpr std::array<std::string_view, 6> kParamDeclFields = {
            "name", "type", "default", "min", "max", "animatable",
        };
        validate_known_fields(pitem, item_ptr, kParamDeclFields, ctx,
                              "Allowed param declaration fields: name, type, default, min, max, "
                              "animatable.");
        const json* nf = find_field(pitem, "name");
        const json* tf = find_field(pitem, "type");
        const json* df = find_field(pitem, "default");
        if (nf == nullptr || !nf->is_string() || nf->get<std::string>().empty()) {
          ctx.add_error(join_ptr(item_ptr, "name"), "INVALID_INLINE_PARAM",
                        "Param 'name' must be a non-empty string.", "Provide a parameter name.");
          continue;
        }
        const std::string pname = nf->get<std::string>();
        if (meta.params.find(pname) != meta.params.end()) {
          ctx.add_error(join_ptr(item_ptr, "name"), "DUPLICATE_EFFECT_PARAM",
                        "Duplicate inline_effect param name '" + pname + "'.",
                        "Declare each parameter name once.");
          continue;
        }
        if (tf == nullptr || !tf->is_string()) {
          ctx.add_error(join_ptr(item_ptr, "type"), "INVALID_ANIM_VALUE_TYPE",
                        "Param 'type' must be a string.",
                        "Use f64, i64, bignumber, bool, vec2, vec3, vec4, rgba, string, or json.");
          continue;
        }
        const std::string tstr = tf->get<std::string>();
        ValidatorContext::InlineParamMeta pmeta;
        if (tstr == "json") {
          pmeta.type = core::AnimValueType::string;
          pmeta.is_json = true;
          pmeta.animatable = false;
          if (df == nullptr) {
            ctx.add_error(join_ptr(item_ptr, "default"), "INVALID_INLINE_PARAM",
                          "Param '" + pname + "' of type 'json' must declare a 'default' value.",
                          "Add \"default\": [] or \"default\": {}.");
          }
          if (const json* af = find_field(pitem, "animatable");
              af != nullptr && !af->is_null()) {
            if (!af->is_boolean()) {
              ctx.add_error(join_ptr(item_ptr, "animatable"), "INVALID_BOOLEAN_FIELD",
                            "Param 'animatable' must be a boolean.", "Set false or omit.");
            } else if (af->get<bool>()) {
              ctx.add_error(join_ptr(item_ptr, "animatable"), "NON_ANIMATABLE_JSON_PARAM",
                            "Structured 'json' parameter '" + pname + "' cannot be animatable.",
                            "Set \"animatable\": false or omit it.");
            }
          }
        } else {
          const auto parsed_t = core::parse_anim_value_type(tstr);
          if (!parsed_t.has_value()) {
            ctx.add_error(join_ptr(item_ptr, "type"), "INVALID_ANIM_VALUE_TYPE",
                          "Unknown inline_effect param type '" + tstr + "'.",
                          "Use f64, i64, bignumber, bool, vec2, vec3, vec4, rgba, string, or json.");
            continue;
          }
          pmeta.type = *parsed_t;
          if (df == nullptr) {
            ctx.add_error(join_ptr(item_ptr, "default"), "INVALID_INLINE_PARAM",
                          "Param '" + pname + "' must declare a 'default' value.",
                          "Add a default value matching type '" + tstr + "'.");
          } else {
            validate_scalar_for_declared_type(*df, *parsed_t, join_ptr(item_ptr, "default"), ctx);
          }
          std::optional<double> min_v;
          std::optional<double> max_v;
          if (const json* mn = find_field(pitem, "min"); mn != nullptr && !mn->is_null()) {
            if (!mn->is_number() || !std::isfinite(mn->get<double>())) {
              ctx.add_error(join_ptr(item_ptr, "min"), "INVALID_INLINE_PARAM",
                            "Param 'min' must be a finite number.", "Provide a finite number.");
            } else {
              min_v = mn->get<double>();
            }
          }
          if (const json* mx = find_field(pitem, "max"); mx != nullptr && !mx->is_null()) {
            if (!mx->is_number() || !std::isfinite(mx->get<double>())) {
              ctx.add_error(join_ptr(item_ptr, "max"), "INVALID_INLINE_PARAM",
                            "Param 'max' must be a finite number.", "Provide a finite number.");
            } else {
              max_v = mx->get<double>();
            }
          }
          if (min_v.has_value() && max_v.has_value() && *min_v > *max_v) {
            ctx.add_error(join_ptr(item_ptr, "max"), "INVALID_INLINE_PARAM",
                          "Param 'max' must be >= 'min'.", "Ensure min <= max.");
          }
          if (const json* af = find_field(pitem, "animatable");
              af != nullptr && !af->is_null()) {
            if (!af->is_boolean()) {
              ctx.add_error(join_ptr(item_ptr, "animatable"), "INVALID_BOOLEAN_FIELD",
                            "Param 'animatable' must be a boolean.", "Set true or false.");
            } else {
              pmeta.animatable = af->get<bool>();
            }
          }
        }
        meta.params.emplace(pname, pmeta);
      }
    }
  }

  bool has_glsl = false;
  if (const json* gf = find_field(val, "glsl"); gf != nullptr && !gf->is_null()) {
    if (!gf->is_string()) {
      ctx.add_error(join_ptr(entry_ptr, "glsl"), "INVALID_INLINE_SHADER",
                    "inline_effect 'glsl' must be a string.", "Provide GLSL source code string.");
    } else {
      has_glsl = !gf->get<std::string>().empty();
    }
  }

  for (const char* skey : {"entry_point", "lua_function"}) {
    if (const json* sf = find_field(val, skey); sf != nullptr && !sf->is_null()) {
      if (!sf->is_string() || sf->get<std::string>().empty()) {
        ctx.add_error(join_ptr(entry_ptr, skey), "INVALID_INLINE_SHADER",
                      std::string("inline_effect '") + skey + "' must be a non-empty string.",
                      "Provide a valid function identifier.");
      }
    }
  }

  std::unordered_set<std::string> declared_shaders;
  if (const json* sh_obj = find_field(val, "shaders"); sh_obj != nullptr && !sh_obj->is_null()) {
    const std::string sh_ptr = join_ptr(entry_ptr, "shaders");
    if (!sh_obj->is_object()) {
      ctx.add_error(sh_ptr, "INVALID_INLINE_SHADER",
                    "inline_effect 'shaders' must be an object.",
                    "Map shader pass names to GLSL source strings or shader objects.");
    } else {
      for (auto it = sh_obj->begin(); it != sh_obj->end(); ++it) {
        const std::string s_ptr = join_ptr(sh_ptr, it.key());
        if (it.key().empty()) {
          ctx.add_error(s_ptr, "INVALID_INLINE_SHADER", "Shader name must not be empty.",
                        "Use a non-empty shader pass name.");
          continue;
        }
        declared_shaders.insert(it.key());
        if (it.value().is_string()) {
          if (it.value().get<std::string>().empty()) {
            ctx.add_error(s_ptr, "INVALID_INLINE_SHADER",
                          "Shader '" + it.key() + "' GLSL source must not be empty.",
                          "Provide non-empty GLSL source.");
          }
        } else if (it.value().is_object()) {
          static constexpr std::array<std::string_view, 4> kShaderObjFields = {
              "glsl", "entry_point", "textures", "uniform_map",
          };
          validate_known_fields(it.value(), s_ptr, kShaderObjFields, ctx,
                                "Allowed shader object fields: glsl, entry_point, textures, "
                                "uniform_map.");
          const json* sg = find_field(it.value(), "glsl");
          if (sg == nullptr || !sg->is_string() || sg->get<std::string>().empty()) {
            ctx.add_error(join_ptr(s_ptr, "glsl"), "INVALID_INLINE_SHADER",
                          "Shader '" + it.key() + "' must provide non-empty string 'glsl'.",
                          "Provide GLSL source code.");
          }
          if (const json* sep = find_field(it.value(), "entry_point");
              sep != nullptr && !sep->is_null() &&
              (!sep->is_string() || sep->get<std::string>().empty())) {
            ctx.add_error(join_ptr(s_ptr, "entry_point"), "INVALID_INLINE_SHADER",
                          "Shader 'entry_point' must be a non-empty string.",
                          "Set entry_point (default \"frag_main\").");
          }
          if (const json* stex = find_field(it.value(), "textures");
              stex != nullptr && !stex->is_null()) {
            validate_inline_textures(*stex, join_ptr(s_ptr, "textures"), ctx);
          }
          if (const json* sumap = find_field(it.value(), "uniform_map");
              sumap != nullptr && !sumap->is_null()) {
            validate_inline_uniform_map(*sumap, join_ptr(s_ptr, "uniform_map"), ctx);
          }
        } else {
          ctx.add_error(s_ptr, "INVALID_INLINE_SHADER",
                        "Shader entry must be a GLSL string or object.",
                        "Provide a GLSL string or {\"glsl\": \"...\"}.");
        }
      }
    }
  }

  if (const json* es = find_field(val, "entry_shader"); es != nullptr && !es->is_null()) {
    if (!es->is_string()) {
      ctx.add_error(join_ptr(entry_ptr, "entry_shader"), "INVALID_INLINE_SHADER",
                    "inline_effect 'entry_shader' must be a string.",
                    "Reference a key in 'shaders'.");
    } else if (!es->get<std::string>().empty() &&
               declared_shaders.count(es->get<std::string>()) == 0U) {
      ctx.add_error(join_ptr(entry_ptr, "entry_shader"), "DANGLING_ENTRY_SHADER",
                    "entry_shader '" + es->get<std::string>() + "' not found in 'shaders'.",
                    "Declare '" + es->get<std::string>() + "' under 'shaders'.");
    }
  }

  bool has_lua = false;
  if (const json* lf = find_field(val, "lua"); lf != nullptr && !lf->is_null()) {
    if (!lf->is_string()) {
      ctx.add_error(join_ptr(entry_ptr, "lua"), "INVALID_INLINE_LUA",
                    "inline_effect 'lua' must be a string.", "Provide Lua 5.4 script source.");
    } else {
      has_lua = !lf->get<std::string>().empty();
    }
  }

  if (const json* svgs = find_field(val, "svgs"); svgs != nullptr && !svgs->is_null()) {
    const std::string svgs_ptr = join_ptr(entry_ptr, "svgs");
    if (!svgs->is_object()) {
      ctx.add_error(svgs_ptr, "INVALID_INLINE_SVG", "inline_effect 'svgs' must be an object.",
                    "Map SVG names to SVG XML strings.");
    } else {
      for (auto it = svgs->begin(); it != svgs->end(); ++it) {
        const std::string item_ptr = join_ptr(svgs_ptr, it.key());
        if (it.key().empty() || !it.value().is_string() || it.value().get<std::string>().empty() ||
            !validate_strict_utf8(it.value().get<std::string>()) ||
            !contains_svg_root_tag(it.value().get<std::string>())) {
          ctx.add_error(item_ptr, "INVALID_INLINE_SVG",
                        "svgs['" + it.key() + "'] must be a non-empty valid UTF-8 <svg> XML string.",
                        "Provide valid <svg ...>...</svg> markup.");
        }
      }
    }
  }

  if (const json* tex = find_field(val, "textures"); tex != nullptr && !tex->is_null()) {
    validate_inline_textures(*tex, join_ptr(entry_ptr, "textures"), ctx);
  }
  if (const json* umap = find_field(val, "uniform_map"); umap != nullptr && !umap->is_null()) {
    validate_inline_uniform_map(*umap, join_ptr(entry_ptr, "uniform_map"), ctx);
  }

  if (!has_glsl && declared_shaders.empty() && !has_lua) {
    ctx.add_error(entry_ptr, "EMPTY_INLINE_EFFECT",
                  "inline_effect '" + id + "' must specify at least one of 'glsl', 'shaders', or 'lua'.",
                  "Add a 'glsl' shader, 'shaders' map, or 'lua' vector/pass script.");
  }

  ctx.declared_assets.insert(id);
  ctx.asset_kinds[id] = AssetKind::inline_effect;
  ctx.inline_effects[id] = std::move(meta);
}

void validate_vector_asset(const json& val, const std::string& id, const std::string& entry_ptr,
                           ValidatorContext& ctx) {
  static constexpr std::array<std::string_view, 6> kVectorAssetFields = {
      "kind", "path", "svg", "view_box", "idt", "color_override",
  };
  validate_known_fields(val, entry_ptr, kVectorAssetFields, ctx,
                        "Allowed vector asset fields: kind, path, svg, view_box, idt, color_override.");

  const json* pf = find_field(val, "path");
  const json* sf = find_field(val, "svg");
  const bool has_path = (pf != nullptr && !pf->is_null());
  const bool has_svg = (sf != nullptr && !sf->is_null());

  if (has_path && has_svg) {
    ctx.add_error(entry_ptr, "CONFLICTING_ASSET_SOURCE",
                  "Vector asset '" + id + "' cannot specify both 'path' and inline 'svg'.",
                  "Keep either \"path\": \"file.svg\" or \"svg\": \"<svg ...>\", not both.");
  } else if (!has_path && !has_svg) {
    ctx.add_error(entry_ptr, "MISSING_VECTOR_SOURCE",
                  "Vector asset '" + id + "' must specify either 'path' or inline 'svg'.",
                  "Add \"path\": \"vectors/icon.svg\" or \"svg\": \"<svg ...>...</svg>\".");
    return;
  }

  ctx.declared_assets.insert(id);
  ctx.asset_kinds[id] = AssetKind::vector;

  if (has_path) {
    if (!pf->is_string() || pf->get<std::string>().empty()) {
      ctx.add_error(join_ptr(entry_ptr, "path"), "INVALID_ASSET_PATH",
                    "Vector asset 'path' must be a non-empty relative POSIX path.",
                    "Provide a relative POSIX path such as \"vectors/icon.svg\".");
    } else {
      ctx.asset_paths[id] = pf->get<std::string>();
      validate_asset_path(pf->get<std::string>(), join_ptr(entry_ptr, "path"),
                          "ASSET_FILE_NOT_FOUND", ctx);
    }
  }
  if (has_svg) {
    const std::string svg_ptr = join_ptr(entry_ptr, "svg");
    if (!sf->is_string() || sf->get<std::string>().empty() ||
        !validate_strict_utf8(sf->get<std::string>()) ||
        !contains_svg_root_tag(sf->get<std::string>())) {
      ctx.add_error(svg_ptr, "INVALID_INLINE_SVG",
                    "Vector asset 'svg' must be a non-empty valid UTF-8 <svg> XML string.",
                    "Provide valid <svg ...>...</svg> markup.");
    }
  }
  if (const json* vb = find_field(val, "view_box"); vb != nullptr && !vb->is_null()) {
    validate_view_box_json(*vb, join_ptr(entry_ptr, "view_box"), ctx);
  }
  validate_asset_idt_and_color_override(val, entry_ptr, ctx);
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
      validate_asset_path(path_str, entry_ptr, "ASSET_FILE_NOT_FOUND", ctx);
      continue;
    }

    if (!val.is_object()) {
      ctx.add_error(entry_ptr, "INVALID_ASSET_ENTRY",
                    "Asset '" + id + "' must be a string path or an object.",
                    "Use \"media/a.mp4\" or {\"path\": \"media/a.mp4\"}.");
      continue;
    }

    const json* kind_f = find_field(val, "kind");
    const json* svg_f = find_field(val, "svg");
    if (kind_f != nullptr && kind_f->is_string() && kind_f->get<std::string>() == "inline_effect") {
      validate_inline_effect_asset(val, id, entry_ptr, ctx);
      continue;
    }
    if ((kind_f != nullptr && kind_f->is_string() && kind_f->get<std::string>() == "vector") ||
        ((kind_f == nullptr || kind_f->is_null()) && svg_f != nullptr && !svg_f->is_null())) {
      validate_vector_asset(val, id, entry_ptr, ctx);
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
            return "Set \"kind\": \"vector\" (or omit conflicting kind) to declare inline 'svg'.";
          }
          if (key == "effect_kind" || key == "glsl" || key == "lua" || key == "shaders" ||
              key == "outputs") {
            return "Set \"kind\": \"inline_effect\" to declare an inline shader or Lua effect.";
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
    validate_asset_path(path_str, join_ptr(entry_ptr, "path"), "ASSET_FILE_NOT_FOUND", ctx);
    validate_asset_text_fields(val, id, path_str, entry_ptr, ctx);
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
