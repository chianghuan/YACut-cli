// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "support/test_framework.hpp"
#include "yacut/core/platform/atomic_file.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/exporter.hpp"
#include "yacut/editor/media_probe.hpp"
#include "yacut/editor/presets.hpp"
#include "yacut/text/subtitle_codec.hpp"

namespace {

using namespace yacut;

class LocalOpener final : public draft::AssetOpener {
 public:
  core::Status open(std::string_view, std::string_view path) override {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(core::utf8_to_path(path), ec) || ec) {
      return core::ErrorCode::container_open_failed;
    }
    return {};
  }
};

bool has_diag(const editor::PreflightReport& report, editor::PreflightSeverity sev,
              std::string_view code) {
  return std::any_of(report.diagnostics.begin(), report.diagnostics.end(),
                     [sev, code](const editor::PreflightDiagnostic& d) {
                       return d.severity == sev && d.code == code;
                     });
}

std::filesystem::path find_clip_a() {
  const std::filesystem::path candidates[] = {
      std::filesystem::path("tests/data/media/clip-a.mp4"),
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests/data/media/clip-a.mp4",
  };
  for (const auto& p : candidates) {
    if (std::filesystem::exists(p)) {
      return std::filesystem::absolute(p);
    }
  }
  return {};
}

std::filesystem::path make_test_dir(std::string_view name) {
  std::filesystem::path base = std::filesystem::temp_directory_path();
  if (const char* env_dir = std::getenv("YACUT_TEST_OUTPUT_DIR");
      env_dir != nullptr && *env_dir != '\0') {
    base = core::utf8_to_path(env_dir);
  }
  const std::filesystem::path dir = base / "subtitle_export_tests" / core::utf8_to_path(name);
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir, ec);
  return dir;
}

std::string read_file_text(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void write_file_text(const std::filesystem::path& path, std::string_view content) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string make_draft_with_subtitles(std::string_view video_rel, std::string_view srt_rel) {
  std::string json = R"json({"version":1,"canvas":{"width":320,"height":180},"assets":{"v1":{"path":")json" +
                     std::string(video_rel) + R"json("})json";
  if (!srt_rel.empty()) {
    json += R"json(,"s1":{"path":")json" + std::string(srt_rel) +
            R"json(","kind":"subtitle","language":"zh-Hans"})json";
  }
  json += R"json(},"tracks":[{"id":"v_main","kind":"video","clips":[
    {"id":"c1","type":"video","asset":"v1","timeline":{"start":0,"end":1000},"source":{"in":0}}]},
    {"id":"sub_en","kind":"subtitle","language":"en","clips":[
    {"id":"t1","type":"text","timeline":{"start":100,"end":500},"text":"Hello world"},
    {"id":"t2","type":"text","timeline":{"start":600,"end":950},"text":"Second line"}]}])json";
  if (!srt_rel.empty()) {
    json.pop_back();
    json += R"json(,{"id":"sub_zh","kind":"subtitle","language":"zh-Hans","asset":"s1"}])json";
  }
  json += "}";
  return json;
}

core::Status run_export_sync(editor::YACutEditor& ed, const editor::ExportConfig& cfg) {
  if (const core::Status st = ed.attach_exporter(cfg); !st.ok()) {
    return st;
  }
  core::Status st = ed.exporter().start();
  if (st.ok()) {
    st = ed.exporter().wait();
  }
  static_cast<void>(ed.detach_target());
  return st;
}

}  // namespace

TEST(SubtitleExport, PreflightValidationRules) {
  const editor::EditorConfig ed_cfg =
      editor::make_editor_config(editor::WorkflowPreset::sdr_rec709);
  editor::PreflightEnvironment env = editor::default_preflight_environment();

  // Audio-only: burn_in and soft_mux forbidden; none + sidecar allowed.
  editor::ExportConfig audio_cfg =
      editor::make_export_config(editor::ExportPreset::audio_master_wav, "out.wav");
  EXPECT_EQ(audio_cfg.subtitle.mode, editor::SubtitleExportMode::none);
  audio_cfg.subtitle.sidecar_format = editor::SubtitleSidecarFormat::srt;
  EXPECT_TRUE(editor::validate_preset_compatibility(ed_cfg, audio_cfg, env).ok());

  audio_cfg.subtitle.mode = editor::SubtitleExportMode::burn_in;
  const auto r_audio_burn = editor::validate_preset_compatibility(ed_cfg, audio_cfg, env);
  EXPECT_FALSE(r_audio_burn.ok());
  EXPECT_TRUE(
      has_diag(r_audio_burn, editor::PreflightSeverity::error, "subtitle.audio_only_incompatible"));

  audio_cfg.subtitle.mode = editor::SubtitleExportMode::soft_mux;
  const auto r_audio_soft = editor::validate_preset_compatibility(ed_cfg, audio_cfg, env);
  EXPECT_FALSE(r_audio_soft.ok());
  EXPECT_TRUE(
      has_diag(r_audio_soft, editor::PreflightSeverity::error, "subtitle.audio_only_incompatible"));

  // MP4 soft_mux: mov_text/auto ok; webvtt/subrip/ass error.
  editor::ExportConfig mp4_cfg =
      editor::make_export_config(editor::ExportPreset::web_compat_h264, "out.mp4");
  mp4_cfg.subtitle.mode = editor::SubtitleExportMode::soft_mux;
  mp4_cfg.subtitle.soft_codec = editor::SubtitleSoftCodec::auto_select;
  EXPECT_TRUE(editor::validate_preset_compatibility(ed_cfg, mp4_cfg, env).ok());
  mp4_cfg.subtitle.soft_codec = editor::SubtitleSoftCodec::webvtt;
  const auto r_mp4_vtt = editor::validate_preset_compatibility(ed_cfg, mp4_cfg, env);
  EXPECT_FALSE(r_mp4_vtt.ok());
  EXPECT_TRUE(has_diag(r_mp4_vtt, editor::PreflightSeverity::error, "subtitle.codec_incompatible"));

  // MKV soft_mux: subrip/ass/webvtt ok; mov_text error.
  editor::ExportConfig mkv_cfg = mp4_cfg;
  mkv_cfg.container.format = "mkv";
  mkv_cfg.subtitle.soft_codec = editor::SubtitleSoftCodec::ass;
  EXPECT_TRUE(editor::validate_preset_compatibility(ed_cfg, mkv_cfg, env).ok());
  mkv_cfg.subtitle.soft_codec = editor::SubtitleSoftCodec::mov_text;
  EXPECT_FALSE(editor::validate_preset_compatibility(ed_cfg, mkv_cfg, env).ok());

  // WebM soft_mux: webvtt/auto ok; ass/mov_text error.
  editor::ExportConfig webm_cfg =
      editor::make_export_config(editor::ExportPreset::alpha_webm_vp9, "out.webm");
  webm_cfg.subtitle.mode = editor::SubtitleExportMode::soft_mux;
  webm_cfg.subtitle.soft_codec = editor::SubtitleSoftCodec::webvtt;
  EXPECT_TRUE(editor::validate_preset_compatibility(ed_cfg, webm_cfg, env).ok());
  webm_cfg.subtitle.soft_codec = editor::SubtitleSoftCodec::ass;
  EXPECT_FALSE(editor::validate_preset_compatibility(ed_cfg, webm_cfg, env).ok());

  // Overlapping tracks warning in burn_in mode when track_ids is empty.
  editor::ExportConfig burn_cfg =
      editor::make_export_config(editor::ExportPreset::web_compat_h264, "out.mp4");
  env.has_overlapping_subtitle_tracks = true;
  const auto r_overlap = editor::validate_preset_compatibility(ed_cfg, burn_cfg, env);
  EXPECT_TRUE(r_overlap.ok());
  EXPECT_TRUE(
      has_diag(r_overlap, editor::PreflightSeverity::warning, "subtitle.overlapping_tracks"));
  burn_cfg.subtitle.track_ids = {"sub_en"};
  const auto r_filtered = editor::validate_preset_compatibility(ed_cfg, burn_cfg, env);
  EXPECT_FALSE(
      has_diag(r_filtered, editor::PreflightSeverity::warning, "subtitle.overlapping_tracks"));
}

TEST(SubtitleExport, BurnInGuardAndSidecarExport) {
  const std::filesystem::path clip_a = find_clip_a();
  ASSERT_FALSE(clip_a.empty());
  const std::filesystem::path dir = make_test_dir("burn_and_sidecar");
  const std::filesystem::path video_copy = dir / "clip-a.mp4";
  std::filesystem::copy_file(clip_a, video_copy, std::filesystem::copy_options::overwrite_existing);

  editor::EditorConfig ed_cfg{};
  ed_cfg.asset_opener = std::make_shared<LocalOpener>();
  ed_cfg.resource_root = core::path_to_utf8(dir);
  ed_cfg.prefer_gpu = false;
  auto created = editor::YACutEditor::create(ed_cfg);
  ASSERT_TRUE(created.has_value());
  editor::YACutEditor& ed = *created.value();

  // 1) Draft WITHOUT subtitle tracks: default burn_in MUST succeed unchanged.
  const std::string no_sub_draft =
      R"json({"version":1,"canvas":{"width":320,"height":180},"assets":{"v1":{"path":"clip-a.mp4"}},)json"
      R"json("tracks":[{"id":"v1","kind":"video","clips":[{"id":"c1","type":"video","asset":"v1",
      "timeline":{"start":0,"end":500},"source":{"in":0}}]}]})json";
  ASSERT_TRUE(ed.load(no_sub_draft).ok());
  editor::ExportConfig default_cfg{};
  default_cfg.output_path = core::path_to_utf8(dir / "no_sub.mp4");
  default_cfg.audio.enabled = false;
  EXPECT_EQ(default_cfg.subtitle.mode, editor::SubtitleExportMode::burn_in);
  EXPECT_TRUE(run_export_sync(ed, default_cfg).ok());
  EXPECT_TRUE(std::filesystem::exists(dir / "no_sub.mp4"));

  // 2) Draft WITH subtitle tracks: burn_in fails with unsupported_format in Phase 1A.
  ASSERT_TRUE(ed.load(make_draft_with_subtitles("clip-a.mp4", "")).ok());
  editor::ExportConfig burn_cfg{};
  burn_cfg.output_path = core::path_to_utf8(dir / "burn_fail.mp4");
  burn_cfg.audio.enabled = false;
  const core::Status burn_st = run_export_sync(ed, burn_cfg);
  EXPECT_FALSE(burn_st.ok());
  EXPECT_EQ(burn_st.error(), core::ErrorCode::unsupported_format);

  // 3) none + sidecar SRT with export_in=200ms trims and shifts cues cleanly.
  editor::ExportConfig sidecar_cfg{};
  sidecar_cfg.output_path = core::path_to_utf8(dir / "clean.mp4");
  sidecar_cfg.audio.enabled = false;
  sidecar_cfg.export_in = std::chrono::milliseconds(200);
  sidecar_cfg.export_out = std::chrono::milliseconds(800);
  sidecar_cfg.subtitle.mode = editor::SubtitleExportMode::none;
  sidecar_cfg.subtitle.sidecar_format = editor::SubtitleSidecarFormat::srt;
  ASSERT_TRUE(run_export_sync(ed, sidecar_cfg).ok());
  const std::filesystem::path srt_out = dir / "clean.srt";
  ASSERT_TRUE(std::filesystem::exists(srt_out));
  auto parsed = text::parse_srt(read_file_text(srt_out));
  ASSERT_TRUE(parsed.has_value());
  ASSERT_EQ(parsed.value().document.cues.size(), 2U);
  EXPECT_EQ(parsed.value().document.cues[0].start, std::chrono::milliseconds(0));
  EXPECT_EQ(parsed.value().document.cues[0].end, std::chrono::milliseconds(300));
  EXPECT_EQ(parsed.value().document.cues[0].text, "Hello world");
  EXPECT_EQ(parsed.value().document.cues[1].start, std::chrono::milliseconds(400));
  EXPECT_EQ(parsed.value().document.cues[1].end, std::chrono::milliseconds(600));
  EXPECT_EQ(parsed.value().document.cues[1].text, "Second line");
}

TEST(SubtitleExport, SoftMuxMkvAndMp4RoundTripWithProbe) {
  const std::filesystem::path clip_a = find_clip_a();
  ASSERT_FALSE(clip_a.empty());
  const std::filesystem::path dir = make_test_dir("soft_mux");
  std::filesystem::copy_file(clip_a, dir / "clip-a.mp4",
                             std::filesystem::copy_options::overwrite_existing);
  write_file_text(dir / "zh.srt",
                  "1\n00:00:00,150 --> 00:00:00,850\n你好世界\n");

  editor::EditorConfig ed_cfg{};
  ed_cfg.asset_opener = std::make_shared<LocalOpener>();
  ed_cfg.resource_root = core::path_to_utf8(dir);
  ed_cfg.prefer_gpu = false;
  auto created = editor::YACutEditor::create(ed_cfg);
  ASSERT_TRUE(created.has_value());
  editor::YACutEditor& ed = *created.value();
  ASSERT_TRUE(ed.load(make_draft_with_subtitles("clip-a.mp4", "zh.srt")).ok());

  // 1) MKV soft_mux (subrip) with 2 tracks (inline + external SRT) + VTT sidecars.
  editor::ExportConfig mkv_cfg{};
  mkv_cfg.output_path = core::path_to_utf8(dir / "dual.mkv");
  mkv_cfg.container.format = "mkv";
  mkv_cfg.audio.enabled = false;
  mkv_cfg.subtitle.mode = editor::SubtitleExportMode::soft_mux;
  mkv_cfg.subtitle.soft_codec = editor::SubtitleSoftCodec::auto_select;
  mkv_cfg.subtitle.sidecar_format = editor::SubtitleSidecarFormat::vtt;
  ASSERT_TRUE(run_export_sync(ed, mkv_cfg).ok());
  EXPECT_TRUE(std::filesystem::exists(dir / "dual.en.vtt"));
  EXPECT_TRUE(std::filesystem::exists(dir / "dual.zh-Hans.vtt"));

  auto mkv_probe = editor::probe_media(mkv_cfg.output_path);
  ASSERT_TRUE(mkv_probe.has_value());
  ASSERT_EQ(mkv_probe.value().subtitle_streams.size(), 2U);
  EXPECT_EQ(mkv_probe.value().subtitle_streams[0].codec_name, "subrip");
  EXPECT_EQ(mkv_probe.value().subtitle_streams[0].language, "eng");
  EXPECT_EQ(mkv_probe.value().subtitle_streams[1].codec_name, "subrip");
  EXPECT_EQ(mkv_probe.value().subtitle_streams[1].language, "zho");

  // 2) MKV soft_mux (ASS) filtered by track_ids={"sub_en"}.
  editor::ExportConfig ass_cfg = mkv_cfg;
  ass_cfg.output_path = core::path_to_utf8(dir / "single_ass.mkv");
  ass_cfg.subtitle.soft_codec = editor::SubtitleSoftCodec::ass;
  ass_cfg.subtitle.sidecar_format = editor::SubtitleSidecarFormat::none;
  ass_cfg.subtitle.track_ids = {"sub_en"};
  ASSERT_TRUE(run_export_sync(ed, ass_cfg).ok());
  auto ass_probe = editor::probe_media(ass_cfg.output_path);
  ASSERT_TRUE(ass_probe.has_value());
  ASSERT_EQ(ass_probe.value().subtitle_streams.size(), 1U);
  EXPECT_EQ(ass_probe.value().subtitle_streams[0].codec_name, "ass");
  EXPECT_EQ(ass_probe.value().subtitle_streams[0].language, "eng");

  // 3) MP4 soft_mux (auto -> mov_text) with 2 tracks.
  editor::ExportConfig mp4_cfg{};
  mp4_cfg.output_path = core::path_to_utf8(dir / "dual.mp4");
  mp4_cfg.container.format = "mp4";
  mp4_cfg.audio.enabled = false;
  mp4_cfg.subtitle.mode = editor::SubtitleExportMode::soft_mux;
  mp4_cfg.subtitle.soft_codec = editor::SubtitleSoftCodec::auto_select;
  ASSERT_TRUE(run_export_sync(ed, mp4_cfg).ok());
  auto mp4_probe = editor::probe_media(mp4_cfg.output_path);
  ASSERT_TRUE(mp4_probe.has_value());
  ASSERT_EQ(mp4_probe.value().subtitle_streams.size(), 2U);
  EXPECT_EQ(mp4_probe.value().subtitle_streams[0].codec_name, "mov_text");
  EXPECT_EQ(mp4_probe.value().subtitle_streams[0].language, "eng");
  EXPECT_EQ(mp4_probe.value().subtitle_streams[1].codec_name, "mov_text");
  EXPECT_EQ(mp4_probe.value().subtitle_streams[1].language, "zho");
}

#ifdef YACUT_CLI_EXE_PATH
TEST(SubtitleExport, CliFlagsAndSidecar) {
  const std::filesystem::path clip_a = find_clip_a();
  ASSERT_FALSE(clip_a.empty());
  const std::filesystem::path dir = make_test_dir("cli_flags");
  std::filesystem::copy_file(clip_a, dir / "clip-a.mp4",
                             std::filesystem::copy_options::overwrite_existing);
  const std::filesystem::path draft_path = dir / "draft.json";
  write_file_text(draft_path, make_draft_with_subtitles("clip-a.mp4", ""));

  auto run_cli = [](const std::string& flags) -> int {
    const std::string inner = std::string("\"") + YACUT_CLI_EXE_PATH + "\" " + flags;
#if defined(_WIN32)
    return std::system(("\"" + inner + "\" > nul 2>&1").c_str());
#else
    return std::system((inner + " > /dev/null 2>&1").c_str());
#endif
  };
  const std::string draft_arg = "\"" + core::path_to_utf8(draft_path) + "\"";
  const std::string out_mp4 = "\"" + core::path_to_utf8(dir / "cli_out.mp4") + "\"";

  EXPECT_NE(run_cli("export " + draft_arg + " -o " + out_mp4 + " --subtitles bogus --json"), 0);
  EXPECT_NE(run_cli("export " + draft_arg + " -o " + out_mp4 +
                    " --subtitles soft --subtitle-codec vtt --json"),
            0);
  EXPECT_EQ(run_cli("export " + draft_arg + " -o " + out_mp4 +
                    " --subtitles none --subtitle-sidecar vtt --subtitle-tracks sub_en"
                    " --no-audio --cpu --json"),
            0);
  EXPECT_TRUE(std::filesystem::exists(dir / "cli_out.mp4"));
  EXPECT_TRUE(std::filesystem::exists(dir / "cli_out.vtt"));
}
#endif
