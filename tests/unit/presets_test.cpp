// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <string>
#include <string_view>

#include "support/test_framework.hpp"
#include "yacut/draft/draft_loader.hpp"
#include "yacut/editor/presets.hpp"

namespace {

using namespace yacut;

bool has_diag(const editor::PreflightReport& report, editor::PreflightSeverity sev,
              std::string_view code) {
  return std::any_of(report.diagnostics.begin(), report.diagnostics.end(),
                     [sev, code](const editor::PreflightDiagnostic& d) {
                       return d.severity == sev && d.code == code;
                     });
}

}  // namespace

TEST(Presets, WorkflowPresetLookupAndFactoryRoundTrip) {
  const auto list = editor::list_workflow_presets();
  ASSERT_EQ(list.size(), 5U);
  for (const auto& info : list) {
    EXPECT_TRUE(!info.name.empty());
    EXPECT_TRUE(!info.description.empty());
    EXPECT_TRUE(info.reference_width > 0U && info.reference_height > 0U);
    const auto parsed = editor::parse_workflow_preset(info.name);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(*parsed, info.id);
    EXPECT_EQ(editor::workflow_preset_name(info.id), info.name);
  }
  EXPECT_TRUE(editor::parse_workflow_preset("ACES_2_0_CINEMA").has_value());
  EXPECT_FALSE(editor::parse_workflow_preset("unknown_workflow").has_value());

  editor::EditorConfig base;
  base.resource_root = "/tmp/project";
  base.prefer_gpu = false;
  const editor::EditorConfig aces =
      editor::make_editor_config(editor::WorkflowPreset::aces_2_0_cinema, base);
  EXPECT_EQ(aces.resource_root, "/tmp/project");
  EXPECT_FALSE(aces.prefer_gpu);
  EXPECT_EQ(aces.working_color_space, editor::WorkingColorSpace::aces_cg);
  EXPECT_EQ(aces.working_precision, editor::WorkingPrecision::float16);
  EXPECT_EQ(aces.fps.num, 24000U);
  EXPECT_EQ(aces.fps.den, 1001U);
  EXPECT_TRUE(aces.color_management.enabled);
}

TEST(Presets, ExportPresetLookupAndFactoryIntegrity) {
  const auto list = editor::list_export_presets();
  ASSERT_EQ(list.size(), 17U);
  for (const auto& info : list) {
    EXPECT_TRUE(!info.name.empty());
    EXPECT_TRUE(!info.group.empty());
    const auto parsed = editor::parse_export_preset(info.name);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(*parsed, info.id);
    EXPECT_EQ(editor::export_preset_name(info.id), info.name);

    const editor::ExportConfig cfg = editor::make_export_config(info.id, "out.bin");
    EXPECT_EQ(cfg.output_path, "out.bin");
    EXPECT_TRUE(cfg.video.enabled || cfg.audio.enabled);
    EXPECT_TRUE(!cfg.container.format.empty());
  }
  EXPECT_TRUE(editor::parse_export_preset("YouTube_4K_HDR10").has_value());
  EXPECT_FALSE(editor::parse_export_preset("nonexistent_preset").has_value());

  const editor::ExportConfig hdr =
      editor::make_export_config(editor::ExportPreset::youtube_4k_hdr10, "hdr.mp4");
  EXPECT_EQ(hdr.video.codec, hal::VideoCodec::hevc);
  EXPECT_EQ(hdr.video.profile, hal::VideoProfile::hevc_main10);
  EXPECT_EQ(hdr.video.width, 0U);
  EXPECT_EQ(hdr.video.height, 0U);
  EXPECT_EQ(hdr.video.resolution_preset, editor::ResolutionPreset::p2160_4k);
  const auto hdr_16x9 = editor::resolve_export_size(hdr.video.resolution_preset, 1920U, 1080U);
  EXPECT_EQ(hdr_16x9.width, 3840U);
  EXPECT_EQ(hdr_16x9.height, 2160U);
  const auto hdr_9x16 = editor::resolve_export_size(hdr.video.resolution_preset, 1080U, 1920U);
  EXPECT_EQ(hdr_9x16.width, 2160U);
  EXPECT_EQ(hdr_9x16.height, 3840U);
  EXPECT_EQ(hdr.video.color.primaries, hal::ColorPrimaries::bt2020);
  EXPECT_EQ(hdr.video.color.transfer, hal::TransferFunction::pq);
  ASSERT_TRUE(hdr.video.hdr_metadata.has_value());
  EXPECT_NEAR(hdr.video.hdr_metadata->max_content_light_level, 1000.0F, 1e-3F);

  const editor::ExportConfig asr =
      editor::make_export_config(editor::ExportPreset::audio_asr_16k_wav, "speech.wav");
  EXPECT_FALSE(asr.video.enabled);
  EXPECT_TRUE(asr.audio.enabled);
  EXPECT_EQ(asr.container.format, "wav");
  EXPECT_EQ(asr.audio.codec, editor::AudioExportCodec::pcm_s16le);
  EXPECT_EQ(asr.audio.sample_rate, 16000U);
  EXPECT_EQ(asr.audio.channel_count, 1U);
}

TEST(Presets, PreflightDetectsColorPlatformLicenseAndLoudness) {
  editor::PreflightEnvironment win_no_gpl{};
  win_no_gpl.is_macos = false;
  win_no_gpl.allow_gpl_codecs = false;
  win_no_gpl.has_hw_h264_encoder = true;
  win_no_gpl.has_hw_hevc_encoder = false;

  // 1) SDR Editor + HDR10 Export -> warning (pseudo-HDR) + warning (no HEVC HW & GPL off), no pending loudness info
  const editor::EditorConfig sdr_ed =
      editor::make_editor_config(editor::WorkflowPreset::sdr_rec709);
  const editor::ExportConfig hdr_exp =
      editor::make_export_config(editor::ExportPreset::youtube_4k_hdr10, "out.mp4");
  const editor::PreflightReport r1 =
      editor::validate_preset_compatibility(sdr_ed, hdr_exp, win_no_gpl);
  EXPECT_TRUE(r1.ok());
  EXPECT_TRUE(r1.has_warnings());
  EXPECT_TRUE(has_diag(r1, editor::PreflightSeverity::warning, "color.sdr_to_hdr_mismatch"));
  EXPECT_TRUE(
      has_diag(r1, editor::PreflightSeverity::warning, "license.gpl_software_encoder_disabled"));
  EXPECT_FALSE(
      has_diag(r1, editor::PreflightSeverity::info, "audio.loudness_normalization_pending"));

  // 2) ACES 2.0 Editor + HDR10 Export -> clean (no color mismatch warning)
  editor::PreflightEnvironment mac_hw{};
  mac_hw.is_macos = true;
  mac_hw.allow_gpl_codecs = true;
  mac_hw.has_hw_hevc_encoder = true;
  const editor::EditorConfig aces_ed =
      editor::make_editor_config(editor::WorkflowPreset::aces_2_0_cinema);
  const editor::PreflightReport r2 =
      editor::validate_preset_compatibility(aces_ed, hdr_exp, mac_hw);
  EXPECT_TRUE(r2.ok());
  EXPECT_FALSE(r2.has_warnings());

  // 3) Global creative .cube LUT on HDR export -> warning
  editor::EditorConfig aces_with_cube = aces_ed;
  aces_with_cube.color_management.creative_lut_cube_path = "film.cube";
  const editor::PreflightReport r_cube =
      editor::validate_preset_compatibility(aces_with_cube, hdr_exp, mac_hw);
  EXPECT_TRUE(
      has_diag(r_cube, editor::PreflightSeverity::warning, "color.creative_lut_on_hdr_export"));

  // 4) Non-macOS Apple HEVC Alpha -> error with alpha_webm_vp9 suggestion
  const editor::ExportConfig hevc_alpha =
      editor::make_export_config(editor::ExportPreset::alpha_apple_hevc, "sticker.mov");
  const editor::PreflightReport r3 =
      editor::validate_preset_compatibility(sdr_ed, hevc_alpha, win_no_gpl);
  EXPECT_FALSE(r3.ok());
  EXPECT_TRUE(has_diag(r3, editor::PreflightSeverity::error, "platform.hevc_alpha_macos_only"));

  // 5) Odd dimensions & container mismatch -> error
  editor::ExportConfig bad_cfg =
      editor::make_export_config(editor::ExportPreset::web_compat_h264, "bad.webm");
  bad_cfg.container.format = "webm";
  bad_cfg.video.width = 1921U;
  bad_cfg.video.height = 1080U;
  const editor::PreflightReport r4 =
      editor::validate_preset_compatibility(sdr_ed, bad_cfg, mac_hw);
  EXPECT_FALSE(r4.ok());
  EXPECT_TRUE(has_diag(r4, editor::PreflightSeverity::error, "video.odd_dimensions"));
  EXPECT_TRUE(has_diag(r4, editor::PreflightSeverity::error, "container.codec_incompatible"));

  // 6) Landscape draft + fixed vertical preset -> aspect_ratio_mismatch warning
  editor::PreflightEnvironment landscape_env = mac_hw;
  landscape_env.canvas_width = 1920U;
  landscape_env.canvas_height = 1080U;
  const editor::ExportConfig tiktok =
      editor::make_export_config(editor::ExportPreset::tiktok_1080p_vertical, "tt.mp4");
  const editor::PreflightReport r5 =
      editor::validate_preset_compatibility(sdr_ed, tiktok, landscape_env);
  EXPECT_TRUE(r5.ok());
  EXPECT_TRUE(has_diag(r5, editor::PreflightSeverity::warning, "video.aspect_ratio_mismatch"));
}

TEST(Presets, DraftCanvasSemanticPresetParsing) {
  auto parse_canvas = [](std::string_view canvas_json) {
    const std::string doc =
        std::string(R"json({"version":1,"canvas":)json") + std::string(canvas_json) +
        R"json(,"assets":{},"tracks":[]})json";
    return draft::parse_draft(doc);
  };

  auto r_vert = parse_canvas(R"json({"preset":"1080p","aspect":"9:16"})json");
  ASSERT_TRUE(r_vert.has_value());
  EXPECT_EQ(r_vert.value().document.media->canvas.width, 1080U);
  EXPECT_EQ(r_vert.value().document.media->canvas.height, 1920U);

  auto r_4k = parse_canvas(R"json({"preset":"4k"})json");
  ASSERT_TRUE(r_4k.has_value());
  EXPECT_EQ(r_4k.value().document.media->canvas.width, 3840U);
  EXPECT_EQ(r_4k.value().document.media->canvas.height, 2160U);

  auto r_sq = parse_canvas(R"json({"preset":"720p","aspect":"1:1"})json");
  ASSERT_TRUE(r_sq.has_value());
  EXPECT_EQ(r_sq.value().document.media->canvas.width, 720U);
  EXPECT_EQ(r_sq.value().document.media->canvas.height, 720U);

  auto r_bad = parse_canvas(R"json({"preset":"999p"})json");
  EXPECT_FALSE(r_bad.has_value());
}
