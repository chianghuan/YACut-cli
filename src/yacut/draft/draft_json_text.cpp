// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/draft/draft_loader_internal.hpp"

#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace yacut::draft::detail {
namespace {

using nlohmann::json;

std::optional<AssetKind> parse_asset_kind(std::string_view name) noexcept {
  if (name == "media") return AssetKind::media;
  if (name == "font") return AssetKind::font;
  if (name == "subtitle") return AssetKind::subtitle;
  return std::nullopt;
}

const char* asset_kind_name(AssetKind kind) noexcept {
  switch (kind) {
    case AssetKind::media: return "media";
    case AssetKind::font: return "font";
    case AssetKind::subtitle: return "subtitle";
  }
  return "media";
}

std::optional<TextAlign> parse_text_align(std::string_view name) noexcept {
  if (name == "left") return TextAlign::left;
  if (name == "center") return TextAlign::center;
  if (name == "right") return TextAlign::right;
  return std::nullopt;
}

const char* text_align_name(TextAlign align) noexcept {
  switch (align) {
    case TextAlign::left: return "left";
    case TextAlign::center: return "center";
    case TextAlign::right: return "right";
  }
  return "center";
}

void read_opt_string(const json& obj, const char* key, std::string& dst,
                     const std::string& default_val, const std::string& label,
                     std::vector<std::string>* warnings) {
  const json* f = find_field(obj, key);
  if (f == nullptr) {
    return;
  }
  if (f->is_null()) {
    dst = default_val;
  } else if (f->is_string()) {
    dst = f->get<std::string>();
  } else {
    push_warning(warnings, label + "." + key + ": must be a string; ignored");
  }
}

void read_opt_bool(const json& obj, const char* key, bool& dst, bool default_val,
                   const std::string& label, std::vector<std::string>* warnings) {
  const json* f = find_field(obj, key);
  if (f == nullptr) {
    return;
  }
  if (f->is_null()) {
    dst = default_val;
  } else if (f->is_boolean()) {
    dst = f->get<bool>();
  } else {
    push_warning(warnings, label + "." + key + ": must be a boolean; ignored");
  }
}

void read_opt_double(const json& obj, const char* key, double& dst, double default_val,
                     bool require_non_negative, bool require_positive, const std::string& label,
                     std::vector<std::string>* warnings) {
  const json* f = find_field(obj, key);
  if (f == nullptr) {
    return;
  }
  if (f->is_null()) {
    dst = default_val;
    return;
  }
  if (!f->is_number()) {
    push_warning(warnings, label + "." + key + ": must be a number; ignored");
    return;
  }
  const double v = f->get<double>();
  if (!std::isfinite(v) || (require_positive && v <= 0.0) || (require_non_negative && v < 0.0)) {
    push_warning(warnings, label + "." + key + ": out of range; ignored");
    return;
  }
  dst = v;
}

}  // namespace

void parse_asset_text_fields(const json& obj, const std::string& asset_id, DraftAsset& out_asset,
                             std::vector<std::string>& warnings) {
  const std::string label = "asset '" + asset_id + "'";
  if (const json* kind_f = find_field(obj, "kind"); kind_f != nullptr && !kind_f->is_null()) {
    if (kind_f->is_string()) {
      if (const auto parsed = parse_asset_kind(kind_f->get<std::string>()); parsed.has_value()) {
        out_asset.kind = *parsed;
      } else {
        warnings.push_back(label + ".kind: unknown asset kind; using media");
      }
    } else {
      warnings.push_back(label + ".kind: must be a string; using media");
    }
  }
  read_opt_string(obj, "font_family", out_asset.font_family, {}, label, &warnings);
  read_opt_string(obj, "language", out_asset.language, {}, label, &warnings);
}

void serialize_asset_text_fields(const DraftAsset& asset, json& out_entry) {
  if (asset.kind != AssetKind::media) {
    out_entry["kind"] = asset_kind_name(asset.kind);
  }
  if (!asset.font_family.empty()) {
    out_entry["font_family"] = asset.font_family;
  }
  if (!asset.language.empty()) {
    out_entry["language"] = asset.language;
  }
}

void parse_subtitle_track_fields(const json& track_obj, const std::string& track_id,
                                 DraftTrack& out_track, std::vector<std::string>& warnings) {
  if (out_track.kind != TrackKind::subtitle) {
    return;
  }
  const std::string label = "track '" + track_id + "'";
  read_opt_string(track_obj, "language", out_track.language, {}, label, &warnings);
  read_opt_string(track_obj, "asset", out_track.asset_id, {}, label, &warnings);
}

void serialize_subtitle_track_fields(const DraftTrack& track, json& out_track_obj) {
  if (track.kind != TrackKind::subtitle) {
    return;
  }
  if (!track.language.empty()) {
    out_track_obj["language"] = track.language;
  }
  if (!track.asset_id.empty()) {
    out_track_obj["asset"] = track.asset_id;
  }
}

void parse_text_clip_fields(const json& clip_obj, const std::string& label, DraftClip& out_clip,
                            std::vector<std::string>& warnings) {
  if (out_clip.kind != ClipKind::text) {
    return;
  }
  read_opt_string(clip_obj, "text", out_clip.text, {}, label, &warnings);
  read_opt_string(clip_obj, "font_asset", out_clip.font_asset_id, {}, label, &warnings);
  read_opt_string(clip_obj, "font_family", out_clip.font_family, {}, label, &warnings);
}

void serialize_text_clip_fields(const DraftClip& clip, json& out_clip_obj) {
  if (clip.kind != ClipKind::text) {
    return;
  }
  if (!clip.text.empty()) {
    out_clip_obj["text"] = clip.text;
  }
  if (!clip.font_asset_id.empty()) {
    out_clip_obj["font_asset"] = clip.font_asset_id;
  }
  if (!clip.font_family.empty()) {
    out_clip_obj["font_family"] = clip.font_family;
  }
}

void apply_text_style_params_obj(const json& field, const std::string& label, TextStyleParams& dst,
                                 std::vector<std::string>* warnings) {
  const std::string ts_label = label + ".text_style";
  if (field.is_null()) {
    dst = TextStyleParams{};
    return;
  }
  if (!field.is_object()) {
    push_warning(warnings, ts_label + ": must be an object; ignored");
    return;
  }

  const TextStyleParams def{};
  read_opt_string(field, "text", dst.text, def.text, ts_label, warnings);
  read_opt_string(field, "font_asset", dst.font_asset_id, def.font_asset_id, ts_label, warnings);
  read_opt_string(field, "font_family", dst.font_family, def.font_family, ts_label, warnings);

  if (const json* fs = find_field(field, "font_size"); fs != nullptr) {
    if (auto parsed = parse_anim_double(*fs, def.font_size.constant, /*clamp_non_negative=*/true,
                                        ts_label + ".font_size", warnings);
        parsed.has_value()) {
      dst.font_size = std::move(*parsed);
    }
  }
  if (const json* fw = find_field(field, "font_weight"); fw != nullptr) {
    if (fw->is_null()) {
      dst.font_weight = def.font_weight;
    } else if (const auto w = read_int(field, "font_weight"); w && *w >= 100 && *w <= 900) {
      dst.font_weight = static_cast<std::uint16_t>(*w);
    } else {
      push_warning(warnings, ts_label + ".font_weight: must be an integer in [100, 900]; ignored");
    }
  }
  read_opt_bool(field, "italic", dst.italic, def.italic, ts_label, warnings);
  read_opt_bool(field, "underline", dst.underline, def.underline, ts_label, warnings);
  read_opt_double(field, "line_height", dst.line_height, def.line_height, false, true, ts_label,
                  warnings);
  read_opt_double(field, "letter_spacing", dst.letter_spacing, def.letter_spacing, false, false,
                  ts_label, warnings);

  if (const json* al = find_field(field, "align"); al != nullptr) {
    if (al->is_null()) {
      dst.align = def.align;
    } else if (al->is_string()) {
      if (const auto parsed = parse_text_align(al->get<std::string>()); parsed.has_value()) {
        dst.align = *parsed;
      } else {
        push_warning(warnings, ts_label + ".align: unknown alignment; ignored");
      }
    } else {
      push_warning(warnings, ts_label + ".align: must be a string; ignored");
    }
  }

  read_opt_string(field, "color", dst.color, def.color, ts_label, warnings);
  read_opt_string(field, "stroke_color", dst.stroke_color, def.stroke_color, ts_label, warnings);
  read_opt_double(field, "stroke_width", dst.stroke_width, def.stroke_width, true, false, ts_label,
                  warnings);
  read_opt_string(field, "shadow_color", dst.shadow_color, def.shadow_color, ts_label, warnings);
  read_opt_double(field, "shadow_offset_x", dst.shadow_offset_x, def.shadow_offset_x, false, false,
                  ts_label, warnings);
  read_opt_double(field, "shadow_offset_y", dst.shadow_offset_y, def.shadow_offset_y, false, false,
                  ts_label, warnings);
  read_opt_double(field, "shadow_blur", dst.shadow_blur, def.shadow_blur, true, false, ts_label,
                  warnings);
  read_opt_string(field, "background_color", dst.background_color, def.background_color, ts_label,
                  warnings);
  read_opt_double(field, "background_radius", dst.background_radius, def.background_radius, true,
                  false, ts_label, warnings);
  read_opt_double(field, "background_padding", dst.background_padding, def.background_padding, true,
                  false, ts_label, warnings);
  read_opt_double(field, "reference_white_nits", dst.reference_white_nits, def.reference_white_nits,
                  false, true, ts_label, warnings);
}

void serialize_text_style_params(const TextStyleParams& style, json& out_entry) {
  const TextStyleParams def{};
  json ts = json::object();
  if (style.text != def.text) ts["text"] = style.text;
  if (style.font_asset_id != def.font_asset_id) ts["font_asset"] = style.font_asset_id;
  if (style.font_family != def.font_family) ts["font_family"] = style.font_family;
  if (style.font_size != def.font_size) ts["font_size"] = serialize_anim_double(style.font_size);
  if (style.font_weight != def.font_weight) ts["font_weight"] = style.font_weight;
  if (style.italic != def.italic) ts["italic"] = style.italic;
  if (style.underline != def.underline) ts["underline"] = style.underline;
  if (style.line_height != def.line_height) ts["line_height"] = style.line_height;
  if (style.letter_spacing != def.letter_spacing) ts["letter_spacing"] = style.letter_spacing;
  if (style.align != def.align) ts["align"] = text_align_name(style.align);
  if (style.color != def.color) ts["color"] = style.color;
  if (style.stroke_color != def.stroke_color) ts["stroke_color"] = style.stroke_color;
  if (style.stroke_width != def.stroke_width) ts["stroke_width"] = style.stroke_width;
  if (style.shadow_color != def.shadow_color) ts["shadow_color"] = style.shadow_color;
  if (style.shadow_offset_x != def.shadow_offset_x) ts["shadow_offset_x"] = style.shadow_offset_x;
  if (style.shadow_offset_y != def.shadow_offset_y) ts["shadow_offset_y"] = style.shadow_offset_y;
  if (style.shadow_blur != def.shadow_blur) ts["shadow_blur"] = style.shadow_blur;
  if (style.background_color != def.background_color) ts["background_color"] = style.background_color;
  if (style.background_radius != def.background_radius) ts["background_radius"] = style.background_radius;
  if (style.background_padding != def.background_padding) ts["background_padding"] = style.background_padding;
  if (style.reference_white_nits != def.reference_white_nits) ts["reference_white_nits"] = style.reference_white_nits;
  if (!ts.empty()) out_entry["text_style"] = std::move(ts);
}

}  // namespace yacut::draft::detail
