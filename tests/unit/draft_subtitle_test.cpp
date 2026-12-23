// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include "support/test_framework.hpp"
#include "yacut/draft/draft_loader.hpp"
#include "yacut/draft/draft_validator.hpp"

namespace {

using yacut::core::Status;
using yacut::draft::AssetKind;
using yacut::draft::AssetOpener;
using yacut::draft::ClipKind;
using yacut::draft::DraftChangeLevel;
using yacut::draft::DraftDocument;
using yacut::draft::DraftIdRegistry;
using yacut::draft::DraftParams;
using yacut::draft::PathResolver;
using yacut::draft::SubtitleAnchorPreset;
using yacut::draft::TextAlign;
using yacut::draft::TextBackgroundMode;
using yacut::draft::TextDirection;
using yacut::draft::TextOverflow;
using yacut::draft::TextStyleOverride;
using yacut::draft::TextStyleParams;
using yacut::draft::TextWrapMode;
using yacut::draft::TrackKind;
using yacut::draft::ValidationIssue;
using yacut::draft::ValidationReport;
using yacut::draft::ValidationSeverity;

class RecordingOpener final : public AssetOpener {
 public:
  Status open(std::string_view asset_id, std::string_view /*path*/) override {
    opened_ids.emplace_back(asset_id);
    return {};
  }
  std::vector<std::string> opened_ids;
};

bool has_issue(const ValidationReport& report, ValidationSeverity sev, std::string_view code) {
  return std::any_of(report.issues.begin(), report.issues.end(), [&](const ValidationIssue& i) {
    return i.severity == sev && i.code == code;
  });
}

const ValidationIssue* find_issue(const ValidationReport& report, std::string_view code) {
  const auto it = std::find_if(report.issues.begin(), report.issues.end(),
                               [&](const ValidationIssue& i) { return i.code == code; });
  return it == report.issues.end() ? nullptr : &*it;
}

}  // namespace

TEST(DraftSubtitle, RoundTripL3L2L1AndHotPatch) {
  constexpr std::string_view kJson = R"json({
    "version": 1,
    "canvas": {"width": 1920, "height": 1080},
    "assets": {
      "v1": "media/clip.mp4",
      "f_sans": {"path": "fonts/NotoSansCJKsc-Regular.otf", "kind": "font", "font_family": "Noto Sans CJK SC"},
      "s_zh": {"path": "subs/dialogue.srt", "kind": "subtitle", "language": "zh-Hans"}
    },
    "tracks": [
      {
        "id": "t_vid",
        "kind": "video",
        "clips": [
          {"id": "c1", "type": "video", "asset": "v1", "timeline": {"start": 0, "end": 5000}, "source": {"in": 0}},
          {"id": "title1", "type": "text", "timeline": {"start": 500, "end": 2500}, "text": "Opening Title", "font_asset": "f_sans", "font_family": "Noto Sans CJK SC"}
        ]
      },
      {
        "id": "t_sub_zh",
        "kind": "subtitle",
        "language": "zh-Hans",
        "asset": "s_zh",
        "clips": [
          {"id": "sub1", "type": "text", "timeline": {"start": 0, "end": 2000}, "text": "Hello world", "font_asset": "f_sans"}
        ]
      }
    ],
    "params": {
      "clips": {
        "sub1": {
          "y": 0.38,
          "text_style": {
            "font_size": 56,
            "font_weight": 700,
            "italic": true,
            "underline": true,
            "line_height": 1.35,
            "letter_spacing": 1.5,
            "align": "left",
            "color": "#FFF000FF",
            "stroke_color": "#111111FF",
            "stroke_width": 2.5,
            "shadow_color": "#000000AA",
            "shadow_offset_x": 2.0,
            "shadow_offset_y": 3.0,
            "shadow_blur": 4.0,
            "background_color": "#00000099",
            "background_radius": 8.0,
            "background_padding": 12.0,
            "reference_white_nits": 250.0
          }
        }
      }
    }
  })json";

  const auto parsed = yacut::draft::parse_draft(kJson);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(parsed.value().warnings.empty());

  const DraftDocument& doc = parsed.value().document;
  ASSERT_EQ(doc.media->assets.size(), 3U);
  EXPECT_EQ(doc.media->assets.at("f_sans").kind, AssetKind::font);
  EXPECT_EQ(doc.media->assets.at("f_sans").font_family, "Noto Sans CJK SC");
  EXPECT_EQ(doc.media->assets.at("s_zh").kind, AssetKind::subtitle);
  EXPECT_EQ(doc.media->assets.at("s_zh").language, "zh-Hans");

  ASSERT_EQ(doc.topology->tracks.size(), 2U);
  EXPECT_EQ(doc.topology->tracks[0].clips[1].kind, ClipKind::text);
  EXPECT_EQ(doc.topology->tracks[0].clips[1].text, "Opening Title");
  EXPECT_EQ(doc.topology->tracks[0].clips[1].font_asset_id, "f_sans");

  const auto& sub_track = doc.topology->tracks[1];
  EXPECT_EQ(sub_track.kind, TrackKind::subtitle);
  EXPECT_EQ(sub_track.language, "zh-Hans");
  EXPECT_EQ(sub_track.asset_id, "s_zh");
  ASSERT_EQ(sub_track.clips.size(), 1U);
  EXPECT_EQ(sub_track.clips[0].text, "Hello world");

  const TextStyleOverride& ts = doc.params->clip_params("t_sub_zh", "sub1").text_style;
  ASSERT_TRUE(ts.font_size.has_value());
  EXPECT_EQ(ts.font_size->constant, 56.0);
  EXPECT_EQ(ts.font_weight, std::optional<std::uint16_t>(std::uint16_t{700}));
  EXPECT_EQ(ts.italic, std::optional<bool>(true));
  EXPECT_EQ(ts.underline, std::optional<bool>(true));
  EXPECT_EQ(ts.align, std::optional<TextAlign>(TextAlign::left));
  EXPECT_EQ(ts.color, std::optional<std::string>("#FFF000FF"));
  EXPECT_EQ(ts.stroke_width, std::optional<double>(2.5));
  EXPECT_EQ(ts.background_color, std::optional<std::string>("#00000099"));
  EXPECT_EQ(ts.background_padding_x, std::optional<double>(12.0));
  EXPECT_EQ(ts.background_padding_y, std::optional<double>(12.0));
  EXPECT_EQ(ts.reference_white_nits, std::optional<double>(250.0));

  // Lossless JSON round-trip (canonical writer emits background_padding_x/y).
  const std::string serialized = yacut::draft::serialize_draft(doc, 2);
  EXPECT_TRUE(serialized.find("background_padding_x") != std::string::npos);
  EXPECT_TRUE(serialized.find("background_padding_y") != std::string::npos);
  const auto reparsed = yacut::draft::parse_draft(serialized);
  ASSERT_TRUE(reparsed.has_value());
  EXPECT_TRUE(reparsed.value().warnings.empty());
  EXPECT_EQ(reparsed.value().document, doc);

  // L1 hot patch updates text/style without changing L3/L2; null clears sparse override.
  DraftDocument patched = doc;
  auto next_params = std::make_shared<DraftParams>(*doc.params);
  std::vector<std::string> patch_warnings;
  const Status st = yacut::draft::apply_params_patch(
      *next_params, *doc.topology,
      R"json({"clips":{"sub1":{"text_style":{"text":"Updated","italic":null,"color":"#00FF00FF"}}}})json",
      &patch_warnings);
  EXPECT_TRUE(st.ok());
  EXPECT_TRUE(patch_warnings.empty());
  patched.params = next_params;
  EXPECT_EQ(yacut::draft::diff_draft_level(doc, patched), DraftChangeLevel::l1_params);
  const TextStyleOverride& pts = patched.params->clip_params("t_sub_zh", "sub1").text_style;
  EXPECT_EQ(pts.text, std::optional<std::string>("Updated"));
  EXPECT_FALSE(pts.italic.has_value());
  EXPECT_EQ(pts.color, std::optional<std::string>("#00FF00FF"));
  EXPECT_EQ(pts.font_weight, std::optional<std::uint16_t>(std::uint16_t{700}));
}

TEST(DraftSubtitle, ThreeTierCascadeSpansWordsLocalEffectsAndCompat) {
  constexpr std::string_view kJson = R"json({
    "version": 1,
    "canvas": {"width": 1920, "height": 1080},
    "assets": {
      "f_cjk": {"path": "fonts/NotoSansCJK.ttc", "kind": "font", "font_family": "Noto Sans CJK SC", "face_index": 2, "license_ack": true},
      "s_zh": {"path": "subs/zh.srt", "kind": "subtitle", "language": "zh-Hans"},
      "fx_glow": "effects/glow.yafx"
    },
    "tracks": [
      {
        "id": "v1",
        "kind": "video",
        "clips": [
          {
            "id": "title1",
            "type": "text",
            "timeline": {"start": 0, "end": 4000},
            "text": "Hello World",
            "font_asset_id": "f_cjk",
            "effects": [
              {"id": "fx_all", "asset": "fx_glow"},
              {"id": "fx_word", "asset": "fx_glow", "start": 6, "end": 11}
            ]
          }
        ]
      },
      {
        "id": "sub1",
        "kind": "subtitle",
        "language": "zh-Hans",
        "asset": "s_zh",
        "default": true,
        "forced": true,
        "sdh": true,
        "offset_ms": -250,
        "source_in_ms": 1000,
        "clips": [
          {
            "id": "q1",
            "type": "text",
            "timeline": {"start": 0, "end": 2000},
            "text": "Hi there",
            "words": [
              {"text": "Hi", "start_ms": 0, "end_ms": 400, "start": 0, "end": 2, "confidence": 0.98, "speaker_id": "SPK_0"},
              {"text": "there", "start_ms": 400, "end_ms": 900, "start": 3, "end": 8}
            ]
          }
        ]
      }
    ],
    "params": {
      "tracks": {
        "sub1": {
          "text_style": {
            "color": "#FFFF00FF",
            "italic": true,
            "strikethrough": true,
            "wrap_mode": "balanced",
            "max_lines": 2,
            "overflow": "shrink_to_fit",
            "min_font_size": 14.0,
            "direction": "rtl",
            "background_mode": "per_line",
            "background_padding": 10.0,
            "background_padding_x": 16.0,
            "animators": [
              {"preset": "fade_up", "unit": "word", "phase": "in", "duration_ms": 300, "overlap": 0.4, "easing": "ease_out"}
            ]
          },
          "subtitle_position": {
            "anchor_preset": "top_center",
            "margin_x": 0.1,
            "margin_y": 0.06,
            "offset_y": -0.02
          }
        }
      },
      "clips": {
        "q1": {
          "text_style": {
            "italic": false,
            "box_width": 0.8,
            "spans": [
              {"start": 0, "end": 2, "color": "#FF0000FF", "font_size_scale": 1.25, "strikethrough": false}
            ]
          }
        }
      }
    }
  })json";

  const auto parsed = yacut::draft::parse_draft(kJson);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(parsed.value().warnings.empty());
  const DraftDocument& doc = parsed.value().document;

  // L3 font metadata
  EXPECT_EQ(doc.media->assets.at("f_cjk").face_index, 2U);
  EXPECT_TRUE(doc.media->assets.at("f_cjk").license_ack);

  // L2 clip font_asset_id alias + local span effect
  const auto& title_clip = doc.topology->tracks[0].clips[0];
  EXPECT_EQ(title_clip.font_asset_id, "f_cjk");
  ASSERT_EQ(title_clip.effects.size(), 2U);
  EXPECT_FALSE(title_clip.effects[0].is_local_span());
  EXPECT_TRUE(title_clip.effects[1].is_local_span());
  EXPECT_EQ(title_clip.effects[1].start, std::optional<std::uint32_t>(6U));
  EXPECT_EQ(title_clip.effects[1].end, std::optional<std::uint32_t>(11U));

  // L2 subtitle track metadata + words
  const auto& sub_track = doc.topology->tracks[1];
  EXPECT_TRUE(sub_track.is_default);
  EXPECT_TRUE(sub_track.forced);
  EXPECT_TRUE(sub_track.sdh);
  EXPECT_EQ(sub_track.offset_ms, -250);
  EXPECT_EQ(sub_track.source_in_ms, 1000);
  ASSERT_EQ(sub_track.clips[0].words.size(), 2U);
  EXPECT_EQ(sub_track.clips[0].words[0].speaker_id, "SPK_0");
  EXPECT_EQ(sub_track.clips[0].words[0].confidence, std::optional<double>(0.98));

  // L1 track defaults & position + clip sparse override cascade
  const auto& tp = doc.params->track_params("sub1");
  EXPECT_EQ(tp.text_style.color, "#FFFF00FF");
  EXPECT_EQ(tp.text_style.wrap_mode, TextWrapMode::balanced);
  EXPECT_EQ(tp.text_style.overflow, TextOverflow::shrink_to_fit);
  EXPECT_EQ(tp.text_style.direction, TextDirection::rtl);
  EXPECT_EQ(tp.text_style.background_mode, TextBackgroundMode::per_line);
  EXPECT_EQ(tp.text_style.background_padding_x, 16.0);
  EXPECT_EQ(tp.text_style.background_padding_y, 10.0);
  ASSERT_EQ(tp.text_style.animators.size(), 1U);
  EXPECT_EQ(tp.text_style.animators[0].preset, "fade_up");
  EXPECT_EQ(tp.subtitle_position.anchor_preset, SubtitleAnchorPreset::top_center);

  // Cascade: track yellow+italic -> clip explicit italic=false overrides track, inherits yellow!
  const TextStyleParams resolved = yacut::draft::resolve_text_style(
      tp.text_style, &sub_track.clips[0], doc.params->clip_params("sub1", "q1").text_style);
  EXPECT_EQ(resolved.text, "Hi there");
  EXPECT_EQ(resolved.color, "#FFFF00FF");
  EXPECT_FALSE(resolved.italic);
  EXPECT_TRUE(resolved.strikethrough);
  EXPECT_EQ(resolved.box_width, 0.8);

  // Canonical serialization emits "font_asset" (not "font_asset_id") and lossless round-trips.
  const std::string serialized = yacut::draft::serialize_draft(doc, 2);
  EXPECT_TRUE(serialized.find("\"font_asset\"") != std::string::npos);
  EXPECT_TRUE(serialized.find("\"font_asset_id\"") == std::string::npos);
  const auto reparsed = yacut::draft::parse_draft(serialized);
  ASSERT_TRUE(reparsed.has_value());
  EXPECT_EQ(reparsed.value().document, doc);

  // Canonical pruning: clearing all clip overrides removes clip entry from params.clips.
  auto cleared_params = std::make_shared<DraftParams>(*doc.params);
  const Status st = yacut::draft::apply_params_patch(
      *cleared_params, *doc.topology, R"json({"clips":{"q1":{"text_style":null}}})json");
  EXPECT_TRUE(st.ok());
  EXPECT_EQ(cleared_params->clips.count(std::make_pair(std::string("sub1"), std::string("q1"))), 0U);
}

TEST(DraftSubtitle, CompileDraftSkipsMediaOpenerForFontAndSubtitleAssets) {
  constexpr std::string_view kJson = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {
      "v1": "media/clip.mp4",
      "f_inter": {"path": "fonts/Inter-Regular.ttf", "kind": "font", "font_family": "Inter"},
      "s_en": {"path": "subs/en.vtt", "kind": "subtitle", "language": "en"}
    },
    "tracks": [
      {
        "id": "v_main",
        "kind": "video",
        "clips": [
          {"id": "c1", "type": "video", "asset": "v1", "timeline": {"start": 0, "end": 3000}, "source": {"in": 0}}
        ]
      },
      {
        "id": "sub_en",
        "kind": "subtitle",
        "language": "en",
        "clips": [
          {"id": "q1", "type": "text", "timeline": {"start": 0, "end": 1500}, "text": "Hi", "font_asset": "f_inter"}
        ]
      }
    ]
  })json";

  RecordingOpener opener;
  PathResolver paths("e:/project");
  DraftIdRegistry registry;
  const auto loaded = yacut::draft::load_draft(kJson, paths, opener, &registry);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_TRUE(loaded.value().warnings.empty());
  // Only media asset "v1" is passed to AssetOpener; font & subtitle assets are resolved directly.
  ASSERT_EQ(opener.opened_ids.size(), 1U);
  EXPECT_EQ(opener.opened_ids[0], "v1");
  EXPECT_EQ(loaded.value().assets.count("f_inter"), 1U);
  EXPECT_EQ(loaded.value().assets.count("s_en"), 1U);
  EXPECT_EQ(loaded.value().track_ids.count("sub_en"), 1U);
  EXPECT_EQ(loaded.value().track_kinds.at(loaded.value().track_ids.at("sub_en")),
            TrackKind::subtitle);
}

TEST(DraftSubtitle, ValidatorChecksFontPortabilityAndLicenseWarnings) {
  // 1. Bundled OFL font: zero errors and zero font warnings.
  constexpr std::string_view kBundledOfl = R"json({
    "version": 1,
    "canvas": {"width": 1920, "height": 1080},
    "assets": {
      "f1": {"path": "fonts/NotoSansCJKsc-Regular.otf", "kind": "font", "font_family": "Noto Sans CJK SC"}
    },
    "tracks": [{
      "id": "sub1",
      "kind": "subtitle",
      "language": "zh-Hans",
      "clips": [{
        "id": "c1",
        "type": "text",
        "timeline": {"start": 0, "end": 2000},
        "text": "Clean bundled font",
        "font_asset": "f1",
        "font_family": "Noto Sans CJK SC"
      }]
    }]
  })json";
  const ValidationReport clean = yacut::draft::validate_draft_json(kBundledOfl);
  EXPECT_FALSE(clean.has_errors());
  EXPECT_FALSE(clean.has_warnings());

  // 2. Proprietary system font without bundled font_asset -> both font_not_bundled & font_license_warning.
  constexpr std::string_view kProprietary = R"json({
    "version": 1,
    "canvas": {"width": 1920, "height": 1080},
    "assets": {},
    "tracks": [{
      "id": "sub1",
      "kind": "subtitle",
      "clips": [
        {"id": "c1", "type": "text", "timeline": {"start": 0, "end": 1000}, "text": "A", "font_family": "Microsoft YaHei"},
        {"id": "c2", "type": "text", "timeline": {"start": 1000, "end": 2000}, "text": "B", "font_family": "PingFang SC"},
        {"id": "c3", "type": "text", "timeline": {"start": 2000, "end": 3000}, "text": "C", "font_family": "Arial"},
        {"id": "c4", "type": "text", "timeline": {"start": 3000, "end": 4000}, "text": "D", "font_family": "Segoe UI Emoji"}
      ]
    }]
  })json";
  const ValidationReport prop = yacut::draft::validate_draft_json(kProprietary);
  EXPECT_FALSE(prop.has_errors());
  EXPECT_TRUE(has_issue(prop, ValidationSeverity::warning, "font_not_bundled"));
  EXPECT_TRUE(has_issue(prop, ValidationSeverity::warning, "font_license_warning"));
  const ValidationIssue* lic = find_issue(prop, "font_license_warning");
  ASSERT_TRUE(lic != nullptr);
  EXPECT_TRUE(lic->hint.find("Noto Sans CJK") != std::string::npos);

  // 3. Invalid text_style fields produce structured errors without duplicate PARSER_WARNING.
  constexpr std::string_view kBadStyle = R"json({
    "version": 1,
    "canvas": {"width": 1920, "height": 1080},
    "assets": {},
    "tracks": [{
      "id": "sub1",
      "kind": "subtitle",
      "clips": [{"id": "c1", "type": "text", "timeline": {"start": 0, "end": 1000}, "text": "Bad"}]
    }],
    "params": {
      "clips": {
        "c1": {
          "text_style": {
            "font_weight": 50,
            "align": "justify",
            "color": "red",
            "font_asset": "missing_font"
          }
        }
      }
    }
  })json";
  const ValidationReport bad = yacut::draft::validate_draft_json(kBadStyle);
  EXPECT_TRUE(has_issue(bad, ValidationSeverity::error, "INVALID_FONT_WEIGHT"));
  EXPECT_TRUE(has_issue(bad, ValidationSeverity::error, "INVALID_TEXT_ALIGN"));
  EXPECT_TRUE(has_issue(bad, ValidationSeverity::error, "INVALID_TEXT_COLOR"));
  EXPECT_TRUE(has_issue(bad, ValidationSeverity::error, "DANGLING_ASSET_REF"));
  EXPECT_FALSE(has_issue(bad, ValidationSeverity::warning, "PARSER_WARNING"));
}
