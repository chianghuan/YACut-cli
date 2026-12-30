// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/draft/draft_loader_internal.hpp"

#include <array>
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

constexpr std::array<std::pair<std::string_view, AssetKind>, 5> kAssetKinds = {{
    {"media", AssetKind::media},
    {"font", AssetKind::font},
    {"subtitle", AssetKind::subtitle},
    {"vector", AssetKind::vector},
    {"inline_effect", AssetKind::inline_effect},
}};

constexpr std::array<std::pair<std::string_view, TextAlign>, 3> kTextAligns = {{
    {"left", TextAlign::left},
    {"center", TextAlign::center},
    {"right", TextAlign::right},
}};

constexpr std::array<std::pair<std::string_view, TextWrapMode>, 3> kTextWrapModes = {{
    {"auto_wrap", TextWrapMode::auto_wrap},
    {"no_wrap", TextWrapMode::no_wrap},
    {"balanced", TextWrapMode::balanced},
}};

constexpr std::array<std::pair<std::string_view, TextOverflow>, 3> kTextOverflows = {{
    {"visible", TextOverflow::visible},
    {"clip", TextOverflow::clip},
    {"shrink_to_fit", TextOverflow::shrink_to_fit},
}};

constexpr std::array<std::pair<std::string_view, TextDirection>, 3> kTextDirections = {{
    {"auto", TextDirection::auto_dir},
    {"ltr", TextDirection::ltr},
    {"rtl", TextDirection::rtl},
}};

constexpr std::array<std::pair<std::string_view, TextWritingMode>, 2> kTextWritingModes = {{
    {"horizontal_tb", TextWritingMode::horizontal_tb},
    {"vertical_rl", TextWritingMode::vertical_rl},
}};

constexpr std::array<std::pair<std::string_view, TextBackgroundMode>, 2> kTextBgModes = {{
    {"block", TextBackgroundMode::block},
    {"per_line", TextBackgroundMode::per_line},
}};

template <typename StyleT>
void apply_common_text_style_fields(const json& field, const std::string& ts_label, StyleT& dst,
                                    std::vector<std::string>* warnings) {
  const TextStyleParams def{};
  read_string_slot(field, "text", dst.text, def.text, ts_label, warnings);
  read_font_asset_slot(field, dst.font_asset_id, def.font_asset_id, ts_label, warnings);
  read_string_slot(field, "font_family", dst.font_family, def.font_family, ts_label, warnings);

  if (const json* fs = find_field(field, "font_size"); fs != nullptr) {
    if (fs->is_null()) {
      reset_slot(dst.font_size, def.font_size);
    } else if (auto parsed = parse_anim_double(*fs, def.font_size.constant,
                                               /*clamp_non_negative=*/true,
                                               ts_label + ".font_size", warnings);
               parsed.has_value()) {
      set_slot(dst.font_size, std::move(*parsed));
    }
  }
  if (const json* fw = find_field(field, "font_weight"); fw != nullptr) {
    if (fw->is_null()) {
      reset_slot(dst.font_weight, def.font_weight);
    } else if (const auto w = read_int(field, "font_weight"); w && *w >= 100 && *w <= 900) {
      set_slot(dst.font_weight, static_cast<std::uint16_t>(*w));
    } else {
      push_warning(warnings, ts_label + ".font_weight: must be an integer in [100, 900]; ignored");
    }
  }
  read_bool_slot(field, "italic", dst.italic, def.italic, ts_label, warnings);
  read_bool_slot(field, "underline", dst.underline, def.underline, ts_label, warnings);
  read_bool_slot(field, "strikethrough", dst.strikethrough, def.strikethrough, ts_label, warnings);
  read_double_slot(field, "line_height", dst.line_height, def.line_height, false, true, ts_label, warnings);
  read_double_slot(field, "letter_spacing", dst.letter_spacing, def.letter_spacing, false, false, ts_label, warnings);
  read_enum_slot(field, "align", dst.align, def.align, kTextAligns, ts_label, warnings);
  read_enum_slot(field, "wrap_mode", dst.wrap_mode, def.wrap_mode, kTextWrapModes, ts_label, warnings);
  read_u32_slot(field, "max_lines", dst.max_lines, def.max_lines, ts_label, warnings);
  read_enum_slot(field, "overflow", dst.overflow, def.overflow, kTextOverflows, ts_label, warnings);
  read_double_slot(field, "min_font_size", dst.min_font_size, def.min_font_size, false, true, ts_label, warnings);
  read_enum_slot(field, "direction", dst.direction, def.direction, kTextDirections, ts_label, warnings);
  read_enum_slot(field, "writing_mode", dst.writing_mode, def.writing_mode, kTextWritingModes, ts_label, warnings);
  read_double_slot(field, "box_width", dst.box_width, def.box_width, true, false, ts_label, warnings, 1.0);
  read_double_slot(field, "box_height", dst.box_height, def.box_height, true, false, ts_label, warnings, 1.0);
  read_string_slot(field, "color", dst.color, def.color, ts_label, warnings);
  read_string_slot(field, "stroke_color", dst.stroke_color, def.stroke_color, ts_label, warnings);
  read_double_slot(field, "stroke_width", dst.stroke_width, def.stroke_width, true, false, ts_label, warnings);
  read_string_slot(field, "shadow_color", dst.shadow_color, def.shadow_color, ts_label, warnings);
  read_double_slot(field, "shadow_offset_x", dst.shadow_offset_x, def.shadow_offset_x, false, false, ts_label, warnings);
  read_double_slot(field, "shadow_offset_y", dst.shadow_offset_y, def.shadow_offset_y, false, false, ts_label, warnings);
  read_double_slot(field, "shadow_blur", dst.shadow_blur, def.shadow_blur, true, false, ts_label, warnings);
  read_string_slot(field, "background_color", dst.background_color, def.background_color, ts_label, warnings);
  read_double_slot(field, "background_radius", dst.background_radius, def.background_radius, true, false, ts_label, warnings);
  if (const json* bp = find_field(field, "background_padding"); bp != nullptr) {
    if (bp->is_null()) {
      reset_slot(dst.background_padding_x, def.background_padding_x);
      reset_slot(dst.background_padding_y, def.background_padding_y);
    } else if (bp->is_number() && std::isfinite(bp->get<double>()) && bp->get<double>() >= 0.0) {
      const double v = bp->get<double>();
      set_slot(dst.background_padding_x, v);
      set_slot(dst.background_padding_y, v);
    } else {
      push_warning(warnings, ts_label + ".background_padding: must be a non-negative number; ignored");
    }
  }
  read_double_slot(field, "background_padding_x", dst.background_padding_x, def.background_padding_x, true, false, ts_label, warnings);
  read_double_slot(field, "background_padding_y", dst.background_padding_y, def.background_padding_y, true, false, ts_label, warnings);
  read_enum_slot(field, "background_mode", dst.background_mode, def.background_mode, kTextBgModes, ts_label, warnings);
  read_double_slot(field, "reference_white_nits", dst.reference_white_nits, def.reference_white_nits, false, true, ts_label, warnings);
  parse_animators_array(field, ts_label, dst.animators, warnings);
}

void emit_font_size(json& ts, const core::AnimTrack<double>& val, const core::AnimTrack<double>& def) {
  if (val != def) ts["font_size"] = serialize_anim_double(val);
}
void emit_font_size(json& ts, const std::optional<core::AnimTrack<double>>& val,
                    const core::AnimTrack<double>&) {
  if (val.has_value()) ts["font_size"] = serialize_anim_double(*val);
}

template <typename StyleT>
void serialize_common_text_style_fields(const StyleT& style, json& ts) {
  const TextStyleParams def{};
  emit_slot(ts, "text", style.text, def.text);
  emit_slot(ts, "font_asset", style.font_asset_id, def.font_asset_id);
  emit_slot(ts, "font_family", style.font_family, def.font_family);
  emit_font_size(ts, style.font_size, def.font_size);
  emit_slot(ts, "font_weight", style.font_weight, def.font_weight);
  emit_slot(ts, "italic", style.italic, def.italic);
  emit_slot(ts, "underline", style.underline, def.underline);
  emit_slot(ts, "strikethrough", style.strikethrough, def.strikethrough);
  emit_slot(ts, "line_height", style.line_height, def.line_height);
  emit_slot(ts, "letter_spacing", style.letter_spacing, def.letter_spacing);
  emit_enum_slot(ts, "align", style.align, def.align, kTextAligns, "center");
  emit_enum_slot(ts, "wrap_mode", style.wrap_mode, def.wrap_mode, kTextWrapModes, "auto_wrap");
  emit_slot(ts, "max_lines", style.max_lines, def.max_lines);
  emit_enum_slot(ts, "overflow", style.overflow, def.overflow, kTextOverflows, "visible");
  emit_slot(ts, "min_font_size", style.min_font_size, def.min_font_size);
  emit_enum_slot(ts, "direction", style.direction, def.direction, kTextDirections, "auto");
  emit_enum_slot(ts, "writing_mode", style.writing_mode, def.writing_mode, kTextWritingModes, "horizontal_tb");
  emit_slot(ts, "box_width", style.box_width, def.box_width);
  emit_slot(ts, "box_height", style.box_height, def.box_height);
  emit_slot(ts, "color", style.color, def.color);
  emit_slot(ts, "stroke_color", style.stroke_color, def.stroke_color);
  emit_slot(ts, "stroke_width", style.stroke_width, def.stroke_width);
  emit_slot(ts, "shadow_color", style.shadow_color, def.shadow_color);
  emit_slot(ts, "shadow_offset_x", style.shadow_offset_x, def.shadow_offset_x);
  emit_slot(ts, "shadow_offset_y", style.shadow_offset_y, def.shadow_offset_y);
  emit_slot(ts, "shadow_blur", style.shadow_blur, def.shadow_blur);
  emit_slot(ts, "background_color", style.background_color, def.background_color);
  emit_slot(ts, "background_radius", style.background_radius, def.background_radius);
  emit_slot(ts, "background_padding_x", style.background_padding_x, def.background_padding_x);
  emit_slot(ts, "background_padding_y", style.background_padding_y, def.background_padding_y);
  emit_enum_slot(ts, "background_mode", style.background_mode, def.background_mode, kTextBgModes, "block");
  emit_slot(ts, "reference_white_nits", style.reference_white_nits, def.reference_white_nits);
  if (!style.animators.empty()) ts["animators"] = serialize_animators_array(style.animators);
}

}  // namespace

void parse_asset_text_fields(const json& obj, const std::string& asset_id, DraftAsset& out_asset,
                             std::vector<std::string>& warnings) {
  const std::string label = "asset '" + asset_id + "'";
  read_enum_slot(obj, "kind", out_asset.kind, AssetKind::media, kAssetKinds, label, &warnings);
  read_string_slot(obj, "font_family", out_asset.font_family, {}, label, &warnings);
  read_u32_slot(obj, "face_index", out_asset.face_index, 0U, label, &warnings);
  read_bool_slot(obj, "license_ack", out_asset.license_ack, false, label, &warnings);
  read_string_slot(obj, "language", out_asset.language, {}, label, &warnings);
}

void serialize_asset_text_fields(const DraftAsset& asset, json& out_entry) {
  emit_enum_slot(out_entry, "kind", asset.kind, AssetKind::media, kAssetKinds, "media");
  if (!asset.font_family.empty()) out_entry["font_family"] = asset.font_family;
  if (asset.face_index != 0U) out_entry["face_index"] = asset.face_index;
  if (asset.license_ack) out_entry["license_ack"] = true;
  if (!asset.language.empty()) out_entry["language"] = asset.language;
}

void parse_subtitle_track_fields(const json& track_obj, const std::string& track_id,
                                 DraftTrack& out_track, std::vector<std::string>& warnings) {
  if (out_track.kind != TrackKind::subtitle) return;
  const std::string label = "track '" + track_id + "'";
  read_string_slot(track_obj, "language", out_track.language, {}, label, &warnings);
  read_string_slot(track_obj, "asset", out_track.asset_id, {}, label, &warnings);
  read_bool_slot(track_obj, "default", out_track.is_default, false, label, &warnings);
  read_bool_slot(track_obj, "forced", out_track.forced, false, label, &warnings);
  read_bool_slot(track_obj, "sdh", out_track.sdh, false, label, &warnings);
  if (const json* f = find_field(track_obj, "offset_ms"); f != nullptr && !f->is_null()) {
    if (const auto v = read_int(track_obj, "offset_ms"); v.has_value()) {
      out_track.offset_ms = *v;
    } else {
      warnings.push_back(label + ".offset_ms: must be an integer; ignored");
    }
  }
  if (const json* f = find_field(track_obj, "source_in_ms"); f != nullptr && !f->is_null()) {
    if (const auto v = read_int(track_obj, "source_in_ms"); v.has_value() && *v >= 0) {
      out_track.source_in_ms = *v;
    } else {
      warnings.push_back(label + ".source_in_ms: must be a non-negative integer; ignored");
    }
  }
}

void serialize_subtitle_track_fields(const DraftTrack& track, json& out_track_obj) {
  if (track.kind != TrackKind::subtitle) return;
  if (!track.language.empty()) out_track_obj["language"] = track.language;
  if (!track.asset_id.empty()) out_track_obj["asset"] = track.asset_id;
  if (track.is_default) out_track_obj["default"] = true;
  if (track.forced) out_track_obj["forced"] = true;
  if (track.sdh) out_track_obj["sdh"] = true;
  if (track.offset_ms != 0) out_track_obj["offset_ms"] = track.offset_ms;
  if (track.source_in_ms != 0) out_track_obj["source_in_ms"] = track.source_in_ms;
}

void parse_text_clip_fields(const json& clip_obj, const std::string& label, DraftClip& out_clip,
                            std::vector<std::string>& warnings) {
  if (out_clip.kind != ClipKind::text) return;
  read_string_slot(clip_obj, "text", out_clip.text, {}, label, &warnings);
  read_font_asset_slot(clip_obj, out_clip.font_asset_id, {}, label, &warnings);
  read_string_slot(clip_obj, "font_family", out_clip.font_family, {}, label, &warnings);
  parse_words_array(clip_obj, label, out_clip.words, warnings);
}

void serialize_text_clip_fields(const DraftClip& clip, json& out_clip_obj) {
  if (clip.kind != ClipKind::text) return;
  if (!clip.text.empty()) out_clip_obj["text"] = clip.text;
  if (!clip.font_asset_id.empty()) out_clip_obj["font_asset"] = clip.font_asset_id;
  if (!clip.font_family.empty()) out_clip_obj["font_family"] = clip.font_family;
  serialize_words_array(clip.words, out_clip_obj);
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
  apply_common_text_style_fields(field, ts_label, dst, warnings);
}

void serialize_text_style_params(const TextStyleParams& style, json& out_entry) {
  json ts = json::object();
  serialize_common_text_style_fields(style, ts);
  if (!ts.empty()) out_entry["text_style"] = std::move(ts);
}

void apply_text_style_override_obj(const json& field, const std::string& label,
                                   TextStyleOverride& dst, std::vector<std::string>* warnings) {
  const std::string ts_label = label + ".text_style";
  if (field.is_null()) {
    dst = TextStyleOverride{};
    return;
  }
  if (!field.is_object()) {
    push_warning(warnings, ts_label + ": must be an object; ignored");
    return;
  }
  apply_common_text_style_fields(field, ts_label, dst, warnings);
  parse_spans_array(field, ts_label, dst.spans, warnings);
}

void serialize_text_style_override(const TextStyleOverride& style, json& out_entry) {
  json ts = json::object();
  serialize_common_text_style_fields(style, ts);
  if (!style.spans.empty()) ts["spans"] = serialize_spans_array(style.spans);
  if (!ts.empty()) out_entry["text_style"] = std::move(ts);
}

}  // namespace yacut::draft::detail
