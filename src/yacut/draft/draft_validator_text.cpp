// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/draft/draft_validator_internal.hpp"

#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <string>
#include <string_view>

namespace yacut::draft::validator_detail {
namespace {

struct ProprietaryFontEntry {
  std::string_view lower_name;
  std::string_view suggestion;
};

constexpr std::string_view kSansCjk = "Noto Sans CJK SC (OFL-1.1)";
constexpr std::string_view kSerifCjk = "Noto Serif CJK SC (OFL-1.1)";
constexpr std::string_view kWenKai = "LXGW WenKai (OFL-1.1)";
constexpr std::string_view kLatinSans = "Inter (OFL-1.1) or Roboto (Apache-2.0)";
constexpr std::string_view kMono = "JetBrains Mono (OFL-1.1) or Sarasa Gothic (OFL-1.1)";
constexpr std::string_view kEmoji = "Noto Color Emoji (OFL-1.1)";

// 设计文档 §4 表 C 与 §5.3：专有系统字体及表 A 开源替代建议。
constexpr std::array<ProprietaryFontEntry, 33> kProprietaryFonts = {{
    {"microsoft yahei", kSansCjk}, {"microsoft yahei ui", kSansCjk}, {"\xe5\xbe\xae\xe8\xbd\xaf\xe9\x9b\x85\xe9\xbb\x91", kSansCjk},
    {"pingfang sc", kSansCjk}, {"pingfang tc", kSansCjk}, {"pingfang hk", kSansCjk},
    {"\xe8\x8b\xb9\xe6\x96\xb9", kSansCjk}, {"simsun", kSerifCjk}, {"nsimsun", kSerifCjk},
    {"\xe5\xae\x8b\xe4\xbd\x93", kSerifCjk}, {"simhei", kSansCjk}, {"\xe9\xbb\x91\xe4\xbd\x93", kSansCjk},
    {"kaiti", kWenKai}, {"\xe6\xa5\xb7\xe4\xbd\x93", kWenKai}, {"fangsong", kSerifCjk},
    {"\xe4\xbb\xbf\xe5\xae\x8b", kSerifCjk}, {"stheiti", kSansCjk}, {"stsong", kSerifCjk},
    {"stkaiti", kWenKai}, {"stfangsong", kSerifCjk}, {"arial", kLatinSans},
    {"helvetica", kLatinSans}, {"helvetica neue", kLatinSans}, {"segoe ui", kLatinSans},
    {"sf pro", kLatinSans}, {"sf pro display", kLatinSans}, {"sf pro text", kLatinSans},
    {"calibri", kLatinSans}, {"consolas", kMono}, {"sf mono", kMono},
    {"times new roman", "Noto Serif (OFL-1.1) or Noto Serif CJK (OFL-1.1)"},
    {"apple color emoji", kEmoji}, {"segoe ui emoji", kEmoji},
}};

std::string_view find_proprietary_font_suggestion(std::string_view family) {
  std::string lower;
  lower.reserve(family.size());
  for (const char ch : family) {
    lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  for (const auto& entry : kProprietaryFonts) {
    if (lower == entry.lower_name) return entry.suggestion;
  }
  return {};
}

bool is_valid_hex_color(std::string_view s) noexcept {
  if ((s.size() != 7U && s.size() != 9U) || s[0] != '#') return false;
  for (std::size_t i = 1; i < s.size(); ++i) {
    if (std::isxdigit(static_cast<unsigned char>(s[i])) == 0) return false;
  }
  return true;
}

void check_font_portability_and_license(const std::string& font_family, bool has_font_asset,
                                        const std::string& ptr, ValidatorContext& ctx) {
  if (font_family.empty()) return;
  const std::string_view suggestion = find_proprietary_font_suggestion(font_family);
  if (!has_font_asset) {
    std::string hint =
        "Bundle a font file in L3 assets (kind: \"font\") and reference it via 'font_asset'.";
    if (!suggestion.empty()) {
      hint.append(" Suggested open-source alternative: ").append(suggestion).push_back('.');
    }
    ctx.add_warning(ptr, "font_not_bundled",
                    "Font family '" + font_family +
                        "' is referenced without a bundled L3 'font_asset'; layout may drift "
                        "across OS or headless Linux environments.",
                    std::move(hint));
  }
  if (!suggestion.empty()) {
    ctx.add_warning(ptr, "font_license_warning",
                    "Font family '" + font_family +
                        "' is a proprietary OS/commercial font with commercial distribution or "
                        "bundling restrictions.",
                    "Replace with an open-source Table A font: " + std::string(suggestion) + ".");
  }
}

void validate_font_asset_ref(const json& obj, const std::string& base_ptr, bool& out_has_font_asset,
                             ValidatorContext& ctx) {
  const json* fa = find_field(obj, "font_asset");
  if (fa == nullptr || fa->is_null()) return;
  const std::string fa_ptr = join_ptr(base_ptr, "font_asset");
  if (!fa->is_string() || fa->get<std::string>().empty()) {
    ctx.add_error(fa_ptr, "INVALID_FONT_ASSET",
                  "'font_asset' must be a non-empty string referencing an L3 font asset.",
                  "Declare a font asset in top-level \"assets\" with \"kind\": \"font\".");
    return;
  }
  out_has_font_asset = true;
  const std::string ref = fa->get<std::string>();
  if (ctx.declared_assets.count(ref) == 0U) {
    ctx.add_error(fa_ptr, "DANGLING_ASSET_REF", "References undeclared font asset '" + ref + "'.",
                  "Declare '" + ref + "' under top-level \"assets\" with \"kind\": \"font\".");
  } else if (const auto it = ctx.asset_kinds.find(ref);
             it != ctx.asset_kinds.end() && it->second != AssetKind::font) {
    ctx.add_warning(fa_ptr, "ASSET_KIND_MISMATCH",
                    "Referenced asset '" + ref + "' is not declared with kind \"font\".",
                    "Set \"kind\": \"font\" on asset '" + ref + "'.");
  }
}

void validate_text_and_font_fields(const json& obj, const std::string& base_ptr,
                                   ValidatorContext& ctx) {
  if (const json* tf = find_field(obj, "text"); tf != nullptr && !tf->is_null() && !tf->is_string()) {
    ctx.add_error(join_ptr(base_ptr, "text"), "INVALID_TEXT_CONTENT",
                  "'text' must be a UTF-8 string.", "Provide UTF-8 text.");
  }
  bool has_font_asset = false;
  validate_font_asset_ref(obj, base_ptr, has_font_asset, ctx);
  if (const json* ff = find_field(obj, "font_family"); ff != nullptr && !ff->is_null()) {
    const std::string ff_ptr = join_ptr(base_ptr, "font_family");
    if (!ff->is_string()) {
      ctx.add_error(ff_ptr, "INVALID_FONT_FAMILY", "'font_family' must be a string.",
                    "Provide a font family name string.");
    } else {
      check_font_portability_and_license(ff->get<std::string>(), has_font_asset, ff_ptr, ctx);
    }
  }
}

}  // namespace

void validate_asset_text_fields(const json& val, const std::string& asset_id,
                                const std::string& entry_ptr, ValidatorContext& ctx) {
  AssetKind kind = AssetKind::media;
  if (const json* kf = find_field(val, "kind"); kf != nullptr && !kf->is_null()) {
    const std::string k_ptr = join_ptr(entry_ptr, "kind");
    if (!kf->is_string()) {
      ctx.add_error(k_ptr, "INVALID_ASSET_KIND", "Asset 'kind' must be a string.",
                    "Use \"media\", \"font\", or \"subtitle\".");
    } else if (const std::string k = kf->get<std::string>(); k == "font") {
      kind = AssetKind::font;
    } else if (k == "subtitle") {
      kind = AssetKind::subtitle;
    } else if (k != "media") {
      ctx.add_error(k_ptr, "INVALID_ASSET_KIND", "Unknown asset kind '" + k + "'.",
                    "Use \"media\", \"font\", or \"subtitle\".");
    }
  }
  ctx.asset_kinds[asset_id] = kind;
  if (const json* ff = find_field(val, "font_family"); ff != nullptr && !ff->is_null() && !ff->is_string()) {
    ctx.add_error(join_ptr(entry_ptr, "font_family"), "INVALID_FONT_FAMILY",
                  "Asset 'font_family' must be a string.", "Provide a font family name.");
  }
  if (const json* lang = find_field(val, "language"); lang != nullptr && !lang->is_null() && !lang->is_string()) {
    ctx.add_error(join_ptr(entry_ptr, "language"), "INVALID_LANGUAGE_TAG",
                  "Asset 'language' must be a string.", "Use a BCP-47 tag like \"zh-Hans\".");
  }
}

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
    } else if (ctx.declared_assets.count(af->get<std::string>()) == 0U) {
      ctx.add_error(a_ptr, "DANGLING_ASSET_REF",
                    "Subtitle track references undeclared asset '" + af->get<std::string>() + "'.",
                    "Declare it under top-level \"assets\" with \"kind\": \"subtitle\".");
    }
  }
}

void validate_text_clip_fields(const json& clip_obj, const std::string& clip_ptr,
                               ValidatorContext& ctx) {
  validate_text_and_font_fields(clip_obj, clip_ptr, ctx);
}

void validate_text_style_params(const json& field, const std::string& ptr, ValidatorContext& ctx) {
  if (field.is_null()) return;
  if (!field.is_object()) {
    ctx.add_error(ptr, "INVALID_TEXT_STYLE", "'text_style' must be an object or null.",
                  "Provide a text style object.");
    return;
  }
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
  for (const char* bkey : {"italic", "underline"}) {
    if (const json* bf = find_field(field, bkey); bf != nullptr && !bf->is_null() && !bf->is_boolean()) {
      ctx.add_error(join_ptr(ptr, bkey), "INVALID_BOOLEAN_FIELD",
                    std::string("text_style.") + bkey + " must be a boolean or null.", "Set true or false.");
    }
  }
  if (const json* al = find_field(field, "align");
      al != nullptr && !al->is_null() && (!al->is_string() || (*al != "left" && *al != "center" && *al != "right"))) {
    ctx.add_error(join_ptr(ptr, "align"), "INVALID_TEXT_ALIGN",
                  "text_style.align must be \"left\", \"center\", or \"right\".", "Set \"align\": \"center\".");
  }
  for (const char* ckey : {"color", "stroke_color", "shadow_color", "background_color"}) {
    if (const json* cf = find_field(field, ckey); cf != nullptr && !cf->is_null()) {
      const bool allow_empty = (std::string_view(ckey) == "background_color");
      if (!cf->is_string() || (!(allow_empty && cf->get<std::string>().empty()) && !is_valid_hex_color(cf->get<std::string>()))) {
        ctx.add_error(join_ptr(ptr, ckey), "INVALID_TEXT_COLOR",
                      std::string("text_style.") + ckey + " must be #RRGGBB or #RRGGBBAA.",
                      "Use hex color format such as \"#FFFFFFFF\".");
      }
    }
  }
  struct NumRule { const char* key; bool non_neg; bool pos; };
  constexpr std::array<NumRule, 9> kNumRules = {{
      {"line_height", false, true}, {"letter_spacing", false, false}, {"stroke_width", true, false},
      {"shadow_offset_x", false, false}, {"shadow_offset_y", false, false}, {"shadow_blur", true, false},
      {"background_radius", true, false}, {"background_padding", true, false}, {"reference_white_nits", false, true},
  }};
  for (const NumRule& r : kNumRules) {
    const json* nf = find_field(field, r.key);
    if (nf != nullptr && !nf->is_null() &&
        (!nf->is_number() || !std::isfinite(nf->get<double>()) || (r.pos && nf->get<double>() <= 0.0) ||
         (r.non_neg && nf->get<double>() < 0.0))) {
      ctx.add_error(join_ptr(ptr, r.key), "INVALID_TEXT_STYLE_NUMBER",
                    std::string("text_style.") + r.key + " must be a valid finite number.",
                    "Provide a valid numeric value.");
    }
  }
}

}  // namespace yacut::draft::validator_detail
