// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <array>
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
#include "yacut/config.hpp"
extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
}
#include "yacut/core/platform/atomic_file.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/export_subtitle.hpp"
#include "yacut/editor/exporter.hpp"
#include "yacut/editor/media_probe.hpp"
#include "yacut/editor/presets.hpp"
#include "yacut/ffmpeg/muxer.hpp"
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
  json.push_back('}');
  return json;
}

std::filesystem::path mp4_or_mov_path(const std::filesystem::path& dir, std::string_view stem) {
#if YACUT_ALLOW_GPL_CODECS
  return dir / (std::string(stem) + ".mp4");
#else
  return dir / (std::string(stem) + ".mov");
#endif
}

void configure_commercial_safe_video(editor::ExportConfig& cfg, bool mp4_container) {
#if !YACUT_ALLOW_GPL_CODECS
  if (mp4_container) {
    cfg.container.format = "mov";
  }
  cfg.video.codec = hal::VideoCodec::prores;
  cfg.video.profile = hal::VideoProfile::prores_422;
#else
  (void)cfg;
  (void)mp4_container;
#endif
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

  // Overlapping tracks warning MUST still fire when >=2 track_ids are specified.
  burn_cfg.subtitle.track_ids = {"sub_en", "sub_zh"};
  const auto r_multi_overlap = editor::validate_preset_compatibility(ed_cfg, burn_cfg, env);
  EXPECT_TRUE(has_diag(r_multi_overlap, editor::PreflightSeverity::warning,
                       "subtitle.overlapping_tracks"));

  // Blank track_id triggers unknown_track_id error.
  burn_cfg.subtitle.track_ids = {"   "};
  const auto r_blank_id = editor::validate_preset_compatibility(ed_cfg, burn_cfg, env);
  EXPECT_FALSE(r_blank_id.ok());
  EXPECT_TRUE(has_diag(r_blank_id, editor::PreflightSeverity::error, "subtitle.unknown_track_id"));

  // Unused soft_codec when mode != soft_mux emits warning.
  editor::ExportConfig unused_codec_cfg =
      editor::make_export_config(editor::ExportPreset::web_compat_h264, "out.mp4");
  unused_codec_cfg.subtitle.mode = editor::SubtitleExportMode::none;
  unused_codec_cfg.subtitle.soft_codec = editor::SubtitleSoftCodec::ass;
  const auto r_unused = editor::validate_preset_compatibility(ed_cfg, unused_codec_cfg, env);
  EXPECT_TRUE(r_unused.ok());
  EXPECT_TRUE(
      has_diag(r_unused, editor::PreflightSeverity::warning, "subtitle.unused_soft_codec"));

  // ProRes master/proxy & Alpha presets default subtitle.mode = none.
  for (editor::ExportPreset p : {editor::ExportPreset::master_prores_422_hq,
                                 editor::ExportPreset::master_prores_4444_alpha,
                                 editor::ExportPreset::proxy_prores,
                                 editor::ExportPreset::alpha_webm_vp9,
                                 editor::ExportPreset::alpha_apple_hevc}) {
    const editor::ExportConfig pcfg = editor::make_export_config(p, "out.mov");
    EXPECT_EQ(pcfg.subtitle.mode, editor::SubtitleExportMode::none);
  }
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
  const std::filesystem::path no_sub_path = mp4_or_mov_path(dir, "no_sub");
  editor::ExportConfig default_cfg{};
  default_cfg.output_path = core::path_to_utf8(no_sub_path);
  default_cfg.audio.enabled = false;
  configure_commercial_safe_video(default_cfg, /*mp4_container=*/true);
  EXPECT_EQ(default_cfg.subtitle.mode, editor::SubtitleExportMode::burn_in);
  EXPECT_TRUE(run_export_sync(ed, default_cfg).ok());
  EXPECT_TRUE(std::filesystem::exists(no_sub_path));

  // 2) Draft WITH subtitle tracks: burn_in succeeds in Phase 1B.
  ASSERT_TRUE(ed.load(make_draft_with_subtitles("clip-a.mp4", "")).ok());
  const std::filesystem::path burn_ok_path = mp4_or_mov_path(dir, "burn_ok");
  editor::ExportConfig burn_cfg{};
  burn_cfg.output_path = core::path_to_utf8(burn_ok_path);
  burn_cfg.audio.enabled = false;
  configure_commercial_safe_video(burn_cfg, /*mp4_container=*/true);
  const core::Status burn_st = run_export_sync(ed, burn_cfg);
  EXPECT_TRUE(burn_st.ok());
  EXPECT_TRUE(std::filesystem::exists(burn_ok_path));

  // 3) none + sidecar SRT with export_in=200ms trims and shifts cues cleanly.
  editor::ExportConfig sidecar_cfg{};
  sidecar_cfg.output_path = core::path_to_utf8(mp4_or_mov_path(dir, "clean"));
  sidecar_cfg.audio.enabled = false;
  configure_commercial_safe_video(sidecar_cfg, /*mp4_container=*/true);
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
  configure_commercial_safe_video(mkv_cfg, /*mp4_container=*/false);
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

  // 3) MP4/MOV soft_mux (auto -> mov_text) with 2 tracks.
  editor::ExportConfig mp4_cfg{};
  mp4_cfg.output_path = core::path_to_utf8(mp4_or_mov_path(dir, "dual"));
  mp4_cfg.container.format = "mp4";
  mp4_cfg.audio.enabled = false;
  configure_commercial_safe_video(mp4_cfg, /*mp4_container=*/true);
  mp4_cfg.subtitle.mode = editor::SubtitleExportMode::soft_mux;
  mp4_cfg.subtitle.soft_codec = editor::SubtitleSoftCodec::auto_select;
  ASSERT_TRUE(run_export_sync(ed, mp4_cfg).ok());
  auto mp4_probe = editor::probe_media(mp4_cfg.output_path);
  ASSERT_TRUE(mp4_probe.has_value());
  ASSERT_EQ(mp4_probe.value().subtitle_streams.size(), 2U);
  EXPECT_EQ(mp4_probe.value().subtitle_streams[0].codec_name, "mov_text");
  EXPECT_EQ(mp4_probe.value().subtitle_streams[0].language, "eng");
  EXPECT_EQ(mp4_probe.value().subtitle_streams[1].codec_name, "mov_text");
#if YACUT_ALLOW_GPL_CODECS
  EXPECT_EQ(mp4_probe.value().subtitle_streams[1].language, "zho");
#else
  // QuickTime MOV mdhd uses legacy Mac language IDs (which map "chi" rather than ISO-639-2/T
  // "zho", so FFmpeg's MOV muxer leaves mdhd language unset or "chi"); "zho" round-trip is
  // already verified in the MKV soft_mux assertion above.
  EXPECT_TRUE(mp4_probe.value().subtitle_streams[1].language.empty() ||
              mp4_probe.value().subtitle_streams[1].language == "zho" ||
              mp4_probe.value().subtitle_streams[1].language == "chi");
#endif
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
    return std::system(("\"" + inner + "\" > nul 2>&1").c_str());  // NOLINT(bugprone-command-processor)
#else
    return std::system((inner + " > /dev/null 2>&1").c_str());  // NOLINT(bugprone-command-processor)
#endif
  };
  const std::string draft_arg = "\"" + core::path_to_utf8(draft_path) + "\"";
  const std::string out_mp4 = "\"" + core::path_to_utf8(dir / "cli_out.mp4") + "\"";

  EXPECT_NE(run_cli("export " + draft_arg + " -o " + out_mp4 + " --subtitles bogus --json"), 0);
  EXPECT_NE(run_cli("export " + draft_arg + " -o " + out_mp4 +
                    " --subtitles soft --subtitle-codec vtt --json"),
            0);
#if YACUT_ALLOW_GPL_CODECS
  const std::filesystem::path cli_out_path = dir / "cli_out.mp4";
  const std::string cli_preset_flag;
#else
  const std::filesystem::path cli_out_path = dir / "cli_out.mov";
  const std::string cli_preset_flag = " --preset proxy_prores";
#endif
  const std::string cli_out_arg = "\"" + core::path_to_utf8(cli_out_path) + "\"";
  EXPECT_EQ(run_cli("export " + draft_arg + " -o " + cli_out_arg + cli_preset_flag +
                    " --subtitles none --subtitle-sidecar vtt --subtitle-tracks sub_en"
                    " --no-audio --cpu --json"),
            0);
  EXPECT_TRUE(std::filesystem::exists(cli_out_path));
  EXPECT_TRUE(std::filesystem::exists(dir / "cli_out.vtt"));
}
#endif

TEST(SubtitleExport, AssPlayResPreservationWordsTrimmingSidecarDedupAndMuxerMetadata) {
  const std::filesystem::path dir = make_test_dir("p0_fixes");

  // 1) External ASS PlayRes preservation & word-level timestamp trimming.
  const std::filesystem::path ass_path = dir / "karaoke.ass";
  write_file_text(
      ass_path,
      "[Script Info]\nPlayResX: 1280\nPlayResY: 720\nScaledBorderAndShadow: no\nWrapStyle: 2\n\n"
      "[V4+ Styles]\n"
      "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, "
      "BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, "
      "BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\n"
      "Style: Default,Inter,48,&H00FFFFFF,&H0000FFFF,&H00000000,&H00000000,0,0,0,0,"
      "100,100,0,0,1,2,1,2,20,20,30,1\n\n"
      "[Events]\n"
      "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
      "Dialogue: 0,0:00:01.00,0:00:04.00,Default,,0,0,0,,{\\pos(640,360)}{\\k100}One "
      "{\\k100}Two {\\k100}Three\n");

  editor::EditorContent content{};
  content.canvas_width = 1920U;
  content.canvas_height = 1080U;
  editor::SubtitleTrackEntry ass_track{};
  ass_track.id = "sub_ass";
  ass_track.language = "en";
  ass_track.asset_path = core::path_to_utf8(ass_path);
  content.subtitle_tracks.push_back(ass_track);

  editor::ExportConfig cfg{};
  cfg.subtitle.mode = editor::SubtitleExportMode::none;
  cfg.subtitle.sidecar_format = editor::SubtitleSidecarFormat::ass;

  // Unknown track_id rejected.
  cfg.subtitle.track_ids = {"nonexistent"};
  auto bad_id = editor::detail::prepare_subtitle_export(
      content, cfg, std::chrono::milliseconds(0), std::chrono::milliseconds(5000));
  ASSERT_FALSE(bad_id.has_value());
  EXPECT_EQ(bad_id.error(), core::ErrorCode::invalid_argument);

  // Pure external ASS preserves PlayResX/Y (1280x720) and trims+shifts cue.words[] by -1500ms.
  cfg.subtitle.track_ids.clear();
  auto prep = editor::detail::prepare_subtitle_export(
      content, cfg, std::chrono::milliseconds(1500), std::chrono::milliseconds(3500));
  ASSERT_TRUE(prep.has_value());
  ASSERT_EQ(prep.value().tracks.size(), 1U);
  const auto& doc = prep.value().tracks[0].document;
  EXPECT_EQ(doc.play_res_x, 1280);
  EXPECT_EQ(doc.play_res_y, 720);
  EXPECT_FALSE(doc.scaled_border_and_shadow);
  EXPECT_EQ(doc.wrap_style, 2);
  ASSERT_EQ(doc.cues.size(), 1U);
  EXPECT_EQ(doc.cues[0].start, std::chrono::milliseconds(0));
  EXPECT_EQ(doc.cues[0].end, std::chrono::milliseconds(2000));
  ASSERT_EQ(doc.cues[0].words.size(), 3U);
  EXPECT_EQ(doc.cues[0].words[0].text, "One");
  EXPECT_EQ(doc.cues[0].words[0].start, std::chrono::milliseconds(0));
  EXPECT_EQ(doc.cues[0].words[0].end, std::chrono::milliseconds(500));
  EXPECT_EQ(doc.cues[0].words[1].text, "Two");
  EXPECT_EQ(doc.cues[0].words[1].start, std::chrono::milliseconds(500));
  EXPECT_EQ(doc.cues[0].words[1].end, std::chrono::milliseconds(1500));
  EXPECT_EQ(doc.cues[0].words[2].text, "Three");
  EXPECT_EQ(doc.cues[0].words[2].start, std::chrono::milliseconds(1500));
  EXPECT_EQ(doc.cues[0].words[2].end, std::chrono::milliseconds(2000));

  // 2) Case-insensitive multi-track sidecar deduplication (en vs EN, sub/1 vs sub:1).
  editor::detail::PreparedSubtitleExport multi{};
  multi.has_active_tracks = true;
  auto make_track = [](std::string id, std::string lang) {
    editor::detail::PreparedSubtitleTrack t{};
    t.track_id = std::move(id);
    t.language = std::move(lang);
    text::SubtitleCue cue{};
    cue.start = std::chrono::milliseconds(0);
    cue.end = std::chrono::milliseconds(1000);
    cue.text = "Hello";
    t.document.cues.push_back(std::move(cue));
    return t;
  };
  multi.tracks.push_back(make_track("sub/1", "en"));
  multi.tracks.push_back(make_track("sub:1", "EN"));
  multi.tracks.push_back(make_track("en", ""));
  auto written = editor::detail::write_subtitle_sidecars(
      multi, dir / "movie.mp4", editor::SubtitleSidecarFormat::srt);
  ASSERT_TRUE(written.has_value());
  ASSERT_EQ(written.value().size(), 3U);
  EXPECT_NE(written.value()[0], written.value()[1]);
  EXPECT_NE(written.value()[1], written.value()[2]);
  EXPECT_NE(written.value()[0], written.value()[2]);
  for (const auto& p : written.value()) {
    EXPECT_TRUE(std::filesystem::exists(p));
  }

  // 3) Muxer expanded ISO-639-1->639-2/T (nl->nld, uk->ukr) + BCP-47 + dispositions.
  const std::filesystem::path mkv_path = dir / "meta.mkv";
  ffmpeg::Muxer muxer;
  hal::StreamParams s0{};
  s0.kind = hal::StreamKind::subtitle;
  s0.subtitle.codec = hal::SubtitleCodec::subrip;
  s0.subtitle.language = "nl";
  s0.subtitle.title = "Dutch";
  s0.subtitle.is_default = true;
  s0.subtitle.is_forced = true;

  hal::StreamParams s1{};
  s1.kind = hal::StreamKind::subtitle;
  s1.subtitle.codec = hal::SubtitleCodec::subrip;
  s1.subtitle.language = "uk";
  s1.subtitle.bcp47_language = "uk-UA";
  s1.subtitle.title = "Ukrainian SDH";
  s1.subtitle.is_hearing_impaired = true;

  const std::array<hal::StreamParams, 2> streams = {s0, s1};
  ASSERT_TRUE(muxer.open(core::path_to_utf8(mkv_path), "mkv", streams).ok());
  ASSERT_TRUE(muxer.write_header().ok());
  const std::vector<std::uint8_t> payload_bytes = {'H', 'e', 'l', 'l', 'o'};
  for (std::uint8_t si = 0; si < 2U; ++si) {
    hal::EncodedPacket pkt{};
    pkt.data = payload_bytes;
    pkt.pts = std::chrono::milliseconds(100);
    pkt.dts = std::chrono::milliseconds(100);
    pkt.raw_pts = 100;
    pkt.raw_dts = 100;
    pkt.raw_duration = 500;
    pkt.time_base_num = 1U;
    pkt.time_base_den = 1000U;
    pkt.stream_index = si;
    pkt.kind = hal::StreamKind::subtitle;
    pkt.is_key_frame = true;
    pkt.bitstream_format = hal::BitstreamFormat::raw_packet;
    ASSERT_TRUE(muxer.submit_packet(pkt).ok());
  }
  ASSERT_TRUE(muxer.write_trailer().ok());
  muxer.close();

  AVFormatContext* fmt = nullptr;
  ASSERT_EQ(avformat_open_input(&fmt, core::path_to_utf8(mkv_path).c_str(), nullptr, nullptr), 0);
  ASSERT_TRUE(fmt != nullptr);
  ASSERT_TRUE(avformat_find_stream_info(fmt, nullptr) >= 0);
  ASSERT_EQ(fmt->nb_streams, 2U);

  const AVStream* st0 = fmt->streams[0];
  const AVStream* st1 = fmt->streams[1];
  const AVDictionaryEntry* lang0 = av_dict_get(st0->metadata, "language", nullptr, 0);
  const AVDictionaryEntry* lang1 = av_dict_get(st1->metadata, "language", nullptr, 0);
  ASSERT_TRUE(lang0 != nullptr);
  ASSERT_TRUE(lang1 != nullptr);
  // ISO 639-2/T ("nld") 与 ISO 639-2/B ("dut") 均为合法荷兰语代码（FFmpeg master 规范化为 dut）。
  EXPECT_TRUE(std::string_view(lang0->value) == "nld" ||
              std::string_view(lang0->value) == "dut");
  EXPECT_EQ(std::string_view(lang1->value), "ukr");
  EXPECT_TRUE((static_cast<unsigned>(st0->disposition) &
               static_cast<unsigned>(AV_DISPOSITION_DEFAULT)) != 0U);
  EXPECT_TRUE((static_cast<unsigned>(st0->disposition) &
               static_cast<unsigned>(AV_DISPOSITION_FORCED)) != 0U);
  EXPECT_TRUE((static_cast<unsigned>(st1->disposition) &
               static_cast<unsigned>(AV_DISPOSITION_HEARING_IMPAIRED)) != 0U);
  avformat_close_input(&fmt);
}
