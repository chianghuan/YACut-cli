// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/draft/draft_validator.hpp"
#include "support/test_framework.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>

namespace {

using yacut::draft::ValidationIssue;
using yacut::draft::ValidationOptions;
using yacut::draft::ValidationReport;
using yacut::draft::ValidationSeverity;
using yacut::draft::validate_draft_json;

bool has_issue(const ValidationReport& report, ValidationSeverity sev, std::string_view code,
               std::string_view path = {}) {
  return std::any_of(report.issues.begin(), report.issues.end(), [&](const ValidationIssue& i) {
    if (i.severity != sev || i.code != code) {
      return false;
    }
    return path.empty() || i.path == path;
  });
}

std::string read_text_file(const std::filesystem::path& file_path) {
  std::ifstream ifs(file_path, std::ios::binary);
  if (!ifs.is_open()) {
    return {};
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  return oss.str();
}

}  // namespace

TEST(DraftValidator, AcceptsMinimalAndFullFeaturedDraft) {
  constexpr std::string_view kMinimal = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {"a1": "media/a.mp4"},
    "tracks": [
      {
        "id": "v1",
        "kind": "video",
        "clips": [
          {
            "id": "c1",
            "type": "video",
            "asset": "a1",
            "timeline": {"start": 0, "end": 3000},
            "source": {"in": 0}
          }
        ]
      }
    ]
  })json";

  const ValidationReport min_report = validate_draft_json(kMinimal);
  EXPECT_TRUE(min_report.ok());
  EXPECT_FALSE(min_report.has_errors());
  EXPECT_FALSE(min_report.has_warnings());
  EXPECT_TRUE(min_report.issues.empty());

  constexpr std::string_view kFull = R"json({
    "version": 1,
    "canvas": {"preset": "1080p", "aspect": "9:16"},
    "assets": {
      "v_main": {
        "path": "media/dlog.mov",
        "idt": {
          "lut": "luts/dlog_to_709.cube",
          "output_transfer": "bt709",
          "output_primaries": "bt709"
        }
      },
      "v_broll": {
        "path": "media/broll.mp4",
        "color_override": {
          "primaries": "bt709",
          "transfer": "bt709",
          "matrix": "bt709",
          "range": "limited"
        }
      },
      "bgm": "media/bgm.m4a",
      "fx_pkg": {"path": "packages/prism.yafx"}
    },
    "tracks": [
      {
        "id": "v1",
        "kind": "video",
        "clips": [
          {
            "id": "c1",
            "type": "video",
            "asset": "v_main",
            "timeline": {"start": 0, "end": 4000},
            "source": {"in": 500},
            "speed": 1.25,
            "preserve_pitch": true,
            "has_audio": true,
            "effects": [{"id": "fx1", "asset": "fx_pkg"}]
          },
          {
            "id": "c2",
            "type": "video",
            "asset": "v_broll",
            "timeline": {"start": 4000, "end": 8000},
            "source": {"in": 0},
            "reversed": true,
            "has_audio": false
          }
        ],
        "transitions": [
          {
            "id": "tr1",
            "from_clip": "c1",
            "to_clip": "c2",
            "duration": 800,
            "alignment": 0.5,
            "layout": "handle",
            "overflow": "freeze_edge"
          }
        ]
      },
      {
        "id": "a1",
        "kind": "audio",
        "clips": [
          {
            "id": "ac1",
            "type": "audio",
            "asset": "bgm",
            "timeline": {"start": 0, "end": 8000},
            "source": {"in": 0},
            "speed": 1.0,
            "preserve_pitch": true
          }
        ]
      }
    ],
    "params": {
      "tracks": {
        "a1": {"volume": 0.8, "mute": false}
      },
      "clips": {
        "c1": {
          "x": 0.0,
          "y": 0.0,
          "scale": 1.0,
          "rotation": 0.0,
          "anchor_x": 0.5,
          "anchor_y": 0.5,
          "flip_x": false,
          "flip_y": false,
          "blend_mode": "screen",
          "crop_left": 0.1,
          "crop_right": 0.1,
          "crop_top": 0.05,
          "crop_bottom": 0.05,
          "opacity": {
            "keyframes": [
              {"t": 0, "v": 0.0, "easing": "bezier", "ease": [0.42, 0.0, 0.58, 1.0]},
              {"t": 1000, "v": 1.0, "easing": "handles", "in_handle": [-100, 0], "out_handle": [100, 0]},
              {"t": 4000, "v": 1.0}
            ]
          },
          "fade_in": 200,
          "fade_out": 300
        }
      },
      "effects": {
        "fx1": {
          "bypass": false,
          "args": {
            "strength": {"type": "f64", "keyframes": [{"t": 0, "v": 0.2}, {"t": 2000, "v": 1.0}]},
            "tint": {"type": "rgba", "value": [1.0, 0.8, 0.6, 1.0]}
          }
        }
      }
    }
  })json";

  const ValidationReport full_report = validate_draft_json(kFull);
  EXPECT_TRUE(full_report.ok());
  EXPECT_FALSE(full_report.has_warnings());
}

TEST(DraftValidator, ValidatesAllExistingSampleDrafts) {
  const std::filesystem::path drafts_dir =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / "drafts";
  ASSERT_TRUE(std::filesystem::exists(drafts_dir));

  int checked_valid = 0;
  for (const auto& entry : std::filesystem::directory_iterator(drafts_dir)) {
    if (!entry.is_regular_file() || entry.path().extension() != ".json") {
      continue;
    }
    const std::string name = entry.path().filename().string();
    const std::string content = read_text_file(entry.path());
    ASSERT_FALSE(content.empty());

    if (name == "98-missing-asset.json") {
      // 无文件系统检查时语法和引用均合法；开启 check_asset_files 后应报错缺失文件。
      const ValidationReport no_fs = validate_draft_json(content);
      EXPECT_TRUE(no_fs.ok());

      ValidationOptions fs_opts;
      fs_opts.resource_root = drafts_dir.generic_string();
      fs_opts.check_asset_files = true;
      const ValidationReport with_fs = validate_draft_json(content, fs_opts);
      EXPECT_FALSE(with_fs.ok());
      EXPECT_TRUE(has_issue(with_fs, ValidationSeverity::error, "ASSET_FILE_NOT_FOUND",
                            "/assets/a/path"));
      continue;
    }

    if (name == "99-invalid-json.json") {
      const ValidationReport broken = validate_draft_json(content);
      EXPECT_FALSE(broken.ok());
      EXPECT_TRUE(has_issue(broken, ValidationSeverity::error, "JSON_SYNTAX_ERROR", "/"));
      continue;
    }

    const ValidationReport report = validate_draft_json(content);
    EXPECT_TRUE(report.ok());
    ++checked_valid;
  }
  EXPECT_TRUE(checked_valid >= 20);
}

TEST(DraftValidator, ReportsJsonSyntaxAndRootErrors) {
  const ValidationReport syntax_err = validate_draft_json("{ \"canvas\": ");
  EXPECT_FALSE(syntax_err.ok());
  EXPECT_TRUE(has_issue(syntax_err, ValidationSeverity::error, "JSON_SYNTAX_ERROR", "/"));

  const ValidationReport root_arr = validate_draft_json("[1, 2, 3]");
  EXPECT_FALSE(root_arr.ok());
  EXPECT_TRUE(has_issue(root_arr, ValidationSeverity::error, "ROOT_NOT_OBJECT", "/"));
}

TEST(DraftValidator, ValidatesVersionCanvasAndTracksStructure) {
  const ValidationReport missing_all = validate_draft_json("{}");
  EXPECT_FALSE(missing_all.ok());
  EXPECT_TRUE(has_issue(missing_all, ValidationSeverity::error, "MISSING_CANVAS", "/canvas"));
  EXPECT_TRUE(has_issue(missing_all, ValidationSeverity::error, "MISSING_TRACKS", "/tracks"));
  EXPECT_TRUE(has_issue(missing_all, ValidationSeverity::warning, "MISSING_ASSETS", "/assets"));

  const ValidationReport bad_ver = validate_draft_json(
      R"json({"version": 0, "canvas": {"width": 0, "height": -1}, "assets": {}, "tracks": "bad"})json");
  EXPECT_FALSE(bad_ver.ok());
  EXPECT_TRUE(has_issue(bad_ver, ValidationSeverity::error, "INVALID_VERSION", "/version"));
  EXPECT_TRUE(has_issue(bad_ver, ValidationSeverity::error, "INVALID_CANVAS_DIMENSION",
                        "/canvas/width"));
  EXPECT_TRUE(has_issue(bad_ver, ValidationSeverity::error, "INVALID_CANVAS_DIMENSION",
                        "/canvas/height"));
  EXPECT_TRUE(has_issue(bad_ver, ValidationSeverity::error, "INVALID_TRACKS_TYPE", "/tracks"));

  const ValidationReport future_ver = validate_draft_json(
      R"json({"version": 2, "canvas": {"preset": "720p"}, "assets": {}, "tracks": []})json");
  EXPECT_TRUE(future_ver.ok());
  EXPECT_TRUE(has_issue(future_ver, ValidationSeverity::warning, "UNKNOWN_VERSION", "/version"));

  const ValidationReport bad_preset = validate_draft_json(
      R"json({"canvas": {"preset": "8k", "aspect": "16:9abc"}, "assets": {}, "tracks": []})json");
  EXPECT_FALSE(bad_preset.ok());
  EXPECT_TRUE(has_issue(bad_preset, ValidationSeverity::error, "INVALID_CANVAS_PRESET",
                        "/canvas/preset"));
  EXPECT_TRUE(has_issue(bad_preset, ValidationSeverity::error, "INVALID_CANVAS_ASPECT",
                        "/canvas/aspect"));
}

TEST(DraftValidator, DetectsDuplicateIdsDanglingAssetsAndMissingFiles) {
  constexpr std::string_view kDupAndDangling = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {
      "ok": "01-single-clip.json",
      "bad_path": "/abs/path.mp4"
    },
    "tracks": [
      {
        "id": "v1",
        "kind": "video",
        "clips": [
          {"id": "c1", "type": "video", "asset": "ok", "timeline": {"start": 0, "end": 1000}, "source": {"in": 0}},
          {"id": "c1", "type": "video", "asset": "ghost", "timeline": {"start": 1000, "end": 2000}, "source": {"in": 0}}
        ]
      },
      {
        "id": "v1",
        "kind": "video",
        "clips": []
      }
    ]
  })json";

  ValidationOptions opts;
  opts.resource_root =
      (std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / "drafts").generic_string();
  opts.check_asset_files = true;

  const ValidationReport report = validate_draft_json(kDupAndDangling, opts);
  EXPECT_FALSE(report.ok());
  EXPECT_TRUE(has_issue(report, ValidationSeverity::error, "INVALID_ASSET_PATH",
                        "/assets/bad_path"));
  EXPECT_TRUE(has_issue(report, ValidationSeverity::error, "DUPLICATE_CLIP_ID",
                        "/tracks/0/clips/1/id"));
  EXPECT_TRUE(has_issue(report, ValidationSeverity::error, "DANGLING_ASSET_REF",
                        "/tracks/0/clips/1/asset"));
  EXPECT_TRUE(has_issue(report, ValidationSeverity::error, "DUPLICATE_TRACK_ID", "/tracks/1/id"));
  // "ok" 指向真实存在的 01-single-clip.json，不应触发 ASSET_FILE_NOT_FOUND。
  EXPECT_FALSE(has_issue(report, ValidationSeverity::error, "ASSET_FILE_NOT_FOUND", "/assets/ok"));
}

TEST(DraftValidator, ValidatesTimelineSourceSpeedCropBlendModeAndKeyframes) {
  constexpr std::string_view kBadSemantics = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {"a1": "media/a.mp4"},
    "tracks": [
      {
        "id": "v1",
        "kind": "video",
        "clips": [
          {
            "id": "c1",
            "type": "video",
            "asset": "a1",
            "timeline": {"start": -10, "end": -20},
            "source": {"in": -5},
            "speed": 0.0
          },
          {
            "id": "c2",
            "type": "video",
            "asset": "a1",
            "timeline": {"start": 1000, "end": 1000},
            "source": {"in": 0},
            "speed": 8.0
          }
        ]
      }
    ],
    "params": {
      "clips": {
        "c1": {
          "blend_mode": "linear_dodge",
          "crop_left": 0.6,
          "crop_right": 0.5,
          "crop_top": 0.4,
          "crop_bottom": 0.6,
          "fade_in": -100,
          "opacity": {
            "keyframes": [
              {"t": 500, "v": 1.0, "easing": "bounce"},
              {"t": 200, "v": 0.5, "ease": [0.1, 0.2]}
            ]
          }
        }
      }
    }
  })json";

  const ValidationReport report = validate_draft_json(kBadSemantics);
  EXPECT_FALSE(report.ok());
  EXPECT_TRUE(has_issue(report, ValidationSeverity::error, "INVALID_TIMELINE_START",
                        "/tracks/0/clips/0/timeline/start"));
  EXPECT_TRUE(has_issue(report, ValidationSeverity::error, "INVALID_SOURCE_IN",
                        "/tracks/0/clips/0/source/in"));
  EXPECT_TRUE(has_issue(report, ValidationSeverity::error, "INVALID_SPEED",
                        "/tracks/0/clips/0/speed"));
  EXPECT_TRUE(has_issue(report, ValidationSeverity::error, "INVALID_TIMELINE_END",
                        "/tracks/0/clips/1/timeline/end"));
  EXPECT_TRUE(has_issue(report, ValidationSeverity::warning, "SPEED_OUT_OF_RECOMMENDED_RANGE",
                        "/tracks/0/clips/1/speed"));
  EXPECT_TRUE(has_issue(report, ValidationSeverity::error, "INVALID_BLEND_MODE",
                        "/params/clips/c1/blend_mode"));
  EXPECT_TRUE(has_issue(report, ValidationSeverity::error, "INVALID_CROP_HORIZONTAL",
                        "/params/clips/c1/crop_left"));
  EXPECT_TRUE(has_issue(report, ValidationSeverity::error, "INVALID_CROP_VERTICAL",
                        "/params/clips/c1/crop_top"));
  EXPECT_TRUE(has_issue(report, ValidationSeverity::error, "INVALID_FADE_DURATION",
                        "/params/clips/c1/fade_in"));
  EXPECT_TRUE(has_issue(report, ValidationSeverity::error, "INVALID_EASING",
                        "/params/clips/c1/opacity/keyframes/0/easing"));
  EXPECT_TRUE(has_issue(report, ValidationSeverity::error, "KEYFRAME_TIME_DECREASING",
                        "/params/clips/c1/opacity/keyframes/1/t"));
  EXPECT_TRUE(has_issue(report, ValidationSeverity::error, "INVALID_BEZIER_EASE",
                        "/params/clips/c1/opacity/keyframes/1/ease"));
  // 确认不会同时冒出重复的 PARSER_WARNING。
  EXPECT_FALSE(has_issue(report, ValidationSeverity::warning, "PARSER_WARNING"));
}

TEST(DraftValidator, SurfacesUncoveredParserWarningsWithoutDuplicates) {
  constexpr std::string_view kAudioTransform = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {"bgm": "media/bgm.m4a"},
    "tracks": [
      {
        "id": "a1",
        "kind": "audio",
        "clips": [
          {"id": "ac1", "type": "audio", "asset": "bgm", "timeline": {"start": 0, "end": 2000}, "source": {"in": 0}}
        ]
      }
    ],
    "params": {
      "clips": {
        "ac1": {"x": 0.2}
      }
    }
  })json";

  const ValidationReport report = validate_draft_json(kAudioTransform);
  EXPECT_TRUE(report.ok());
  EXPECT_TRUE(has_issue(report, ValidationSeverity::warning, "PARSER_WARNING", "/"));
}

TEST(DraftValidator, StressValidates500SyntheticMultiTrackDrafts) {
  static constexpr const char* kPresets[] = {"480p", "720p", "1080p", "1440p", "2160p"};
  static constexpr const char* kAspects[] = {"16:9", "9:16", "1:1", "4:3"};
  static constexpr const char* kBlends[] = {"normal", "source_over", "add",
                                            "multiply", "screen", "overlay", "soft_light"};

  for (int i = 0; i < 500; ++i) {
    const char* preset = kPresets[i % 5];
    const char* aspect = kAspects[i % 4];
    const char* blend = kBlends[i % 7];
    const double speed = 0.5 + static_cast<double>(i % 7) * 0.25;  // [0.5, 2.0]
    const int dur1 = 2000 + (i % 5) * 500;
    const int dur2 = 2000 + (i % 3) * 500;

    std::ostringstream oss;
    oss << R"({"version":1,"canvas":{"preset":")" << preset << R"(","aspect":")" << aspect
        << R"("},"assets":{"v_a":"media/a_)" << i << R"(.mp4","v_b":"media/b_)" << i
        << R"(.mp4","bgm":"media/bgm_)" << i << R"(.m4a"},"tracks":[{"id":"v1","kind":"video",)"
        << R"("clips":[{"id":"c1","type":"video","asset":"v_a","timeline":{"start":0,"end":)"
        << dur1 << R"(},"source":{"in":0},"speed":)" << speed << R"(,"preserve_pitch":true},)"
        << R"({"id":"c2","type":"video","asset":"v_b","timeline":{"start":)" << dur1
        << R"(,"end":)" << (dur1 + dur2) << R"(},"source":{"in":100},"has_audio":false}],)"
        << R"("transitions":[{"id":"tr1","from_clip":"c1","to_clip":"c2","duration":400,)"
        << R"("alignment":0.5,"layout":"handle","overflow":"freeze_edge"}]},)"
        << R"({"id":"a1","kind":"audio","clips":[{"id":"ac1","type":"audio","asset":"bgm",)"
        << R"("timeline":{"start":0,"end":)" << (dur1 + dur2) << R"(},"source":{"in":0}}]}],)"
        << R"("params":{"tracks":{"a1":{"volume":0.85}},)"
        << R"("clips":{"c1":{"blend_mode":")" << blend
        << R"(","crop_left":0.1,"crop_right":0.1,"opacity":{"keyframes":[{"t":0,"v":0.0,)"
        << R"("easing":"ease_in_out"},{"t":500,"v":1.0}]}},"ac1":{"fade_in":100,"fade_out":150}}}})";

    const ValidationReport report = validate_draft_json(oss.str());
    ASSERT_TRUE(report.ok());
    ASSERT_FALSE(report.has_warnings());
  }
}

TEST(DraftValidator, HardenedSubtitleUtf8Woff2FontLicenseAndSpanEffects) {
  // 1. Strict UTF-8 (rejects \u0000), .woff2, ASSET_KIND_MISMATCH, CONFLICTING_FONT_ASSET_FIELD,
  //    MULTIPLE_DEFAULT_SUBTITLE_TRACKS, SPAN_EFFECTS_NOT_ALLOWED_IN_L1, INVALID_ANIMATOR_EASING,
  //    INVALID_SPAN_EFFECT_KIND.
  constexpr std::string_view kHardenedErrors = R"json({
    "version": 1,
    "canvas": {"width": 1920, "height": 1080},
    "assets": {
      "v1": "media/clip.mp4",
      "f_woff2": {"path": "fonts/bad.woff2", "kind": "font"},
      "f_ok": {"path": "fonts/Inter.ttf", "kind": "font"}
    },
    "tracks": [
      {
        "id": "v1_trk",
        "kind": "video",
        "clips": [
          {
            "id": "t1",
            "type": "text",
            "timeline": {"start": 0, "end": 2000},
            "text": "Hello\u0000World",
            "font_asset": "f_ok",
            "font_asset_id": "f_ok",
            "effects": [
              {"id": "fx1", "asset": "cross_dissolve", "start": 0, "end": 5}
            ]
          }
        ]
      },
      {
        "id": "sub_a",
        "kind": "subtitle",
        "asset": "v1",
        "default": true,
        "clips": []
      },
      {
        "id": "sub_b",
        "kind": "subtitle",
        "default": true,
        "clips": []
      }
    ],
    "params": {
      "clips": {
        "t1": {
          "text_style": {
            "font_asset": "v1",
            "spans": [
              {"start": 0, "end": 4, "effects": [{"id": "bad", "asset": "fx"}]}
            ],
            "animators": [
              {"preset": "fade_up", "easing": "handles"}
            ]
          }
        }
      }
    }
  })json";

  const ValidationReport rep = validate_draft_json(kHardenedErrors);
  EXPECT_FALSE(rep.ok());
  EXPECT_TRUE(has_issue(rep, ValidationSeverity::error, "UNSUPPORTED_FONT_FORMAT", "/assets/f_woff2/path"));
  EXPECT_TRUE(has_issue(rep, ValidationSeverity::error, "INVALID_UTF8", "/tracks/0/clips/0/text"));
  EXPECT_TRUE(has_issue(rep, ValidationSeverity::error, "CONFLICTING_FONT_ASSET_FIELD"));
  EXPECT_TRUE(has_issue(rep, ValidationSeverity::error, "INVALID_SPAN_EFFECT_KIND"));
  EXPECT_TRUE(has_issue(rep, ValidationSeverity::error, "ASSET_KIND_MISMATCH", "/tracks/1/asset"));
  EXPECT_TRUE(has_issue(rep, ValidationSeverity::warning, "MULTIPLE_DEFAULT_SUBTITLE_TRACKS", "/tracks/2/default"));
  EXPECT_TRUE(has_issue(rep, ValidationSeverity::error, "ASSET_KIND_MISMATCH", "/params/clips/t1/text_style/font_asset"));
  EXPECT_TRUE(has_issue(rep, ValidationSeverity::error, "SPAN_EFFECTS_NOT_ALLOWED_IN_L1"));
  EXPECT_TRUE(has_issue(rep, ValidationSeverity::error, "INVALID_ANIMATOR_EASING"));
  EXPECT_FALSE(has_issue(rep, ValidationSeverity::warning, "PARSER_WARNING"));

  // 2. Enforce kMaxSpanEffectOutlets = 16 (17 distinct local span effects -> error).
  std::ostringstream fx_json;
  fx_json << R"({"version":1,"canvas":{"width":1280,"height":720},"assets":{"fx":"e/g.yafx"},)"
          << R"("tracks":[{"id":"v1","kind":"video","clips":[{"id":"t1","type":"text",)"
          << R"("timeline":{"start":0,"end":2000},"text":"0123456789abcdefghij","effects":[)";
  for (int i = 0; i < 17; ++i) {
    if (i > 0) fx_json << ",";
    fx_json << R"({"id":"fx)" << i << R"(","asset":"fx","start":)" << i << R"(,"end":)" << (i + 1) << "}";
  }
  fx_json << "]}]}]}";
  const ValidationReport too_many = validate_draft_json(fx_json.str());
  EXPECT_TRUE(has_issue(too_many, ValidationSeverity::error, "TOO_MANY_SPAN_EFFECT_OUTLETS"));

  // 3. Font licensing false-negative & false-positive fixes (§5.3).
  constexpr std::string_view kFontCompliance = R"json({
    "version": 1,
    "canvas": {"width": 1920, "height": 1080},
    "assets": {
      "f_msyh_unack": {"path": "fonts/msyh.ttc", "kind": "font"},
      "f_msyh_ack": {"path": "fonts/msyh.ttc", "kind": "font", "font_family": "Microsoft YaHei-Bold", "license_ack": true},
      "f_ali": {"path": "fonts/AlibabaPuHuiTi-Regular.ttf", "kind": "font", "font_family": "Alibaba PuHuiTi 3.0"}
    },
    "tracks": [{
      "id": "sub1",
      "kind": "subtitle",
      "clips": [
        {"id": "c_generic", "type": "text", "timeline": {"start": 0, "end": 1000}, "text": "G", "font_family": "sans-serif"},
        {"id": "c_ack", "type": "text", "timeline": {"start": 1000, "end": 2000}, "text": "A", "font_asset": "f_msyh_ack", "font_family": "Microsoft YaHei Regular"},
        {"id": "c_fz", "type": "text", "timeline": {"start": 2000, "end": 3000}, "text": "F", "font_family": "Futura-Bold"},
        {"id": "c_b", "type": "text", "timeline": {"start": 3000, "end": 4000}, "text": "B", "font_family": "HarmonyOS Sans SC"}
      ]
    }]
  })json";
  const ValidationReport lic = validate_draft_json(kFontCompliance);
  EXPECT_TRUE(lic.ok());
  // Unacked msyh.ttc filename stem triggers font_license_warning.
  EXPECT_TRUE(has_issue(lic, ValidationSeverity::warning, "font_license_warning", "/assets/f_msyh_unack"));
  // Acked msyh.ttc + clip referencing it do NOT trigger font_license_warning.
  EXPECT_FALSE(has_issue(lic, ValidationSeverity::warning, "font_license_warning", "/assets/f_msyh_ack"));
  EXPECT_FALSE(has_issue(lic, ValidationSeverity::warning, "font_license_warning", "/tracks/0/clips/1/font_family"));
  // Generic alias sans-serif does NOT trigger font_not_bundled.
  EXPECT_FALSE(has_issue(lic, ValidationSeverity::warning, "font_not_bundled", "/tracks/0/clips/0/font_family"));
  // Normalized Futura-Bold triggers font_license_warning.
  EXPECT_TRUE(has_issue(lic, ValidationSeverity::warning, "font_license_warning", "/tracks/0/clips/2/font_family"));
  // Table B Alibaba PuHuiTi & HarmonyOS Sans trigger font_redistribution_restricted.
  EXPECT_TRUE(has_issue(lic, ValidationSeverity::warning, "font_redistribution_restricted", "/assets/f_ali"));
  EXPECT_TRUE(has_issue(lic, ValidationSeverity::warning, "font_redistribution_restricted", "/tracks/0/clips/3/font_family"));
}

TEST(DraftValidator, RejectsUnknownAndMisplacedFieldsWithActionableHints) {
  constexpr std::string_view kMisplaced = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720, "fps": 60},
    "assets": {"a1": "media/a.mp4"},
    "tracks": [
      {
        "id": "v1",
        "kind": "video",
        "volume": 0.8,
        "clips": [
          {
            "id": "c1",
            "type": "video",
            "asset": "a1",
            "volume": 0.0,
            "scale": 1.12,
            "timeline": {"start": 0, "end": 2000},
            "source": {"in": 0}
          }
        ]
      }
    ]
  })json";

  const ValidationReport rep = validate_draft_json(kMisplaced);
  EXPECT_FALSE(rep.ok());
  EXPECT_TRUE(has_issue(rep, ValidationSeverity::error, "UNKNOWN_FIELD", "/canvas/fps"));
  EXPECT_TRUE(has_issue(rep, ValidationSeverity::error, "UNKNOWN_FIELD", "/tracks/0/volume"));
  EXPECT_TRUE(has_issue(rep, ValidationSeverity::error, "UNKNOWN_FIELD", "/tracks/0/clips/0/volume"));
  EXPECT_TRUE(has_issue(rep, ValidationSeverity::error, "UNKNOWN_FIELD", "/tracks/0/clips/0/scale"));

  for (const ValidationIssue& i : rep.issues) {
    if (i.path == "/canvas/fps") {
      EXPECT_TRUE(i.hint.find("--fps") != std::string::npos);
    } else if (i.path == "/tracks/0/clips/0/volume") {
      EXPECT_TRUE(i.hint.find("/params/clips/c1/volume") != std::string::npos);
    }
  }

  // Future schema version (> 1) keeps forward compatibility without UNKNOWN_FIELD errors.
  constexpr std::string_view kFutureWithExtra = R"json({
    "version": 2,
    "future_top": true,
    "canvas": {"width": 1280, "height": 720, "fps": 60},
    "assets": {},
    "tracks": []
  })json";
  const ValidationReport fut = validate_draft_json(kFutureWithExtra);
  EXPECT_TRUE(fut.ok());
  EXPECT_TRUE(has_issue(fut, ValidationSeverity::warning, "UNKNOWN_VERSION", "/version"));
}

TEST(DraftValidator, RejectsTextAndSubtitlesMissingBundledFontAsset) {
  constexpr std::string_view kNoFontText = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {"s1": {"path": "subs/en.srt", "kind": "subtitle"}},
    "tracks": [
      {
        "id": "v_txt",
        "kind": "video",
        "clips": [
          {"id": "t1", "type": "text", "text": "Hello", "timeline": {"start": 0, "end": 1000}}
        ]
      },
      {
        "id": "sub_ext",
        "kind": "subtitle",
        "asset": "s1"
      }
    ]
  })json";

  // Default mode uses YACut's bundled OFL EN+ZH defaults + OS system fallback -> valid without kind:"font".
  const ValidationReport default_rep = validate_draft_json(kNoFontText);
  EXPECT_TRUE(default_rep.ok());

  // Strict portable mode (require_bundled_fonts=true / --strict-portable) requires explicit kind:"font".
  ValidationOptions strict_opts;
  strict_opts.require_bundled_fonts = true;
  const ValidationReport rep = validate_draft_json(kNoFontText, strict_opts);
  EXPECT_FALSE(rep.ok());
  EXPECT_TRUE(has_issue(rep, ValidationSeverity::error, "MISSING_FONT_ASSET", "/tracks/0/clips/0"));
  EXPECT_TRUE(has_issue(rep, ValidationSeverity::error, "MISSING_FONT_ASSET", "/tracks/1"));

  // With require_bundled_fonts=true (--strict-portable), even setting font_family without a
  // bundled kind:"font" asset is rejected as MISSING_FONT_ASSET.
  constexpr std::string_view kFamilyOnlySub = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {},
    "tracks": [{
      "id": "sub1",
      "kind": "subtitle",
      "clips": [{"id": "c1", "type": "text", "text": "Hi", "font_family": "PingFang SC",
                 "timeline": {"start": 0, "end": 1000}}]
    }]
  })json";
  ValidationOptions burn_opts;
  burn_opts.require_bundled_fonts = true;
  const ValidationReport burn_rep = validate_draft_json(kFamilyOnlySub, burn_opts);
  EXPECT_FALSE(burn_rep.ok());
  EXPECT_TRUE(has_issue(burn_rep, ValidationSeverity::error, "MISSING_FONT_ASSET", "/tracks/0"));
}

TEST(DraftValidator, UnknownEffectAssetRejectedUnlessDeclaredOrRegistered) {
  constexpr std::string_view kUndeclaredFx = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {
      "v1": {"path": "media/a.mp4"},
      "v2": {"path": "media/b.mp4"}
    },
    "tracks": [{
      "id": "t1",
      "kind": "video",
      "clips": [
        {
          "id": "c1",
          "type": "video",
          "asset": "v1",
          "timeline": {"start": 0, "end": 2000},
          "source": {"in": 0},
          "effects": [{"id": "fx1", "asset": "hallucinated_blur"}]
        },
        {
          "id": "c2",
          "type": "video",
          "asset": "v2",
          "timeline": {"start": 2000, "end": 4000},
          "source": {"in": 0}
        }
      ],
      "transitions": [{
        "id": "tr1",
        "from_clip": "c1",
        "to_clip": "c2",
        "duration": 500,
        "asset": "hallucinated_wipe"
      }]
    }]
  })json";

  // 1) Undeclared & unregistered effect/transition assets must fail with UNKNOWN_EFFECT_ASSET.
  const ValidationReport rep_fail = validate_draft_json(kUndeclaredFx);
  EXPECT_FALSE(rep_fail.ok());
  EXPECT_TRUE(has_issue(rep_fail, ValidationSeverity::error, "UNKNOWN_EFFECT_ASSET",
                        "/tracks/0/clips/0/effects/0/asset"));
  EXPECT_TRUE(has_issue(rep_fail, ValidationSeverity::error, "UNKNOWN_EFFECT_ASSET",
                        "/tracks/0/transitions/0/asset"));

  // 2) Explicitly registered logical package IDs pass validation.
  ValidationOptions reg_opts;
  reg_opts.registered_effect_packages = {"hallucinated_blur", "hallucinated_wipe"};
  const ValidationReport rep_reg = validate_draft_json(kUndeclaredFx, reg_opts);
  EXPECT_TRUE(rep_reg.ok());
}

TEST(DraftValidator, TimelineAutoEndValidationAndClipTypeRules) {
  // 1) graphic, image, adjustment, and text clips with "end": "auto" pass validation.
  constexpr std::string_view kValidAutoEnd = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {
      "bg_fx": "effects/ambient.yafx",
      "logo": "media/logo.png",
      "vid": "media/main.mp4"
    },
    "tracks": [
      {
        "id": "v_bg",
        "kind": "video",
        "clips": [
          {"id": "c_bg", "type": "graphic", "asset": "bg_fx",
           "timeline": {"start": 0, "end": "auto"}}
        ]
      },
      {
        "id": "v_main",
        "kind": "video",
        "clips": [
          {"id": "c_vid", "type": "video", "asset": "vid",
           "timeline": {"start": 0, "end": 18000},
           "source": {"in": 0}}
        ]
      },
      {
        "id": "v_ov",
        "kind": "video",
        "clips": [
          {"id": "c_img", "type": "image", "asset": "logo",
           "timeline": {"start": 0, "end": "auto"}},
          {"id": "c_txt", "type": "text", "text": "Watermark",
           "timeline": {"start": 1000, "end": "auto"}}
        ]
      },
      {
        "id": "v_adj",
        "kind": "video",
        "adjustment": true,
        "clips": [
          {"id": "c_adj", "type": "adjustment",
           "timeline": {"start": 0, "end": "auto"},
           "effects": [{"id": "fx_grade", "builtin": "color_grade"}]}
        ]
      }
    ]
  })json";

  const ValidationReport rep_ok = validate_draft_json(kValidAutoEnd);
  EXPECT_TRUE(rep_ok.ok());

  // 2) video and audio clips with "end": "auto" must be rejected with AUTO_END_UNSUPPORTED_CLIP_TYPE.
  constexpr std::string_view kInvalidAutoEnd = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {
      "vid": "media/main.mp4",
      "aud": "media/bgm.m4a"
    },
    "tracks": [
      {
        "id": "v1",
        "kind": "video",
        "clips": [
          {"id": "c_vid", "type": "video", "asset": "vid",
           "timeline": {"start": 0, "end": "auto"},
           "source": {"in": 0}}
        ]
      },
      {
        "id": "a1",
        "kind": "audio",
        "clips": [
          {"id": "c_aud", "type": "audio", "asset": "aud",
           "timeline": {"start": 0, "end": "auto"},
           "source": {"in": 0}}
        ]
      }
    ]
  })json";

  const ValidationReport rep_bad = validate_draft_json(kInvalidAutoEnd);
  EXPECT_FALSE(rep_bad.ok());
  EXPECT_TRUE(has_issue(rep_bad, ValidationSeverity::error, "AUTO_END_UNSUPPORTED_CLIP_TYPE",
                        "/tracks/0/clips/0/timeline/end"));
  EXPECT_TRUE(has_issue(rep_bad, ValidationSeverity::error, "AUTO_END_UNSUPPORTED_CLIP_TYPE",
                        "/tracks/1/clips/0/timeline/end"));
}
