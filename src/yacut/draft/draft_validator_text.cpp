// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/draft/draft_validator_internal.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace yacut::draft::validator_detail {
namespace {

bool is_valid_hex_color(std::string_view s) noexcept {
  if ((s.size() != 7U && s.size() != 9U) || s[0] != '#') return false;
  for (std::size_t i = 1U; i < s.size(); ++i) {
    if (std::isxdigit(static_cast<unsigned char>(s[i])) == 0) return false;
  }
  return true;
}

template <std::size_t N>
bool in_enum_list(std::string_view val, const std::array<std::string_view, N>& list) noexcept {
  return std::any_of(list.begin(), list.end(), [&](std::string_view v) { return v == val; });
}

void validate_hex_color_field(const json& obj, const char* key, bool allow_empty,
                              const std::string& ptr, ValidatorContext& ctx) {
  const json* cf = find_field(obj, key);
  if (cf == nullptr || cf->is_null()) return;
  if (!cf->is_string() ||
      (!(allow_empty && cf->get<std::string>().empty()) && !is_valid_hex_color(cf->get<std::string>()))) {
    ctx.add_error(join_ptr(ptr, key), "INVALID_TEXT_COLOR",
                  std::string("'") + key + "' must be #RRGGBB or #RRGGBBAA.",
                  "Use hex color format such as \"#FFFFFFFF\".");
  }
}

void validate_num_field(const json& obj, const char* key, bool non_neg, bool pos, double max_val,
                        const std::string& ptr, ValidatorContext& ctx) {
  const json* nf = find_field(obj, key);
  if (nf == nullptr || nf->is_null()) return;
  if (!nf->is_number() || !std::isfinite(nf->get<double>()) ||
      (pos && nf->get<double>() <= 0.0) || (non_neg && nf->get<double>() < 0.0) ||
      nf->get<double>() > max_val) {
    ctx.add_error(join_ptr(ptr, key), "INVALID_TEXT_STYLE_NUMBER",
                  std::string("'") + key + "' must be a valid finite number in range.",
                  "Provide a valid numeric value.");
  }
}

void validate_spans_array(const json& field, const std::string& ptr, ValidatorContext& ctx) {
  const json* arr = find_field(field, "spans");
  if (arr == nullptr || arr->is_null()) return;
  const std::string s_ptr = join_ptr(ptr, "spans");
  if (!arr->is_array()) {
    ctx.add_error(s_ptr, "INVALID_TEXT_SPAN", "'spans' must be an array.", "Provide an array of span objects.");
    return;
  }
  for (std::size_t i = 0; i < arr->size(); ++i) {
    const json& sp = (*arr)[i];
    const std::string item_ptr = join_index(s_ptr, i);
    if (!sp.is_object()) {
      ctx.add_error(item_ptr, "INVALID_TEXT_SPAN", "Span entry must be an object.", "Provide {start, end, ...}.");
      continue;
    }
    static constexpr std::array<std::string_view, 17> kSpanFields = {
        "start", "end", "font_asset", "font_asset_id", "font_family", "font_weight", "italic",
        "underline", "strikethrough", "font_size", "font_size_scale", "color", "stroke_color",
        "stroke_width", "background_color", "baseline_offset", "effects",
    };
    validate_known_fields(sp, item_ptr, kSpanFields, ctx,
                          "Unknown field in text_style.spans[] entry.");
    const json* sf = find_field(sp, "start");
    const json* ef = find_field(sp, "end");
    const std::int64_t s_val = (sf != nullptr) ? as_i64(*sf).value_or(-1) : -1;
    const std::int64_t e_val = (ef != nullptr) ? as_i64(*ef).value_or(-1) : -1;
    if (s_val < 0 || e_val <= s_val ||
        static_cast<std::uint64_t>(e_val) > std::numeric_limits<std::uint32_t>::max()) {
      ctx.add_error(item_ptr, "INVALID_TEXT_SPAN",
                    "Span requires non-negative uint32 'start' and 'end' with end > start.",
                    "Set 0-based UTF-32 codepoint half-open range [start, end).");
    }
    if (find_field(sp, "effects") != nullptr) {
      ctx.add_error(join_ptr(item_ptr, "effects"), "SPAN_EFFECTS_NOT_ALLOWED_IN_L1",
                    "Local span effects must not be declared inside L1 spans[].",
                    "Declare local effects with [start, end) in L2 clip.effects[] instead.");
    }
    bool has_fa = false;
    bool ack = false;
    validate_font_asset_ref(sp, item_ptr, has_fa, ack, ctx);
    if (const json* ff = find_field(sp, "font_family"); ff != nullptr && !ff->is_null()) {
      if (!ff->is_string()) {
        ctx.add_error(join_ptr(item_ptr, "font_family"), "INVALID_FONT_FAMILY",
                      "Span 'font_family' must be a string.", "Provide a font family name.");
      } else {
        emit_font_license_warnings(ff->get<std::string>(), {}, has_fa, ack,
                                   join_ptr(item_ptr, "font_family"), ctx);
      }
    }
    if (const json* fw = find_field(sp, "font_weight"); fw != nullptr && !fw->is_null()) {
      const auto w = as_i64(*fw);
      if (!w || *w < 100 || *w > 900) {
        ctx.add_error(join_ptr(item_ptr, "font_weight"), "INVALID_FONT_WEIGHT",
                      "Span 'font_weight' must be an integer in [100, 900].", "Use 100..900.");
      }
    }
    for (const char* bk : {"italic", "underline", "strikethrough"}) {
      if (const json* bf = find_field(sp, bk); bf != nullptr && !bf->is_null() && !bf->is_boolean()) {
        ctx.add_error(join_ptr(item_ptr, bk), "INVALID_BOOLEAN_FIELD",
                      std::string("Span '") + bk + "' must be a boolean.", "Set true or false.");
      }
    }
    constexpr double kInf = std::numeric_limits<double>::infinity();
    validate_num_field(sp, "font_size", false, true, kInf, item_ptr, ctx);
    validate_num_field(sp, "font_size_scale", false, true, kInf, item_ptr, ctx);
    validate_num_field(sp, "stroke_width", true, false, kInf, item_ptr, ctx);
    validate_num_field(sp, "baseline_offset", false, false, kInf, item_ptr, ctx);
    validate_hex_color_field(sp, "color", false, item_ptr, ctx);
    validate_hex_color_field(sp, "stroke_color", false, item_ptr, ctx);
    validate_hex_color_field(sp, "background_color", true, item_ptr, ctx);
  }
}

void validate_animators_array(const json& field, const std::string& ptr, ValidatorContext& ctx) {
  const json* arr = find_field(field, "animators");
  if (arr == nullptr || arr->is_null()) return;
  const std::string a_ptr = join_ptr(ptr, "animators");
  if (!arr->is_array()) {
    ctx.add_error(a_ptr, "INVALID_ANIMATOR", "'animators' must be an array.", "Provide an array of animator objects.");
    return;
  }
  constexpr std::array<std::string_view, 3> kUnits = {"grapheme", "word", "line"};
  constexpr std::array<std::string_view, 2> kOrderSpaces = {"logical", "visual"};
  constexpr std::array<std::string_view, 2> kScopes = {"text", "line"};
  constexpr std::array<std::string_view, 4> kPhases = {"in", "out", "range", "loop"};
  constexpr std::array<std::string_view, 4> kOrders = {"forward", "reverse", "center_out", "random"};
  constexpr std::array<std::string_view, 6> kEasings = {
      "linear", "hold", "ease_in", "ease_out", "ease_in_out", "bezier",
  };

  for (std::size_t i = 0; i < arr->size(); ++i) {
    const json& item = (*arr)[i];
    const std::string item_ptr = join_index(a_ptr, i);
    if (!item.is_object()) {
      ctx.add_error(item_ptr, "INVALID_ANIMATOR", "Animator entry must be an object.", "Provide an animator object.");
      continue;
    }
    static constexpr std::array<std::string_view, 23> kAnimatorFields = {
        "preset", "unit", "order_space", "scope", "phase", "order", "duration_ms", "delay_ms",
        "start_ms", "end_ms", "period_ms", "overlap", "easing", "ease", "seed", "offset_x",
        "offset_y", "scale_x", "scale_y", "rotation_deg", "opacity", "tracking_offset", "color",
    };
    validate_known_fields(item, item_ptr, kAnimatorFields, ctx,
                          "Unknown field in text_style.animators[] entry.");
    auto check_enum = [&](const char* key, const auto& list) {
      if (const json* f = find_field(item, key);
          f != nullptr && !f->is_null() && (!f->is_string() || !in_enum_list(f->get<std::string>(), list))) {
        ctx.add_error(join_ptr(item_ptr, key), "INVALID_TEXT_ENUM",
                      std::string("Invalid animator '") + key + "' value.", "Use a supported enum string.");
      }
    };
    check_enum("unit", kUnits);
    check_enum("order_space", kOrderSpaces);
    check_enum("scope", kScopes);
    check_enum("phase", kPhases);
    check_enum("order", kOrders);
    if (const json* ef = find_field(item, "easing"); ef != nullptr && !ef->is_null()) {
      if (!ef->is_string() || !in_enum_list(ef->get<std::string>(), kEasings)) {
        ctx.add_error(join_ptr(item_ptr, "easing"), "INVALID_ANIMATOR_EASING",
                      "Animator 'easing' must be linear, hold, ease_in, ease_out, ease_in_out, or bezier (handles is unsupported).",
                      "Use a supported animator easing kind.");
      }
    }
    validate_num_field(item, "overlap", true, false, 1.0, item_ptr, ctx);
    validate_num_field(item, "opacity", true, false, 1.0, item_ptr, ctx);
    validate_hex_color_field(item, "color", true, item_ptr, ctx);
    if (const json* pf = find_field(item, "phase");
        pf != nullptr && pf->is_string() && pf->get<std::string>() == "loop") {
      const json* per = find_field(item, "period_ms");
      const auto pval = (per != nullptr) ? as_i64(*per) : std::nullopt;
      if (per != nullptr && (!pval || *pval <= 0)) {
        ctx.add_error(join_ptr(item_ptr, "period_ms"), "INVALID_ANIMATOR",
                      "Loop animator 'period_ms' must be a positive integer (> 0).",
                      "Set period_ms > 0.");
      }
    }
  }
}

}  // namespace

void validate_subtitle_track_fields(const json& track_obj, const std::string& track_ptr,
                                    ValidatorContext& ctx) {
  if (const json* lang = find_field(track_obj, "language");
      lang != nullptr && !lang->is_null() && (!lang->is_string() || lang->get<std::string>().empty())) {
    ctx.add_error(join_ptr(track_ptr, "language"), "INVALID_LANGUAGE_TAG",
                  "Subtitle track 'language' must be a non-empty string.",
                  "Use a BCP-47 tag such as \"zh-Hans\" or \"en\".");
  }
  if (const json* af = find_field(track_obj, "asset"); af != nullptr && !af->is_null()) {
    const std::string a_ptr = join_ptr(track_ptr, "asset");
    if (!af->is_string() || af->get<std::string>().empty()) {
      ctx.add_error(a_ptr, "MISSING_CLIP_ASSET", "Subtitle track 'asset' must be a non-empty string.",
                    "Reference an L3 subtitle asset ID.");
    } else {
      const std::string ref = af->get<std::string>();
      if (ctx.declared_assets.count(ref) == 0U) {
        ctx.add_error(a_ptr, "DANGLING_ASSET_REF",
                      "Subtitle track references undeclared asset '" + ref + "'.",
                      "Declare it under top-level \"assets\" with \"kind\": \"subtitle\".");
      } else if (const auto it = ctx.asset_kinds.find(ref);
                 it != ctx.asset_kinds.end() && it->second != AssetKind::subtitle) {
        ctx.add_error(a_ptr, "ASSET_KIND_MISMATCH",
                      "Subtitle track asset '" + ref + "' must be declared with kind \"subtitle\".",
                      "Set \"kind\": \"subtitle\" on asset '" + ref + "'.");
      }
    }
  }
  for (const char* bk : {"default", "forced", "sdh"}) {
    if (const json* bf = find_field(track_obj, bk); bf != nullptr && !bf->is_null() && !bf->is_boolean()) {
      ctx.add_error(join_ptr(track_ptr, bk), "INVALID_BOOLEAN_FIELD",
                    std::string("Subtitle track '") + bk + "' must be a boolean.", "Set true or false.");
    }
  }
  if (const json* def_f = find_field(track_obj, "default");
      def_f != nullptr && def_f->is_boolean() && def_f->get<bool>()) {
    if (++ctx.default_subtitle_track_count > 1U) {
      ctx.add_warning(join_ptr(track_ptr, "default"), "MULTIPLE_DEFAULT_SUBTITLE_TRACKS",
                      "Multiple subtitle tracks have 'default': true.",
                      "Keep at most one subtitle track marked as default.");
    }
  }
  if (const json* off = find_field(track_obj, "offset_ms");
      off != nullptr && !off->is_null() && !as_i64(*off).has_value()) {
    ctx.add_error(join_ptr(track_ptr, "offset_ms"), "INVALID_SUBTITLE_OFFSET",
                  "Subtitle track 'offset_ms' must be an integer (ms).", "Provide an integer offset.");
  }
  if (const json* sin = find_field(track_obj, "source_in_ms"); sin != nullptr && !sin->is_null()) {
    const auto v = as_i64(*sin);
    if (!v || *v < 0) {
      ctx.add_error(join_ptr(track_ptr, "source_in_ms"), "INVALID_SUBTITLE_OFFSET",
                    "Subtitle track 'source_in_ms' must be a non-negative integer (ms).",
                    "Set source_in_ms >= 0.");
    }
  }
}

void validate_text_clip_fields(const json& clip_obj, const std::string& clip_ptr,
                               ValidatorContext& ctx) {
  validate_text_and_font_fields(clip_obj, clip_ptr, ctx);
  const json* words_arr = find_field(clip_obj, "words");
  if (words_arr == nullptr || words_arr->is_null()) return;
  const std::string w_ptr = join_ptr(clip_ptr, "words");
  if (!words_arr->is_array()) {
    ctx.add_error(w_ptr, "INVALID_SUBTITLE_WORD", "'words' must be an array.", "Provide an array of word objects.");
    return;
  }
  for (std::size_t i = 0; i < words_arr->size(); ++i) {
    const json& item = (*words_arr)[i];
    const std::string item_ptr = join_index(w_ptr, i);
    if (!item.is_object()) {
      ctx.add_error(item_ptr, "INVALID_SUBTITLE_WORD", "Word entry must be an object.", "Provide {text, start_ms, end_ms}.");
      continue;
    }
    static constexpr std::array<std::string_view, 7> kWordFields = {
        "text", "start_ms", "end_ms", "start", "end", "confidence", "speaker_id",
    };
    validate_known_fields(
        item, item_ptr, kWordFields, ctx,
        "Allowed words[] fields: text, start_ms, end_ms, start, end, confidence, speaker_id.");
    const json* tf = find_field(item, "text");
    if (tf == nullptr || !tf->is_string()) {
      ctx.add_error(join_ptr(item_ptr, "text"), "INVALID_SUBTITLE_WORD", "Word 'text' must be a string.", "Provide UTF-8 word text.");
    } else if (!validate_strict_utf8(tf->get<std::string>())) {
      ctx.add_error(join_ptr(item_ptr, "text"), "INVALID_UTF8",
                    "Word 'text' contains invalid UTF-8 sequences or U+0000.", "Use valid UTF-8.");
    }
    const json* sf = find_field(item, "start_ms");
    const json* ef = find_field(item, "end_ms");
    const std::int64_t s_ms = (sf != nullptr) ? as_i64(*sf).value_or(-1) : -1;
    const std::int64_t e_ms = (ef != nullptr) ? as_i64(*ef).value_or(-1) : -1;
    if (s_ms < 0 || e_ms < s_ms) {
      ctx.add_error(item_ptr, "INVALID_SUBTITLE_WORD",
                    "Word requires integers 0 <= start_ms <= end_ms.", "Check word timestamps.");
    }
    const json* s_cp = find_field(item, "start");
    const json* e_cp = find_field(item, "end");
    if ((s_cp != nullptr && !s_cp->is_null()) || (e_cp != nullptr && !e_cp->is_null())) {
      const std::int64_t sv = (s_cp != nullptr) ? as_i64(*s_cp).value_or(-1) : -1;
      const std::int64_t ev = (e_cp != nullptr) ? as_i64(*e_cp).value_or(-1) : -1;
      if (sv < 0 || ev <= sv ||
          static_cast<std::uint64_t>(ev) > std::numeric_limits<std::uint32_t>::max()) {
        ctx.add_error(item_ptr, "INVALID_SUBTITLE_WORD",
                      "Word optional [start, end) must be valid uint32 with end > start.",
                      "Provide valid UTF-32 codepoint bounds.");
      }
    }
    validate_num_field(item, "confidence", true, false, 1.0, item_ptr, ctx);
    if (const json* spk = find_field(item, "speaker_id");
        spk != nullptr && !spk->is_null() && !spk->is_string()) {
      ctx.add_error(join_ptr(item_ptr, "speaker_id"), "INVALID_SUBTITLE_WORD",
                    "Word 'speaker_id' must be a string.", "Provide a string speaker ID.");
    }
  }
}

void validate_text_style_params(const json& field, const std::string& ptr, bool allow_spans,
                                ValidatorContext& ctx) {
  if (field.is_null()) return;
  if (!field.is_object()) {
    ctx.add_error(ptr, "INVALID_TEXT_STYLE", "'text_style' must be an object or null.",
                  "Provide a text style object.");
    return;
  }
  static constexpr std::array<std::string_view, 36> kTextStyleFieldsWithSpans = {
      "text", "font_asset", "font_asset_id", "font_family", "font_size", "font_weight", "italic",
      "underline", "strikethrough", "line_height", "letter_spacing", "align", "wrap_mode",
      "max_lines", "overflow", "min_font_size", "direction", "writing_mode", "box_width",
      "box_height", "color", "stroke_color", "stroke_width", "shadow_color", "shadow_offset_x",
      "shadow_offset_y", "shadow_blur", "background_color", "background_radius",
      "background_padding", "background_padding_x", "background_padding_y", "background_mode",
      "reference_white_nits", "animators", "spans",
  };
  const std::span<const std::string_view> allowed_ts(
      kTextStyleFieldsWithSpans.data(),
      allow_spans ? kTextStyleFieldsWithSpans.size() : (kTextStyleFieldsWithSpans.size() - 1U));
  validate_known_fields(
      field, ptr, allowed_ts, ctx, "Unknown field in text_style.",
      [allow_spans](std::string_view key) -> std::string {
        if (!allow_spans && key == "spans") {
          return "Track-level text_style does not support 'spans'; place 'spans' inside "
                 "'/params/clips/<clip_id>/text_style/spans'.";
        }
        return {};
      });
  validate_text_and_font_fields(field, ptr, ctx);
  if (const json* fs = find_field(field, "font_size"); fs != nullptr) {
    const auto parsed = validate_anim_double(*fs, join_ptr(ptr, "font_size"), 48.0, true, ctx);
    if (parsed.has_value() && parsed->is_constant() && parsed->constant <= 0.0) {
      ctx.add_error(join_ptr(ptr, "font_size"), "INVALID_FONT_SIZE",
                    "text_style.font_size must be > 0.", "Set a positive font size.");
    }
  }
  if (const json* fw = find_field(field, "font_weight"); fw != nullptr && !fw->is_null()) {
    const auto w = as_i64(*fw);
    if (!w.has_value() || *w < 100 || *w > 900) {
      ctx.add_error(join_ptr(ptr, "font_weight"), "INVALID_FONT_WEIGHT",
                    "text_style.font_weight must be an integer in [100, 900].",
                    "Use standard CSS weight such as 400 or 700.");
    }
  }
  for (const char* bkey : {"italic", "underline", "strikethrough"}) {
    if (const json* bf = find_field(field, bkey); bf != nullptr && !bf->is_null() && !bf->is_boolean()) {
      ctx.add_error(join_ptr(ptr, bkey), "INVALID_BOOLEAN_FIELD",
                    std::string("text_style.") + bkey + " must be a boolean or null.", "Set true or false.");
    }
  }
  if (const json* ml = find_field(field, "max_lines");
      ml != nullptr && !ml->is_null() && !is_valid_u32_non_negative(*ml)) {
    ctx.add_error(join_ptr(ptr, "max_lines"), "INVALID_TEXT_STYLE_NUMBER",
                  "text_style.max_lines must be a non-negative uint32 integer.", "Use 0 (unlimited) or > 0.");
  }
  if (const json* al = find_field(field, "align");
      al != nullptr && !al->is_null() && (!al->is_string() || (*al != "left" && *al != "center" && *al != "right"))) {
    ctx.add_error(join_ptr(ptr, "align"), "INVALID_TEXT_ALIGN",
                  "text_style.align must be \"left\", \"center\", or \"right\".", "Set \"align\": \"center\".");
  }
  constexpr std::array<std::string_view, 3> kWrapModes = {"auto_wrap", "no_wrap", "balanced"};
  constexpr std::array<std::string_view, 3> kOverflows = {"visible", "clip", "shrink_to_fit"};
  constexpr std::array<std::string_view, 3> kDirs = {"auto", "ltr", "rtl"};
  constexpr std::array<std::string_view, 2> kWritingModes = {"horizontal_tb", "vertical_rl"};
  constexpr std::array<std::string_view, 2> kBgModes = {"block", "per_line"};
  auto check_enum = [&](const char* key, const auto& list) {
    if (const json* f = find_field(field, key);
        f != nullptr && !f->is_null() && (!f->is_string() || !in_enum_list(f->get<std::string>(), list))) {
      ctx.add_error(join_ptr(ptr, key), "INVALID_TEXT_ENUM",
                    std::string("Invalid text_style.") + key + " value.", "Use a supported enum value.");
    }
  };
  check_enum("wrap_mode", kWrapModes);
  check_enum("overflow", kOverflows);
  check_enum("direction", kDirs);
  check_enum("writing_mode", kWritingModes);
  check_enum("background_mode", kBgModes);

  validate_hex_color_field(field, "color", false, ptr, ctx);
  validate_hex_color_field(field, "stroke_color", false, ptr, ctx);
  validate_hex_color_field(field, "shadow_color", false, ptr, ctx);
  validate_hex_color_field(field, "background_color", true, ptr, ctx);

  constexpr double kInf = std::numeric_limits<double>::infinity();
  struct NumRule { const char* key; bool non_neg; bool pos; double max_val; };
  constexpr std::array<NumRule, 14> kNumRules = {{
      {"line_height", false, true, kInf}, {"letter_spacing", false, false, kInf},
      {"min_font_size", false, true, kInf}, {"box_width", true, false, 1.0},
      {"box_height", true, false, 1.0}, {"stroke_width", true, false, kInf},
      {"shadow_offset_x", false, false, kInf}, {"shadow_offset_y", false, false, kInf},
      {"shadow_blur", true, false, kInf}, {"background_radius", true, false, kInf},
      {"background_padding", true, false, kInf}, {"background_padding_x", true, false, kInf},
      {"background_padding_y", true, false, kInf}, {"reference_white_nits", false, true, kInf},
  }};
  for (const NumRule& r : kNumRules) {
    validate_num_field(field, r.key, r.non_neg, r.pos, r.max_val, ptr, ctx);
  }
  if (allow_spans) {
    validate_spans_array(field, ptr, ctx);
  }
  validate_animators_array(field, ptr, ctx);
}

void validate_subtitle_position(const json& field, const std::string& ptr, ValidatorContext& ctx) {
  if (field.is_null()) return;
  if (!field.is_object()) {
    ctx.add_error(ptr, "INVALID_SUBTITLE_POSITION", "'subtitle_position' must be an object or null.",
                  "Provide a subtitle_position object.");
    return;
  }
  static constexpr std::array<std::string_view, 5> kSubtitlePosFields = {
      "anchor_preset", "margin_x", "margin_y", "offset_x", "offset_y",
  };
  validate_known_fields(
      field, ptr, kSubtitlePosFields, ctx,
      "Allowed subtitle_position fields: anchor_preset, margin_x, margin_y, offset_x, offset_y.");
  constexpr std::array<std::string_view, 9> kPresets = {
      "bottom_center", "bottom_left", "bottom_right",
      "top_center", "top_left", "top_right",
      "middle_center", "middle_left", "middle_right",
  };
  if (const json* ap = find_field(field, "anchor_preset");
      ap != nullptr && !ap->is_null() && (!ap->is_string() || !in_enum_list(ap->get<std::string>(), kPresets))) {
    ctx.add_error(join_ptr(ptr, "anchor_preset"), "INVALID_TEXT_ENUM",
                  "Invalid subtitle_position.anchor_preset value.",
                  "Use a 9-grid preset such as \"bottom_center\".");
  }
  constexpr double kInf = std::numeric_limits<double>::infinity();
  validate_num_field(field, "margin_x", true, false, 0.49, ptr, ctx);
  validate_num_field(field, "margin_y", true, false, 0.49, ptr, ctx);
  validate_num_field(field, "offset_x", false, false, kInf, ptr, ctx);
  validate_num_field(field, "offset_y", false, false, kInf, ptr, ctx);
}

void validate_clip_local_effects(const json& fx_arr, const std::string& fx_ptr, bool is_text_clip,
                                 ValidatorContext& ctx) {
  struct LocalFx {
    std::uint32_t start = 0;
    std::uint32_t end = 0;
    std::size_t index = 0;
  };
  std::vector<LocalFx> locals;
  std::vector<std::uint32_t> endpoints;

  for (std::size_t i = 0; i < fx_arr.size(); ++i) {
    const json& fx_obj = fx_arr[i];
    if (!fx_obj.is_object()) continue;
    const std::string item_ptr = join_index(fx_ptr, i);
    const json* sf = find_field(fx_obj, "start");
    const json* ef = find_field(fx_obj, "end");
    const bool has_s = (sf != nullptr && !sf->is_null());
    const bool has_e = (ef != nullptr && !ef->is_null());
    if (!has_s && !has_e) continue;

    if (!is_text_clip) {
      ctx.add_error(item_ptr, "INVALID_EFFECT_SPAN",
                    "Local span effects [start, end) are only supported on text clips.",
                    "Remove 'start'/'end' on non-text clips.");
      continue;
    }
    const std::int64_t sv = has_s ? as_i64(*sf).value_or(-1) : -1;
    const std::int64_t ev = has_e ? as_i64(*ef).value_or(-1) : -1;
    if (sv < 0 || ev <= sv ||
        static_cast<std::uint64_t>(ev) > std::numeric_limits<std::uint32_t>::max()) {
      ctx.add_error(item_ptr, "INVALID_EFFECT_SPAN",
                    "Local effect requires both non-negative uint32 'start' and 'end' with end > start.",
                    "Provide valid UTF-32 codepoint bounds [start, end).");
      continue;
    }
    if (const json* kf = find_field(fx_obj, "kind"); kf != nullptr && !kf->is_null()) {
      if (!kf->is_string() || kf->get<std::string>() != "filter") {
        ctx.add_error(join_ptr(item_ptr, "kind"), "INVALID_SPAN_EFFECT_KIND",
                      "Local span effects only support EffectKind::filter.",
                      "Use a filter .yafx package for local span effects.");
      }
    }
    if (const json* af = find_field(fx_obj, "asset"); af != nullptr && af->is_string()) {
      const std::string& asset_ref = af->get<std::string>();
      if (asset_ref == "cross_dissolve" || asset_ref == "com.yacut.transition.cross_dissolve") {
        ctx.add_error(join_ptr(item_ptr, "asset"), "INVALID_SPAN_EFFECT_KIND",
                      "Transition '" + asset_ref +
                          "' cannot be used as a local span effect (filter only).",
                      "Use a filter .yafx effect package.");
      }
    }
    const auto s_u32 = static_cast<std::uint32_t>(sv);
    const auto e_u32 = static_cast<std::uint32_t>(ev);
    locals.push_back(LocalFx{s_u32, e_u32, i});
    endpoints.push_back(s_u32);
    endpoints.push_back(e_u32);
  }

  if (locals.empty()) return;
  std::sort(endpoints.begin(), endpoints.end());
  endpoints.erase(std::unique(endpoints.begin(), endpoints.end()), endpoints.end());

  std::set<std::vector<std::size_t>> distinct_chains;
  for (std::size_t k = 0; k + 1U < endpoints.size(); ++k) {
    const std::uint32_t seg_s = endpoints[k];
    const std::uint32_t seg_e = endpoints[k + 1U];
    if (seg_e <= seg_s) continue;
    std::vector<std::size_t> chain;
    for (const LocalFx& fx : locals) {
      if (fx.start <= seg_s && fx.end >= seg_e) chain.push_back(fx.index);
    }
    if (!chain.empty()) distinct_chains.insert(std::move(chain));
  }
  if (distinct_chains.size() > kMaxSpanEffectOutlets) {
    ctx.add_error(fx_ptr, "TOO_MANY_SPAN_EFFECT_OUTLETS",
                  "Clip produces " + std::to_string(distinct_chains.size()) +
                      " distinct local span effect outlets, exceeding kMaxSpanEffectOutlets (" +
                      std::to_string(kMaxSpanEffectOutlets) + ").",
                  "Reduce the number of distinct overlapping local span effects on this clip.");
  }
}

}  // namespace yacut::draft::validator_detail
