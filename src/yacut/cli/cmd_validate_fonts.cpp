// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "cli_internal.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yacut/core/platform/atomic_file.hpp"
#include "yacut/draft/draft_path.hpp"
#include "yacut/text/font_registry.hpp"
#include "yacut/text/subtitle_codec.hpp"
#include "yacut/text/utf_utils.hpp"

namespace yacut::cli {
namespace {

std::string escape_ptr_token(std::string_view token) {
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

std::string format_codepoint_hex(char32_t cp) {
  std::ostringstream oss;
  oss << "U+" << std::uppercase << std::hex << std::setw(cp > 0xFFFFU ? 6 : 4) << std::setfill('0')
      << static_cast<std::uint32_t>(cp);
  return oss.str();
}

bool is_ignorable_for_glyph_coverage(char32_t cp) noexcept {
  if (cp <= 0x20U || (cp >= 0x7FU && cp <= 0xA0U)) return true;
  if (cp == 0x00ADU || cp == 0x061CU || cp == 0x180EU || cp == 0x2028U || cp == 0x2029U ||
      cp == 0x202FU || cp == 0x205FU || cp == 0x3000U || cp == 0xFEFFU) {
    return true;
  }
  if ((cp >= 0x2000U && cp <= 0x200FU) || (cp >= 0x202AU && cp <= 0x202EU) ||
      (cp >= 0x2060U && cp <= 0x206FU) || (cp >= 0xFE00U && cp <= 0xFE0FU) ||
      (cp >= 0xE0100U && cp <= 0xE01EFU)) {
    return true;
  }
  return false;
}

struct GlyphResolutionSummary {
  std::size_t missing_count = 0;
  char32_t first_cp = 0;
  std::size_t system_fallback_count = 0;
  std::vector<std::string> system_families;
};

void accumulate_glyph_coverage(const text::FontRegistrySnapshot& snap, std::string_view utf8_text,
                               const draft::TextStyleParams& eff_style,
                               const std::vector<draft::TextSpan>& spans,
                               GlyphResolutionSummary& summary) {
  const auto decoded =
      text::normalize_and_decode_utf32(utf8_text, text::UtfDecodeMode::replace_invalid);
  if (!decoded) return;
  const std::u32string& cps = decoded.value().codepoints;
  for (std::size_t idx = 0; idx < cps.size(); ++idx) {
    const char32_t cp = cps[idx];
    if (is_ignorable_for_glyph_coverage(cp)) {
      continue;
    }
    text::FontResolveRequest req{};
    req.clip_font_asset_id = eff_style.font_asset_id;
    req.font_family = eff_style.font_family;
    req.font_weight = eff_style.font_weight;
    req.italic = eff_style.italic;
    for (const draft::TextSpan& sp : spans) {
      if (idx >= sp.start && idx < sp.end) {
        if (sp.font_asset_id.has_value()) {
          req.span_font_asset_id = *sp.font_asset_id;
        }
        if (sp.font_family.has_value() && !sp.font_family->empty()) {
          req.font_family = *sp.font_family;
        }
        if (sp.font_weight.has_value()) {
          req.font_weight = *sp.font_weight;
        }
        if (sp.italic.has_value()) {
          req.italic = *sp.italic;
        }
      }
    }
    const std::size_t cluster_len =
        (idx + 1U < cps.size() && (cps[idx + 1U] == 0xFE0EU || cps[idx + 1U] == 0xFE0FU)) ? 2U
                                                                                           : 1U;
    const text::FontResolveResult res =
        snap.resolve_grapheme(std::u32string_view(&cps[idx], cluster_len), req);
    if (res.missing_glyph || !res.face) {
      if (summary.missing_count == 0U) {
        summary.first_cp = cp;
      }
      ++summary.missing_count;
    } else if (res.source == text::FontSourceKind::system_fallback) {
      ++summary.system_fallback_count;
      const std::string& fam = res.face.metadata().family_name;
      const std::string label = fam.empty() ? res.face.metadata().postscript_name : fam;
      if (!label.empty() &&
          std::find(summary.system_families.begin(), summary.system_families.end(), label) ==
              summary.system_families.end()) {
        summary.system_families.push_back(label);
      }
    }
  }
}

void push_font_error(json& issues, json& errors, const std::string& path, const char* code,
                     const std::string& message, const std::string& hint) {
  json item = {
      {"severity", "error"},
      {"path", path},
      {"code", code},
      {"message", message},
      {"hint", hint},
  };
  issues.push_back(item);
  errors.push_back(std::move(item));
}

void push_font_warning(json& issues, json& warnings, const std::string& path, const char* code,
                       const std::string& message, const std::string& hint) {
  json item = {
      {"severity", "warning"},
      {"path", path},
      {"code", code},
      {"message", message},
      {"hint", hint},
  };
  issues.push_back(item);
  warnings.push_back(std::move(item));
}

std::string join_family_list(const std::vector<std::string>& families) {
  if (families.empty()) return "OS system font";
  std::ostringstream oss;
  for (std::size_t i = 0; i < families.size(); ++i) {
    if (i > 0U) oss << ", ";
    oss << '\'' << families[i] << '\'';
  }
  return oss.str();
}

}  // namespace

void validate_bundled_font_glyphs(std::string_view raw_draft_json, const draft::DraftDocument& doc,
                                  const std::string& resource_root, bool check_burn_in_subtitles,
                                  bool strict_portable, const editor::EditorConfig& editor_cfg,
                                  json& issues, json& errors, json& warnings) {
  if (!doc.media || !doc.topology) {
    return;
  }

  const draft::PathResolver resolver(resource_root);
  const text::FontDiscoveryMode mode = strict_portable
                                           ? text::FontDiscoveryMode::bundled_only
                                           : editor_cfg.font_discovery_mode;
  text::FontRegistry font_reg(mode);
  if (!strict_portable && editor_cfg.enable_bundled_default_fonts) {
    static_cast<void>(font_reg.register_bundled_default_fonts(editor_cfg.bundled_fonts_dir));
  }

  std::vector<std::pair<std::string, std::uint32_t>> registered_fonts;
  for (const auto& [asset_id, asset] : doc.media->assets) {
    if (asset.kind != draft::AssetKind::font || asset.path.empty()) {
      continue;
    }
    const auto resolved = resolver.resolve(asset.path);
    if (!resolved) {
      continue;
    }
    std::error_code ec;
    if (!std::filesystem::exists(core::utf8_to_path(resolved.value()), ec) || ec) {
      continue;
    }
    if (font_reg.register_font_path(asset_id, resolved.value(), asset.face_index).ok()) {
      registered_fonts.emplace_back(asset_id, asset.face_index);
    }
  }

  if (strict_portable && registered_fonts.empty()) {
    // MISSING_FONT_ASSET was already emitted by schema validation under require_bundled_fonts.
    return;
  }

  const text::FontRegistrySnapshot snap = font_reg.clone_snapshot();
  std::size_t broken_font_assets = 0;
  for (const auto& [font_id, face_idx] : registered_fonts) {
    const auto face = snap.load_or_get(font_id, face_idx);
    if (!face) {
      ++broken_font_assets;
      push_font_error(issues, errors, "/assets/" + escape_ptr_token(font_id) + "/path",
                      "INVALID_FONT_FILE",
                      "Failed to load font asset '" + font_id + "' via FreeType/HarfBuzz.",
                      "Provide a valid .ttf, .otf, .ttc, .otc, or .woff font file.");
    }
  }
  if (!registered_fonts.empty() && broken_font_assets == registered_fonts.size() &&
      strict_portable) {
    return;
  }

  // Build JSON Pointer lookup by (track_id) and (track_id + "\0" + clip_id) from raw JSON order.
  std::unordered_map<std::string, std::string> track_ptrs;
  std::unordered_map<std::string, std::string> clip_ptrs;
  const json raw = json::parse(raw_draft_json.begin(), raw_draft_json.end(), nullptr, false);
  if (raw.is_object() && raw.contains("tracks") && raw["tracks"].is_array()) {
    const json& raw_tracks = raw["tracks"];
    for (std::size_t ti = 0; ti < raw_tracks.size(); ++ti) {
      const json& tr = raw_tracks[ti];
      if (!tr.is_object() || !tr.contains("id") || !tr["id"].is_string()) continue;
      const std::string tid = tr["id"].get<std::string>();
      const std::string tptr = "/tracks/" + std::to_string(ti);
      track_ptrs.emplace(tid, tptr);
      if (tr.contains("clips") && tr["clips"].is_array()) {
        const json& raw_clips = tr["clips"];
        for (std::size_t ci = 0; ci < raw_clips.size(); ++ci) {
          const json& cl = raw_clips[ci];
          if (!cl.is_object() || !cl.contains("id") || !cl["id"].is_string()) continue;
          std::string key = tid;
          key.push_back('\0');
          key.append(cl["id"].get<std::string>());
          clip_ptrs.emplace(std::move(key), tptr + "/clips/" + std::to_string(ci));
        }
      }
    }
  }

  const draft::DraftParams empty_params{};
  const draft::DraftParams& params = doc.params ? *doc.params : empty_params;

  constexpr const char* kMissingGlyphHint =
      "Available fonts (draft assets + bundled OFL defaults + OS system fonts) lack glyphs for "
      "this text and would render tofu boxes. Declare a font covering these characters in "
      "\"assets\" with \"kind\": \"font\" and bind \"font_asset\".";
  constexpr const char* kSystemFallbackHint =
      "Local OS font rendering is permitted on this machine, but layout or commercial licensing "
      "depends on the user's installed system font. Bundle an open-source SIL OFL-1.1 font in "
      "\"assets\" (kind: \"font\") if cross-OS determinism or commercial redistribution certainty "
      "is required.";

  for (const draft::DraftTrack& track : doc.topology->tracks) {
    const bool is_video = (track.kind == draft::TrackKind::video);
    const bool is_sub = (track.kind == draft::TrackKind::subtitle);
    if (!is_video && !(is_sub && check_burn_in_subtitles)) {
      continue;
    }

    const draft::DraftTrackParams& tp = params.track_params(track.id);
    const auto tptr_it = track_ptrs.find(track.id);
    const std::string track_ptr =
        (tptr_it != track_ptrs.end()) ? tptr_it->second : ("/tracks/" + escape_ptr_token(track.id));

    for (const draft::DraftClip& clip : track.clips) {
      if (clip.kind != draft::ClipKind::text) {
        continue;
      }
      const draft::DraftClipParams& cp = params.clip_params(track.id, clip.id);
      const draft::TextStyleParams eff =
          draft::resolve_text_style(tp.text_style, &clip, cp.text_style);

      GlyphResolutionSummary summary{};
      if (!eff.text.empty()) {
        accumulate_glyph_coverage(snap, eff.text, eff, cp.text_style.spans, summary);
      } else {
        for (const draft::DraftSubtitleWord& w : clip.words) {
          accumulate_glyph_coverage(snap, w.text, eff, {}, summary);
        }
      }

      std::string key = track.id;
      key.push_back('\0');
      key.append(clip.id);
      const auto cptr_it = clip_ptrs.find(key);
      const std::string cptr = (cptr_it != clip_ptrs.end())
                                   ? (cptr_it->second + "/text")
                                   : (track_ptr + "/clips/" + escape_ptr_token(clip.id));

      if (summary.missing_count > 0U) {
        const std::string sample =
            text::encode_utf32_to_utf8(std::u32string_view(&summary.first_cp, 1U));
        const std::string hex = format_codepoint_hex(summary.first_cp);
        std::ostringstream msg;
        msg << "No available font covers " << summary.missing_count << " character(s) in clip '"
            << clip.id << "' (first missing: '" << sample << "' " << hex
            << "); affected characters would render as tofu boxes.";
        push_font_error(issues, errors, cptr, "FONT_MISSING_GLYPHS", msg.str(), kMissingGlyphHint);
      } else if (summary.system_fallback_count > 0U) {
        std::ostringstream msg;
        msg << "Clip '" << clip.id << "' resolved " << summary.system_fallback_count
            << " character(s) via OS system font fallback ("
            << join_family_list(summary.system_families) << ").";
        push_font_warning(issues, warnings, cptr, "system_font_fallback_used", msg.str(),
                          kSystemFallbackHint);
      }
    }

    if (is_sub && !track.asset_id.empty()) {
      const auto ait = doc.media->assets.find(track.asset_id);
      if (ait == doc.media->assets.end() || ait->second.path.empty()) {
        continue;
      }
      const auto resolved_sub = resolver.resolve(ait->second.path);
      if (!resolved_sub) {
        continue;
      }
      std::string sub_err;
      const auto raw_sub = read_text_file(resolved_sub.value(), sub_err);
      if (!raw_sub.has_value()) {
        continue;
      }
      const auto parsed_sub =
          text::parse_subtitle(*raw_sub, text::SubtitleFormat::unknown, {}, resolved_sub.value());
      if (!parsed_sub) {
        continue;
      }
      const draft::TextStyleParams eff =
          draft::resolve_text_style(tp.text_style, nullptr, draft::TextStyleOverride{});
      GlyphResolutionSummary summary{};
      for (const text::SubtitleCue& cue : parsed_sub.value().document.cues) {
        accumulate_glyph_coverage(snap, cue.text, eff, {}, summary);
      }
      if (summary.missing_count > 0U) {
        const std::string sample =
            text::encode_utf32_to_utf8(std::u32string_view(&summary.first_cp, 1U));
        const std::string hex = format_codepoint_hex(summary.first_cp);
        std::ostringstream msg;
        msg << "No available font covers " << summary.missing_count
            << " character(s) in subtitle asset '" << track.asset_id << "' (first missing: '"
            << sample << "' " << hex << "); burned-in subtitles would render as tofu boxes.";
        push_font_error(issues, errors, track_ptr + "/asset", "FONT_MISSING_GLYPHS", msg.str(),
                        kMissingGlyphHint);
      } else if (summary.system_fallback_count > 0U) {
        std::ostringstream msg;
        msg << "Subtitle track '" << track.id << "' resolved " << summary.system_fallback_count
            << " character(s) via OS system font fallback ("
            << join_family_list(summary.system_families) << ").";
        push_font_warning(issues, warnings, track_ptr + "/asset", "system_font_fallback_used",
                          msg.str(), kSystemFallbackHint);
      }
    }
  }
}

}  // namespace yacut::cli
