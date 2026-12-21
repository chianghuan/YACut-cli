// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/draft/draft_loader_internal.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace yacut::draft::detail {
namespace {

using nlohmann::json;

constexpr std::array<std::pair<std::string_view, SubtitleAnchorPreset>, 9> kAnchorPresets = {{
    {"bottom_center", SubtitleAnchorPreset::bottom_center},
    {"bottom_left", SubtitleAnchorPreset::bottom_left},
    {"bottom_right", SubtitleAnchorPreset::bottom_right},
    {"top_center", SubtitleAnchorPreset::top_center},
    {"top_left", SubtitleAnchorPreset::top_left},
    {"top_right", SubtitleAnchorPreset::top_right},
    {"middle_center", SubtitleAnchorPreset::middle_center},
    {"middle_left", SubtitleAnchorPreset::middle_left},
    {"middle_right", SubtitleAnchorPreset::middle_right},
}};

constexpr std::array<std::pair<std::string_view, TextAnimatorUnit>, 3> kAnimUnits = {{
    {"grapheme", TextAnimatorUnit::grapheme},
    {"word", TextAnimatorUnit::word},
    {"line", TextAnimatorUnit::line},
}};

constexpr std::array<std::pair<std::string_view, TextAnimatorOrderSpace>, 2> kAnimOrderSpaces = {{
    {"logical", TextAnimatorOrderSpace::logical},
    {"visual", TextAnimatorOrderSpace::visual},
}};

constexpr std::array<std::pair<std::string_view, TextAnimatorScope>, 2> kAnimScopes = {{
    {"text", TextAnimatorScope::text},
    {"line", TextAnimatorScope::line},
}};

constexpr std::array<std::pair<std::string_view, TextAnimatorPhase>, 4> kAnimPhases = {{
    {"in", TextAnimatorPhase::in},
    {"out", TextAnimatorPhase::out},
    {"range", TextAnimatorPhase::range},
    {"loop", TextAnimatorPhase::loop},
}};

constexpr std::array<std::pair<std::string_view, TextAnimatorOrder>, 4> kAnimOrders = {{
    {"forward", TextAnimatorOrder::forward},
    {"reverse", TextAnimatorOrder::reverse},
    {"center_out", TextAnimatorOrder::center_out},
    {"random", TextAnimatorOrder::random},
}};

constexpr std::array<std::pair<std::string_view, core::EasingKind>, 6> kAnimatorEasings = {{
    {"linear", core::EasingKind::linear},
    {"hold", core::EasingKind::hold},
    {"ease_in", core::EasingKind::ease_in},
    {"ease_out", core::EasingKind::ease_out},
    {"ease_in_out", core::EasingKind::ease_in_out},
    {"bezier", core::EasingKind::bezier},
}};

}  // namespace

void parse_animators_array(const json& field, const std::string& label,
                           std::vector<TextAnimator>& dst, std::vector<std::string>* warnings) {
  const json* arr = find_field(field, "animators");
  if (arr == nullptr) return;
  if (arr->is_null()) {
    dst.clear();
    return;
  }
  if (!arr->is_array()) {
    push_warning(warnings, label + ".animators: must be an array; ignored");
    return;
  }
  dst.clear();
  dst.reserve(arr->size());
  const TextAnimator def{};
  for (std::size_t i = 0; i < arr->size(); ++i) {
    const json& item = (*arr)[i];
    const std::string al = label + ".animators[" + std::to_string(i) + "]";
    if (!item.is_object()) {
      push_warning(warnings, al + ": must be an object; skipped");
      continue;
    }
    TextAnimator a;
    read_string_slot(item, "preset", a.preset, def.preset, al, warnings);
    read_enum_slot(item, "unit", a.unit, def.unit, kAnimUnits, al, warnings);
    read_enum_slot(item, "order_space", a.order_space, def.order_space, kAnimOrderSpaces, al, warnings);
    read_enum_slot(item, "scope", a.scope, def.scope, kAnimScopes, al, warnings);
    read_enum_slot(item, "phase", a.phase, def.phase, kAnimPhases, al, warnings);
    read_enum_slot(item, "order", a.order, def.order, kAnimOrders, al, warnings);
    if (const auto v = read_int(item, "duration_ms"); v && *v >= 0) a.duration_ms = *v;
    if (const auto v = read_int(item, "delay_ms"); v && *v >= 0) a.delay_ms = *v;
    if (const auto v = read_int(item, "start_ms"); v && *v >= 0) a.start_ms = *v;
    if (const auto v = read_int(item, "end_ms"); v && *v >= 0) a.end_ms = *v;
    if (const auto v = read_int(item, "period_ms"); v && *v > 0) a.period_ms = *v;
    read_double_slot(item, "overlap", a.overlap, def.overlap, true, false, al, warnings, 1.0);
    read_enum_slot(item, "easing", a.easing, def.easing, kAnimatorEasings, al, warnings);
    if (const json* ef = find_field(item, "ease"); ef != nullptr && ef->is_array() && ef->size() == 4U) {
      bool ok = true;
      std::array<double, 4> pts{};
      for (std::size_t k = 0; k < 4U; ++k) {
        if (!(*ef)[k].is_number() || !std::isfinite((*ef)[k].get<double>())) {
          ok = false;
          break;
        }
        pts[k] = (*ef)[k].get<double>();
      }
      if (ok) a.ease = pts;
    }
    if (const json* sf = find_field(item, "seed"); sf != nullptr && sf->is_number_unsigned()) {
      a.seed = sf->get<std::uint64_t>();
    } else if (const auto sv = read_int(item, "seed"); sv && *sv >= 0) {
      a.seed = static_cast<std::uint64_t>(*sv);
    }
    read_double_slot(item, "offset_x", a.offset_x, def.offset_x, false, false, al, warnings);
    read_double_slot(item, "offset_y", a.offset_y, def.offset_y, false, false, al, warnings);
    read_double_slot(item, "scale_x", a.scale_x, def.scale_x, false, false, al, warnings);
    read_double_slot(item, "scale_y", a.scale_y, def.scale_y, false, false, al, warnings);
    read_double_slot(item, "rotation_deg", a.rotation_deg, def.rotation_deg, false, false, al, warnings);
    read_double_slot(item, "opacity", a.opacity, def.opacity, true, false, al, warnings, 1.0);
    read_double_slot(item, "tracking_offset", a.tracking_offset, def.tracking_offset, false, false, al, warnings);
    read_string_slot(item, "color", a.color, def.color, al, warnings);
    dst.push_back(std::move(a));
  }
}

json serialize_animators_array(const std::vector<TextAnimator>& animators) {
  json arr = json::array();
  const TextAnimator def{};
  for (const TextAnimator& a : animators) {
    json o = json::object();
    if (!a.preset.empty()) o["preset"] = a.preset;
    emit_enum_slot(o, "unit", a.unit, def.unit, kAnimUnits, "grapheme");
    emit_enum_slot(o, "order_space", a.order_space, def.order_space, kAnimOrderSpaces, "logical");
    emit_enum_slot(o, "scope", a.scope, def.scope, kAnimScopes, "text");
    emit_enum_slot(o, "phase", a.phase, def.phase, kAnimPhases, "in");
    emit_enum_slot(o, "order", a.order, def.order, kAnimOrders, "forward");
    if (a.duration_ms != def.duration_ms) o["duration_ms"] = a.duration_ms;
    if (a.delay_ms != def.delay_ms) o["delay_ms"] = a.delay_ms;
    if (a.start_ms != def.start_ms) o["start_ms"] = a.start_ms;
    if (a.end_ms != def.end_ms) o["end_ms"] = a.end_ms;
    if (a.period_ms != def.period_ms) o["period_ms"] = a.period_ms;
    if (a.overlap != def.overlap) o["overlap"] = a.overlap;
    emit_enum_slot(o, "easing", a.easing, def.easing, kAnimatorEasings, "ease_out");
    if (a.ease != def.ease) o["ease"] = json::array({a.ease[0], a.ease[1], a.ease[2], a.ease[3]});
    if (a.seed != def.seed) o["seed"] = a.seed;
    if (a.offset_x != def.offset_x) o["offset_x"] = a.offset_x;
    if (a.offset_y != def.offset_y) o["offset_y"] = a.offset_y;
    if (a.scale_x != def.scale_x) o["scale_x"] = a.scale_x;
    if (a.scale_y != def.scale_y) o["scale_y"] = a.scale_y;
    if (a.rotation_deg != def.rotation_deg) o["rotation_deg"] = a.rotation_deg;
    if (a.opacity != def.opacity) o["opacity"] = a.opacity;
    if (a.tracking_offset != def.tracking_offset) o["tracking_offset"] = a.tracking_offset;
    if (!a.color.empty()) o["color"] = a.color;
    arr.push_back(std::move(o));
  }
  return arr;
}

void parse_spans_array(const json& field, const std::string& label, std::vector<TextSpan>& dst,
                       std::vector<std::string>* warnings) {
  const json* arr = find_field(field, "spans");
  if (arr == nullptr) return;
  if (arr->is_null()) {
    dst.clear();
    return;
  }
  if (!arr->is_array()) {
    push_warning(warnings, label + ".spans: must be an array; ignored");
    return;
  }
  dst.clear();
  dst.reserve(arr->size());
  for (std::size_t i = 0; i < arr->size(); ++i) {
    const json& item = (*arr)[i];
    const std::string sl = label + ".spans[" + std::to_string(i) + "]";
    if (!item.is_object()) {
      push_warning(warnings, sl + ": must be an object; skipped");
      continue;
    }
    const auto s = read_int(item, "start");
    const auto e = read_int(item, "end");
    if (!s || !e || *s < 0 || *e <= *s ||
        static_cast<std::uint64_t>(*e) > std::numeric_limits<std::uint32_t>::max()) {
      push_warning(warnings, sl + ": invalid [start, end) range; skipped");
      continue;
    }
    TextSpan sp;
    sp.start = static_cast<std::uint32_t>(*s);
    sp.end = static_cast<std::uint32_t>(*e);
    read_font_asset_slot(item, sp.font_asset_id, {}, sl, warnings);
    read_string_slot(item, "font_family", sp.font_family, {}, sl, warnings);
    if (const json* fw = find_field(item, "font_weight"); fw != nullptr && !fw->is_null()) {
      if (const auto w = read_int(item, "font_weight"); w && *w >= 100 && *w <= 900) {
        sp.font_weight = static_cast<std::uint16_t>(*w);
      } else {
        push_warning(warnings, sl + ".font_weight: must be an integer in [100, 900]; ignored");
      }
    }
    read_bool_slot(item, "italic", sp.italic, false, sl, warnings);
    read_bool_slot(item, "underline", sp.underline, false, sl, warnings);
    read_bool_slot(item, "strikethrough", sp.strikethrough, false, sl, warnings);
    read_double_slot(item, "font_size", sp.font_size, 48.0, false, true, sl, warnings);
    read_double_slot(item, "font_size_scale", sp.font_size_scale, 1.0, false, true, sl, warnings);
    read_string_slot(item, "color", sp.color, {}, sl, warnings);
    read_string_slot(item, "stroke_color", sp.stroke_color, {}, sl, warnings);
    read_double_slot(item, "stroke_width", sp.stroke_width, 0.0, true, false, sl, warnings);
    read_string_slot(item, "background_color", sp.background_color, {}, sl, warnings);
    read_double_slot(item, "baseline_offset", sp.baseline_offset, 0.0, false, false, sl, warnings);
    dst.push_back(std::move(sp));
  }
}

json serialize_spans_array(const std::vector<TextSpan>& spans) {
  json arr = json::array();
  for (const TextSpan& sp : spans) {
    json o = json{{"start", sp.start}, {"end", sp.end}};
    if (sp.font_asset_id.has_value()) o["font_asset"] = *sp.font_asset_id;
    if (sp.font_family.has_value()) o["font_family"] = *sp.font_family;
    if (sp.font_weight.has_value()) o["font_weight"] = *sp.font_weight;
    if (sp.italic.has_value()) o["italic"] = *sp.italic;
    if (sp.underline.has_value()) o["underline"] = *sp.underline;
    if (sp.strikethrough.has_value()) o["strikethrough"] = *sp.strikethrough;
    if (sp.font_size.has_value()) o["font_size"] = *sp.font_size;
    if (sp.font_size_scale.has_value()) o["font_size_scale"] = *sp.font_size_scale;
    if (sp.color.has_value()) o["color"] = *sp.color;
    if (sp.stroke_color.has_value()) o["stroke_color"] = *sp.stroke_color;
    if (sp.stroke_width.has_value()) o["stroke_width"] = *sp.stroke_width;
    if (sp.background_color.has_value()) o["background_color"] = *sp.background_color;
    if (sp.baseline_offset.has_value()) o["baseline_offset"] = *sp.baseline_offset;
    arr.push_back(std::move(o));
  }
  return arr;
}

void parse_words_array(const json& clip_obj, const std::string& label,
                       std::vector<DraftSubtitleWord>& dst, std::vector<std::string>& warnings) {
  const json* words_arr = find_field(clip_obj, "words");
  if (words_arr == nullptr || words_arr->is_null()) return;
  if (!words_arr->is_array()) {
    warnings.push_back(label + ".words: must be an array; ignored");
    return;
  }
  dst.reserve(words_arr->size());
  for (std::size_t i = 0; i < words_arr->size(); ++i) {
    const json& item = (*words_arr)[i];
    const std::string wl = label + ".words[" + std::to_string(i) + "]";
    if (!item.is_object()) {
      warnings.push_back(wl + ": must be an object; skipped");
      continue;
    }
    const auto text = read_string(item, "text");
    const auto s_ms = read_int(item, "start_ms");
    const auto e_ms = read_int(item, "end_ms");
    if (!text || !s_ms || !e_ms || *s_ms < 0 || *e_ms < *s_ms) {
      warnings.push_back(wl + ": invalid text/start_ms/end_ms; skipped");
      continue;
    }
    DraftSubtitleWord w;
    w.text = *text;
    w.start_ms = *s_ms;
    w.end_ms = *e_ms;
    const auto s_cp = read_int(item, "start");
    const auto e_cp = read_int(item, "end");
    if (s_cp && e_cp && *s_cp >= 0 && *e_cp > *s_cp &&
        static_cast<std::uint64_t>(*e_cp) <= std::numeric_limits<std::uint32_t>::max()) {
      w.start = static_cast<std::uint32_t>(*s_cp);
      w.end = static_cast<std::uint32_t>(*e_cp);
    }
    read_double_slot(item, "confidence", w.confidence, 0.0, true, false, wl, &warnings, 1.0);
    read_string_slot(item, "speaker_id", w.speaker_id, {}, wl, &warnings);
    dst.push_back(std::move(w));
  }
}

void serialize_words_array(const std::vector<DraftSubtitleWord>& words, json& out_clip_obj) {
  if (words.empty()) return;
  json arr = json::array();
  for (const DraftSubtitleWord& w : words) {
    json o = json{{"text", w.text}, {"start_ms", w.start_ms}, {"end_ms", w.end_ms}};
    if (w.start.has_value() && w.end.has_value()) {
      o["start"] = *w.start;
      o["end"] = *w.end;
    }
    if (w.confidence.has_value()) o["confidence"] = *w.confidence;
    if (!w.speaker_id.empty()) o["speaker_id"] = w.speaker_id;
    arr.push_back(std::move(o));
  }
  out_clip_obj["words"] = std::move(arr);
}

void apply_subtitle_position_obj(const json& field, const std::string& label,
                                 SubtitlePositionParams& dst, std::vector<std::string>* warnings) {
  const std::string sp_label = label + ".subtitle_position";
  if (field.is_null()) {
    dst = SubtitlePositionParams{};
    return;
  }
  if (!field.is_object()) {
    push_warning(warnings, sp_label + ": must be an object; ignored");
    return;
  }
  const SubtitlePositionParams def{};
  read_enum_slot(field, "anchor_preset", dst.anchor_preset, def.anchor_preset, kAnchorPresets, sp_label, warnings);
  read_double_slot(field, "margin_x", dst.margin_x, def.margin_x, true, false, sp_label, warnings, 0.49);
  read_double_slot(field, "margin_y", dst.margin_y, def.margin_y, true, false, sp_label, warnings, 0.49);
  read_double_slot(field, "offset_x", dst.offset_x, def.offset_x, false, false, sp_label, warnings);
  read_double_slot(field, "offset_y", dst.offset_y, def.offset_y, false, false, sp_label, warnings);
}

void serialize_subtitle_position(const SubtitlePositionParams& pos, json& out_entry) {
  const SubtitlePositionParams def{};
  json sp = json::object();
  emit_enum_slot(sp, "anchor_preset", pos.anchor_preset, def.anchor_preset, kAnchorPresets, "bottom_center");
  emit_slot(sp, "margin_x", pos.margin_x, def.margin_x);
  emit_slot(sp, "margin_y", pos.margin_y, def.margin_y);
  emit_slot(sp, "offset_x", pos.offset_x, def.offset_x);
  emit_slot(sp, "offset_y", pos.offset_y, def.offset_y);
  if (!sp.empty()) out_entry["subtitle_position"] = std::move(sp);
}

}  // namespace yacut::draft::detail
