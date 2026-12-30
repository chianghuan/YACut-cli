// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/draft/draft_validator_internal.hpp"

#include <array>
#include <cctype>
#include <cstddef>
#include <string>
#include <string_view>

#include "yacut/core/font_family_utils.hpp"

namespace yacut::draft::validator_detail {
namespace {

struct FontRule {
  std::string_view key;
  std::string_view suggestion;
};

constexpr std::string_view kSansCjk = "Noto Sans CJK SC (OFL-1.1)";
constexpr std::string_view kSerifCjk = "Noto Serif CJK SC (OFL-1.1)";
constexpr std::string_view kWenKai = "LXGW WenKai (OFL-1.1)";
constexpr std::string_view kLatinSans = "Inter (OFL-1.1) or Roboto (Apache-2.0)";
constexpr std::string_view kMono = "JetBrains Mono (OFL-1.1) or Sarasa Gothic (OFL-1.1)";
constexpr std::string_view kEmoji = "Noto Color Emoji (OFL-1.1)";
constexpr std::string_view kSerifLatin = "Noto Serif (OFL-1.1) or Noto Serif CJK (OFL-1.1)";

// §4 Table C + §5.3: High-risk proprietary / OS fonts (normalized lowercase names).
constexpr std::array<FontRule, 42> kTableCExact = {{
    {"microsoft yahei", kSansCjk}, {"microsoft yahei ui", kSansCjk},
    {"\xe5\xbe\xae\xe8\xbd\xaf\xe9\x9b\x85\xe9\xbb\x91", kSansCjk},
    {"pingfang", kSansCjk}, {"\xe8\x8b\xb9\xe6\x96\xb9", kSansCjk},
    {"simsun", kSerifCjk}, {"nsimsun", kSerifCjk}, {"\xe5\xae\x8b\xe4\xbd\x93", kSerifCjk},
    {"simhei", kSansCjk}, {"\xe9\xbb\x91\xe4\xbd\x93", kSansCjk},
    {"kaiti", kWenKai}, {"\xe6\xa5\xb7\xe4\xbd\x93", kWenKai},
    {"fangsong", kSerifCjk}, {"\xe4\xbb\xbf\xe5\xae\x8b", kSerifCjk},
    {"stheiti", kSansCjk}, {"stsong", kSerifCjk}, {"stkaiti", kWenKai}, {"stfangsong", kSerifCjk},
    {"arial", kLatinSans}, {"helvetica", kLatinSans}, {"helvetica neue", kLatinSans},
    {"futura", kLatinSans}, {"gotham", kLatinSans}, {"din", kLatinSans},
    {"hiragino sans gb", kSansCjk}, {"dengxian", kSansCjk}, {"\xe7\xad\x89\xe7\xba\xbf", kSansCjk},
    {"yu gothic", kSansCjk}, {"meiryo", kSansCjk}, {"malgun gothic", kSansCjk},
    {"segoe ui", kLatinSans}, {"sf pro", kLatinSans}, {"sf pro display", kLatinSans},
    {"sf pro text", kLatinSans}, {"calibri", kLatinSans}, {"consolas", kMono},
    {"sf mono", kMono}, {"times new roman", kSerifLatin},
    {"apple color emoji", kEmoji}, {"segoe ui emoji", kEmoji},
    {"monotype", kLatinSans}, {"dynafont", kSansCjk},
}};

// §5.3 Commercial foundry prefixes (Table C).
constexpr std::array<FontRule, 12> kTableCPrefixes = {{
    {"\xe6\x96\xb9\xe6\xad\xa3", kSansCjk},
    {"\xe6\xb1\x89\xe4\xbb\xaa", kSansCjk},
    {"\xe5\x8d\x8e\xe5\xba\xb7", kSansCjk},
    {"\xe9\x80\xa0\xe5\xad\x97\xe5\xb7\xa5\xe6\x88\xbf", kSansCjk},
    {"\xe6\x96\x87\xe9\xbc\x8e", kSerifCjk},
    {"hanyi", kSansCjk}, {"dynafont", kSansCjk}, {"futura ", kLatinSans},
    {"gotham ", kLatinSans}, {"din ", kLatinSans}, {"dinpro", kLatinSans}, {"dinnext", kLatinSans},
}};

// §5.3 Known proprietary OS font filename stems (lowercased without extension).
constexpr std::array<FontRule, 26> kTableCFileStems = {{
    {"msyh", kSansCjk}, {"msyhbd", kSansCjk}, {"msyhl", kSansCjk},
    {"pingfang", kSansCjk}, {"simsun", kSerifCjk}, {"simsunb", kSerifCjk},
    {"simhei", kSansCjk}, {"simkai", kWenKai}, {"simfang", kSerifCjk},
    {"stheiti", kSansCjk}, {"stsong", kSerifCjk}, {"stkaiti", kWenKai}, {"stfangsong", kSerifCjk},
    {"arial", kLatinSans}, {"arialbd", kLatinSans}, {"ariali", kLatinSans}, {"arialbi", kLatinSans},
    {"times", kSerifLatin}, {"timesbd", kSerifLatin}, {"calibri", kLatinSans},
    {"consola", kMono}, {"segoeui", kLatinSans}, {"seguiemj", kEmoji},
    {"deng", kSansCjk}, {"meiryo", kSansCjk}, {"malgun", kSansCjk},
}};

// §4 Table B + §5.3: Vendor free-commercial but redistribution-restricted fonts.
constexpr std::array<std::string_view, 10> kTableBPrefixes = {
    "alibaba puhuiti",
    "\xe9\x98\xbf\xe9\x87\x8c\xe5\xb7\xb4\xe5\xb7\xb4\xe6\x99\xae\xe6\x83\xa0\xe4\xbd\x93",
    "harmonyos sans",
    "\xe9\xb8\xbf\xe8\x92\x99\xe9\xbb\x91\xe4\xbd\x93",
    "misans",
    "oppo sans",
    "vivo sans",
    "honor sans",
    "zcool",
    "\xe7\xab\x99\xe9\x85\xb7",
};

constexpr std::array<std::string_view, 14> kStripSuffixes = {
    "regular", "bold", "italic", "oblique", "medium", "semibold", "light",
    "thin", "black", "mt", "psmt", "sc", "tc", "hk",
};

std::string ascii_lower(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (const char ch : s) {
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  return out;
}

std::string normalize_font_family(std::string_view raw) {
  std::string norm;
  norm.reserve(raw.size());
  bool prev_space = true;
  for (const char ch : raw) {
    const unsigned char uch = static_cast<unsigned char>(ch);
    if (ch == '-' || ch == '_' || std::isspace(uch) != 0) {
      if (!prev_space) {
        norm.push_back(' ');
        prev_space = true;
      }
    } else {
      norm.push_back(static_cast<char>(std::tolower(uch)));
      prev_space = false;
    }
  }
  if (!norm.empty() && norm.back() == ' ') norm.pop_back();

  bool stripped = true;
  while (stripped && !norm.empty()) {
    stripped = false;
    for (const std::string_view suf : kStripSuffixes) {
      if (norm.size() > suf.size() + 1U && norm.ends_with(suf) &&
          norm[norm.size() - suf.size() - 1U] == ' ') {
        norm.resize(norm.size() - suf.size() - 1U);
        stripped = true;
        break;
      }
      if (norm.size() > suf.size() + 2U && (suf == "mt" || suf == "psmt") && norm.ends_with(suf)) {
        norm.resize(norm.size() - suf.size());
        stripped = true;
        break;
      }
    }
  }
  return norm;
}

bool starts_with_foundry_abbrev(std::string_view raw, std::string_view norm) {
  if (raw.size() >= 4U &&
      ((raw[0] == 'F' && raw[1] == 'Z') || (raw[0] == 'H' && raw[1] == 'Y') ||
       (raw[0] == 'D' && raw[1] == 'F')) &&
      std::isupper(static_cast<unsigned char>(raw[2])) != 0) {
    return true;
  }
  return norm.starts_with("fz ") || norm.starts_with("hy ") || norm.starts_with("df ");
}

std::string_view match_table_c(std::string_view raw) {
  const std::string norm = normalize_font_family(raw);
  if (norm.empty()) return {};
  for (const auto& r : kTableCExact) {
    if (norm == r.key) return r.suggestion;
  }
  for (const auto& r : kTableCPrefixes) {
    if (norm.starts_with(r.key)) return r.suggestion;
  }
  if (starts_with_foundry_abbrev(raw, norm)) return kSansCjk;
  return {};
}

std::string_view match_table_c_stem(std::string_view path_str) {
  const std::size_t slash = path_str.find_last_of("/\\");
  std::string_view fname = (slash == std::string_view::npos) ? path_str : path_str.substr(slash + 1U);
  const std::size_t dot = fname.find_last_of('.');
  std::string_view stem = (dot == std::string_view::npos) ? fname : fname.substr(0U, dot);
  const std::string low_stem = ascii_lower(stem);
  for (const auto& r : kTableCFileStems) {
    if (low_stem == r.key) return r.suggestion;
  }
  return match_table_c(stem);
}

bool match_table_b(std::string_view raw) {
  const std::string norm = normalize_font_family(raw);
  if (norm.empty()) return false;
  for (const std::string_view prefix : kTableBPrefixes) {
    if (norm == prefix || norm.starts_with(prefix)) return true;
  }
  return false;
}

}  // namespace

// §8.4 Strict UTF-8 validation matching normalize_and_decode_utf32(strict).
bool validate_strict_utf8(std::string_view s) noexcept {
  std::size_t i = 0;
  if (s.size() >= 3U && static_cast<unsigned char>(s[0]) == 0xEFU &&
      static_cast<unsigned char>(s[1]) == 0xBBU && static_cast<unsigned char>(s[2]) == 0xBFU) {
    i = 3U;
  }
  while (i < s.size()) {
    const unsigned char b0 = static_cast<unsigned char>(s[i]);
    if (b0 == 0x00U) return false;
    if (b0 <= 0x7FU) {
      ++i;
      continue;
    }
    if (b0 >= 0xC2U && b0 <= 0xDFU) {
      if (i + 1U >= s.size()) return false;
      if ((static_cast<unsigned char>(s[i + 1U]) & 0xC0U) != 0x80U) return false;
      i += 2U;
      continue;
    }
    if (b0 >= 0xE0U && b0 <= 0xEFU) {
      if (i + 2U >= s.size()) return false;
      const unsigned char b1 = static_cast<unsigned char>(s[i + 1U]);
      const unsigned char b2 = static_cast<unsigned char>(s[i + 2U]);
      if ((b1 & 0xC0U) != 0x80U || (b2 & 0xC0U) != 0x80U) return false;
      if (b0 == 0xE0U && b1 < 0xA0U) return false;
      if (b0 == 0xEDU && b1 >= 0xA0U) return false;
      i += 3U;
      continue;
    }
    if (b0 >= 0xF0U && b0 <= 0xF4U) {
      if (i + 3U >= s.size()) return false;
      const unsigned char b1 = static_cast<unsigned char>(s[i + 1U]);
      const unsigned char b2 = static_cast<unsigned char>(s[i + 2U]);
      const unsigned char b3 = static_cast<unsigned char>(s[i + 3U]);
      if ((b1 & 0xC0U) != 0x80U || (b2 & 0xC0U) != 0x80U || (b3 & 0xC0U) != 0x80U) return false;
      if (b0 == 0xF0U && b1 < 0x90U) return false;
      if (b0 == 0xF4U && b1 >= 0x90U) return false;
      i += 4U;
      continue;
    }
    return false;
  }
  return true;
}

void emit_font_license_warnings(const std::string& label_name, const std::string& path_str,
                                bool has_font_asset, bool license_ack, const std::string& ptr,
                                ValidatorContext& ctx) {
  if (!label_name.empty() && core::is_generic_css_font_family(label_name)) return;

  std::string_view table_c_sugg = match_table_c(label_name);
  if (table_c_sugg.empty() && !path_str.empty()) {
    table_c_sugg = match_table_c_stem(path_str);
  }
  const bool is_table_b = match_table_b(label_name) ||
                          (!path_str.empty() && match_table_b(path_str));

  if (!has_font_asset && !label_name.empty()) {
    std::string hint =
        "Bundle a font file in L3 assets (kind: \"font\") and reference it via 'font_asset'.";
    if (!table_c_sugg.empty()) {
      hint.append(" Suggested open-source alternative: ").append(table_c_sugg).push_back('.');
    }
    ctx.add_warning(ptr, "font_not_bundled",
                    "Font family '" + label_name +
                        "' is referenced without a bundled L3 'font_asset'; layout may drift "
                        "across OS or headless Linux environments.",
                    std::move(hint));
  }
  if (!table_c_sugg.empty() && !(has_font_asset && license_ack)) {
    ctx.add_warning(ptr, "font_license_warning",
                    "Font '" + (label_name.empty() ? path_str : label_name) +
                        "' is a proprietary OS/commercial font with commercial distribution or "
                        "bundling restrictions.",
                    "Replace with an open-source Table A font: " + std::string(table_c_sugg) +
                        ", or set \"license_ack\": true on the L3 font asset if licensed.");
  }
  if (is_table_b) {
    ctx.add_warning(ptr, "font_redistribution_restricted",
                    "Font '" + (label_name.empty() ? path_str : label_name) +
                        "' is a Table B vendor free-commercial font with redistribution "
                        "restrictions (do not bundle in software or embed in MKV).",
                    "Keep as an external user-provided L3 asset or switch to an OFL-1.1 font.");
  }
}

void validate_font_asset_ref(const json& obj, const std::string& base_ptr, bool& out_has_font_asset,
                             bool& out_license_ack, ValidatorContext& ctx) {
  const json* fa = find_field(obj, "font_asset");
  const json* fai = find_field(obj, "font_asset_id");
  const bool has_fa = (fa != nullptr && !fa->is_null());
  const bool has_fai = (fai != nullptr && !fai->is_null());
  if (has_fa && has_fai) {
    ctx.add_error(join_ptr(base_ptr, "font_asset_id"), "CONFLICTING_FONT_ASSET_FIELD",
                  "Both 'font_asset' and deprecated alias 'font_asset_id' are set.",
                  "Remove 'font_asset_id' and use canonical 'font_asset'.");
  }
  const json* active = has_fa ? fa : (has_fai ? fai : nullptr);
  const char* key = has_fa ? "font_asset" : "font_asset_id";
  if (active == nullptr) return;

  const std::string fa_ptr = join_ptr(base_ptr, key);
  if (!active->is_string() || active->get<std::string>().empty()) {
    ctx.add_error(fa_ptr, "INVALID_FONT_ASSET",
                  std::string("'") + key + "' must be a non-empty string referencing an L3 font asset.",
                  "Declare a font asset in top-level \"assets\" with \"kind\": \"font\".");
    return;
  }
  out_has_font_asset = true;
  const std::string ref = active->get<std::string>();
  if (ctx.declared_assets.count(ref) == 0U) {
    ctx.add_error(fa_ptr, "DANGLING_ASSET_REF", "References undeclared font asset '" + ref + "'.",
                  "Declare '" + ref + "' under top-level \"assets\" with \"kind\": \"font\".");
  } else if (const auto it = ctx.asset_kinds.find(ref);
             it != ctx.asset_kinds.end() && it->second != AssetKind::font) {
    ctx.add_error(fa_ptr, "ASSET_KIND_MISMATCH",
                  "Referenced asset '" + ref + "' must be declared with kind \"font\".",
                  "Set \"kind\": \"font\" on asset '" + ref + "'.");
  } else if (const auto ack_it = ctx.asset_license_ack.find(ref);
             ack_it != ctx.asset_license_ack.end() && ack_it->second) {
    out_license_ack = true;
  }
}

void validate_text_and_font_fields(const json& obj, const std::string& base_ptr,
                                   ValidatorContext& ctx) {
  if (const json* tf = find_field(obj, "text"); tf != nullptr && !tf->is_null()) {
    const std::string t_ptr = join_ptr(base_ptr, "text");
    if (!tf->is_string()) {
      ctx.add_error(t_ptr, "INVALID_TEXT_CONTENT", "'text' must be a UTF-8 string.",
                    "Provide UTF-8 text.");
    } else if (!validate_strict_utf8(tf->get<std::string>())) {
      ctx.add_error(t_ptr, "INVALID_UTF8",
                    "'text' contains invalid UTF-8 sequences, surrogates, or U+0000.",
                    "Encode text as valid UTF-8 without embedded NUL characters.");
    }
  }
  bool has_font_asset = false;
  bool license_ack = false;
  validate_font_asset_ref(obj, base_ptr, has_font_asset, license_ack, ctx);
  if (const json* ff = find_field(obj, "font_family"); ff != nullptr && !ff->is_null()) {
    const std::string ff_ptr = join_ptr(base_ptr, "font_family");
    if (!ff->is_string()) {
      ctx.add_error(ff_ptr, "INVALID_FONT_FAMILY", "'font_family' must be a string.",
                    "Provide a font family name string.");
    } else {
      emit_font_license_warnings(ff->get<std::string>(), {}, has_font_asset, license_ack, ff_ptr,
                                 ctx);
    }
  }
}

void validate_asset_text_fields(const json& val, const std::string& asset_id,
                                const std::string& path_str, const std::string& entry_ptr,
                                ValidatorContext& ctx) {
  AssetKind kind = AssetKind::media;
  if (const json* kf = find_field(val, "kind"); kf != nullptr && !kf->is_null()) {
    const std::string k_ptr = join_ptr(entry_ptr, "kind");
    if (!kf->is_string()) {
      ctx.add_error(k_ptr, "INVALID_ASSET_KIND", "Asset 'kind' must be a string.",
                    "Use \"media\", \"font\", \"subtitle\", \"vector\", or \"inline_effect\".");
    } else if (const std::string k = kf->get<std::string>(); k == "font") {
      kind = AssetKind::font;
    } else if (k == "subtitle") {
      kind = AssetKind::subtitle;
    } else if (k == "vector") {
      kind = AssetKind::vector;
    } else if (k == "inline_effect") {
      kind = AssetKind::inline_effect;
    } else if (k != "media") {
      ctx.add_error(k_ptr, "INVALID_ASSET_KIND", "Unknown asset kind '" + k + "'.",
                    "Use \"media\", \"font\", \"subtitle\", \"vector\", or \"inline_effect\".");
    }
  }
  ctx.asset_kinds[asset_id] = kind;

  std::string font_family;
  if (const json* ff = find_field(val, "font_family"); ff != nullptr && !ff->is_null()) {
    if (!ff->is_string()) {
      ctx.add_error(join_ptr(entry_ptr, "font_family"), "INVALID_FONT_FAMILY",
                    "Asset 'font_family' must be a string.", "Provide a font family name.");
    } else {
      font_family = ff->get<std::string>();
    }
  }
  if (const json* fi = find_field(val, "face_index");
      fi != nullptr && !fi->is_null() && !is_valid_u32_non_negative(*fi)) {
    ctx.add_error(join_ptr(entry_ptr, "face_index"), "INVALID_FACE_INDEX",
                  "Asset 'face_index' must be a non-negative uint32 integer.", "Set face_index >= 0.");
  }
  bool license_ack = false;
  if (const json* la = find_field(val, "license_ack"); la != nullptr && !la->is_null()) {
    if (!la->is_boolean()) {
      ctx.add_error(join_ptr(entry_ptr, "license_ack"), "INVALID_BOOLEAN_FIELD",
                    "Asset 'license_ack' must be a boolean.", "Set true or false.");
    } else {
      license_ack = la->get<bool>();
    }
  }
  ctx.asset_license_ack[asset_id] = license_ack;

  if (const json* lang = find_field(val, "language");
      lang != nullptr && !lang->is_null() && !lang->is_string()) {
    ctx.add_error(join_ptr(entry_ptr, "language"), "INVALID_LANGUAGE_TAG",
                  "Asset 'language' must be a string.", "Use a BCP-47 tag like \"zh-Hans\".");
  }

  if (kind == AssetKind::font) {
    ++ctx.bundled_font_count;
    const std::string low_path = ascii_lower(path_str);
    if (low_path.ends_with(".woff2")) {
      ctx.add_error(join_ptr(entry_ptr, "path"), "UNSUPPORTED_FONT_FORMAT",
                    "WOFF2 font '" + path_str + "' is not supported in Phase 1B.",
                    "Convert the font to .ttf, .otf, .ttc, .otc, or .woff.");
    }
    emit_font_license_warnings(font_family, path_str, /*has_font_asset=*/true, license_ack,
                               entry_ptr, ctx);
  }
}

void validate_font_requirements(ValidatorContext& ctx) {
  if (!ctx.options.require_bundled_fonts || ctx.bundled_font_count > 0U) {
    return;
  }

  constexpr const char* kFontHint =
      "Declare at least one .ttf/.otf/.ttc font file in top-level \"assets\" with "
      "\"kind\": \"font\" (use a CJK-capable font such as Noto Sans CJK SC for Chinese text) "
      "and reference it via \"font_asset\", or omit --strict-portable to use YACut's bundled "
      "OFL default fonts (Inter + Noto Sans SC) and OS system fallback.";

  for (const auto& req : ctx.text_clip_checks) {
    const bool has_param_text =
        (!req.clip_id.empty() && ctx.clip_params_with_text.count(req.clip_id) > 0U) ||
        (!req.track_id.empty() && !req.clip_id.empty() &&
         ctx.clip_params_with_text.count(req.track_id + "/" + req.clip_id) > 0U);
    if (!req.has_text_content && !has_param_text) {
      continue;
    }
    if (req.is_video_track) {
      ctx.add_error(req.path, "MISSING_FONT_ASSET",
                    "Strict portable validation requires an explicit bundled font asset "
                    "(kind: \"font\") in top-level \"assets\" for text clips.",
                    kFontHint);
    }
  }

  for (const auto& sub : ctx.subtitle_track_checks) {
    if (!sub.has_external_asset && !sub.has_inline_text) {
      continue;
    }
    ctx.add_error(sub.path, "MISSING_FONT_ASSET",
                  "Strict portable validation requires an explicit bundled font asset "
                  "(kind: \"font\") in top-level \"assets\" for burned-in subtitle tracks.",
                  kFontHint);
  }
}

}  // namespace yacut::draft::validator_detail
