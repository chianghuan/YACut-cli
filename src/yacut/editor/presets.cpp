// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/config.hpp"
#include "yacut/editor/presets.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <string>
#include <utility>

namespace yacut::editor {
namespace {

constexpr std::array<WorkflowPresetInfo, 5> kWorkflowPresets = {{
    {WorkflowPreset::sdr_rec709, "sdr_rec709",
     "Standard BT.709 SDR editing (auto precision, 30 fps, built-in BT.2390 HDR->SDR)", 1920U,
     1080U},
    {WorkflowPreset::short_video_vertical, "short_video_vertical",
     "Vertical 9:16 short-form SDR editing (TikTok/Douyin/Reels/Shorts, 30 fps)", 1080U, 1920U},
    {WorkflowPreset::display_p3_wide, "display_p3_wide",
     "Wide-gamut Display P3 float16 linear editing (Apple/mobile ecosystem, 30 fps)", 1920U, 1080U},
    {WorkflowPreset::hdr_bt2020, "hdr_bt2020",
     "HDR10/HLG BT.2020 float16 linear passthrough editing (203-nit reference white, 30 fps)",
     3840U, 2160U},
    {WorkflowPreset::aces_2_0_cinema, "aces_2_0_cinema",
     "ACES 2.0 ACEScg (AP1 float16) scene-linear workflow with OCIO v2 (23.976 fps)", 3840U, 2160U},
}};

constexpr std::array<ExportPresetInfo, 17> kExportPresets = {{
    {ExportPreset::youtube_1080p_sdr, "youtube_1080p_sdr", "platform_sdr",
     "YouTube 1080p SDR (MP4 H.264 High, VBR 10-15 Mbps, BT.709, AAC 384k)", -14.0F},
    {ExportPreset::youtube_4k_sdr, "youtube_4k_sdr", "platform_sdr",
     "YouTube 4K SDR (MP4 H.264 High, VBR 40-60 Mbps, BT.709, AAC 384k)", -14.0F},
    {ExportPreset::tiktok_1080p_vertical, "tiktok_1080p_vertical", "platform_sdr",
     "TikTok/Douyin/Reels 1080x1920 30fps (MP4 H.264 High, VBR 12-18 Mbps, AAC 192k)", -14.0F},
    {ExportPreset::bilibili_1080p60, "bilibili_1080p60", "platform_sdr",
     "Bilibili 1080p60 SDR (MP4 H.264 High, VBR 12-16 Mbps, AAC 320k)", -14.0F},
    {ExportPreset::bilibili_4k60, "bilibili_4k60", "platform_sdr",
     "Bilibili 4K60 SDR (MP4 HEVC Main, VBR 25-40 Mbps, AAC 320k)", -14.0F},
    {ExportPreset::web_compat_h264, "web_compat_h264", "platform_sdr",
     "Universal Web H.264 MP4 (match canvas, standard auto bitrate, AAC 192k)", std::nullopt},
    {ExportPreset::web_modern_av1, "web_modern_av1", "platform_sdr",
     "Modern royalty-free Web AV1 MP4 (match canvas, high auto bitrate, AAC 192k)", std::nullopt},
    {ExportPreset::youtube_4k_hdr10, "youtube_4k_hdr10", "platform_hdr",
     "YouTube 4K HDR10 (MP4 HEVC Main10, VBR 50-75 Mbps, BT.2020 PQ + mdcv/clli, AAC 384k)",
     -14.0F},
    {ExportPreset::mobile_hdr_hlg, "mobile_hdr_hlg", "platform_hdr",
     "Mobile HDR HLG (MP4 HEVC Main10, high auto bitrate, BT.2020 HLG, AAC 192k)", -14.0F},
    {ExportPreset::master_prores_422_hq, "master_prores_422_hq", "master_proxy",
     "ProRes 422 HQ Mezzanine Master (MOV 10-bit 4:2:2 All-Intra, PCM f32le 48kHz)", std::nullopt},
    {ExportPreset::master_prores_4444_alpha, "master_prores_4444_alpha", "master_proxy",
     "ProRes 4444 Alpha Master (MOV 10-bit 4:4:4 + Straight Alpha All-Intra, PCM f32le 48kHz)",
     std::nullopt},
    {ExportPreset::proxy_prores, "proxy_prores", "master_proxy",
     "ProRes Proxy Editing Intermediate (MOV 10-bit All-Intra, PCM s16le 48kHz)", std::nullopt},
    {ExportPreset::alpha_webm_vp9, "alpha_webm_vp9", "alpha",
     "Web Transparent Sticker/Overlay (WebM VP9 Alpha, Opus 128k)", std::nullopt},
    {ExportPreset::alpha_apple_hevc, "alpha_apple_hevc", "alpha",
     "Apple Transparent HEVC (MOV HEVC Alpha 'muxa', macOS VideoToolbox only, AAC 192k)",
     std::nullopt},
    {ExportPreset::audio_master_wav, "audio_master_wav", "audio",
     "Audio Master WAV (PCM f32le 48kHz Stereo)", std::nullopt},
    {ExportPreset::audio_podcast_m4a, "audio_podcast_m4a", "audio",
     "Podcast Audio M4A (AAC-LC 48kHz Stereo 192k)", -16.0F},
    {ExportPreset::audio_asr_16k_wav, "audio_asr_16k_wav", "audio",
     "ASR / Whisper Speech Extraction WAV (PCM s16le 16kHz Mono)", std::nullopt},
}};

bool iequals_ascii(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.size(); ++i) {
    const auto ca = static_cast<unsigned char>(a[i]);
    const auto cb = static_cast<unsigned char>(b[i]);
    if (std::tolower(ca) != std::tolower(cb)) {
      return false;
    }
  }
  return true;
}

std::string to_lower_ascii(std::string_view s) {
  std::string out(s);
  for (char& ch : out) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return out;
}

hal::ColorInfo bt709_sdr_limited_8bit() noexcept {
  return hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                        hal::MatrixCoefficients::bt709, hal::ColorRange::limited,
                        hal::BitDepth::bit8, hal::AlphaMode::straight};
}

hal::ColorInfo bt709_sdr_limited_10bit() noexcept {
  return hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                        hal::MatrixCoefficients::bt709, hal::ColorRange::limited,
                        hal::BitDepth::bit10, hal::AlphaMode::straight};
}

hal::ColorInfo bt2020_pq_limited_10bit() noexcept {
  return hal::ColorInfo{hal::ColorPrimaries::bt2020, hal::TransferFunction::pq,
                        hal::MatrixCoefficients::bt2020_ncl, hal::ColorRange::limited,
                        hal::BitDepth::bit10, hal::AlphaMode::straight};
}

hal::ColorInfo bt2020_hlg_limited_10bit() noexcept {
  return hal::ColorInfo{hal::ColorPrimaries::bt2020, hal::TransferFunction::hlg,
                        hal::MatrixCoefficients::bt2020_ncl, hal::ColorRange::limited,
                        hal::BitDepth::bit10, hal::AlphaMode::straight};
}

bool is_hdr_transfer(hal::TransferFunction tf) noexcept {
  return tf == hal::TransferFunction::pq || tf == hal::TransferFunction::hlg;
}

void push_diag(PreflightReport& report, PreflightSeverity sev, std::string code,
               std::string message, std::string suggested_preset = {}) {
  report.diagnostics.push_back(PreflightDiagnostic{sev, std::move(code), std::move(message),
                                                   std::move(suggested_preset)});
}

}  // namespace

std::span<const WorkflowPresetInfo> list_workflow_presets() noexcept { return kWorkflowPresets; }

std::optional<WorkflowPreset> parse_workflow_preset(std::string_view name) noexcept {
  for (const auto& info : kWorkflowPresets) {
    if (iequals_ascii(info.name, name)) {
      return info.id;
    }
  }
  return std::nullopt;
}

std::string_view workflow_preset_name(WorkflowPreset preset) noexcept {
  return workflow_preset_info(preset).name;
}

const WorkflowPresetInfo& workflow_preset_info(WorkflowPreset preset) noexcept {
  const auto idx = static_cast<std::size_t>(preset);
  if (idx < kWorkflowPresets.size()) {
    return kWorkflowPresets[idx];
  }
  return kWorkflowPresets[0];
}

EditorConfig make_editor_config(WorkflowPreset preset, EditorConfig base) {
  switch (preset) {
    case WorkflowPreset::sdr_rec709:
    case WorkflowPreset::short_video_vertical:
      base.working_color_space = WorkingColorSpace::bt709_sdr;
      base.working_precision = WorkingPrecision::auto_detect;
      base.fps = core::RationalFps{30, 1};
      base.color_management = core::ColorManagementConfig{};
      break;
    case WorkflowPreset::display_p3_wide:
      base.working_color_space = WorkingColorSpace::display_p3;
      base.working_precision = WorkingPrecision::float16;
      base.fps = core::RationalFps{30, 1};
      base.color_management = core::ColorManagementConfig{};
      break;
    case WorkflowPreset::hdr_bt2020:
      base.working_color_space = WorkingColorSpace::bt2020_hdr;
      base.working_precision = WorkingPrecision::float16;
      base.fps = core::RationalFps{30, 1};
      base.color_management = core::ColorManagementConfig{};
      break;
    case WorkflowPreset::aces_2_0_cinema:
      base.working_color_space = WorkingColorSpace::aces_cg;
      base.working_precision = WorkingPrecision::float16;
      base.fps = core::RationalFps{24000, 1001};
      base.color_management = core::ColorManagementConfig{};
      base.color_management.enabled = true;
      break;
  }
  return base;
}

std::span<const ExportPresetInfo> list_export_presets() noexcept { return kExportPresets; }

std::optional<ExportPreset> parse_export_preset(std::string_view name) noexcept {
  for (const auto& info : kExportPresets) {
    if (iequals_ascii(info.name, name)) {
      return info.id;
    }
  }
  return std::nullopt;
}

std::string_view export_preset_name(ExportPreset preset) noexcept {
  return export_preset_info(preset).name;
}

const ExportPresetInfo& export_preset_info(ExportPreset preset) noexcept {
  const auto idx = static_cast<std::size_t>(preset);
  if (idx < kExportPresets.size()) {
    return kExportPresets[idx];
  }
  return kExportPresets[0];
}

ExportConfig make_export_config(ExportPreset preset, std::string output_path) {
  ExportConfig cfg{};
  cfg.output_path = std::move(output_path);
  cfg.container.format = "mp4";
  cfg.container.fast_start = true;
  cfg.video.enabled = true;
  cfg.video.color = bt709_sdr_limited_8bit();
  cfg.video.keyframe_interval = std::chrono::milliseconds{2000};
  cfg.video.closed_gop = true;
  cfg.audio.enabled = true;
  cfg.audio.codec = AudioExportCodec::aac_lc;
  cfg.audio.sample_rate = 48000U;
  cfg.audio.channel_count = 2U;
  cfg.audio.bitrate_bps = 192000U;
  cfg.audio.target_lufs = export_preset_info(preset).target_lufs;

  switch (preset) {
    case ExportPreset::youtube_1080p_sdr:
      cfg.video.codec = hal::VideoCodec::h264;
      cfg.video.profile = hal::VideoProfile::h264_high;
      cfg.video.resolution_preset = ResolutionPreset::p1080;
      cfg.video.max_b_frames = 2;
      cfg.video.rate_control.mode = hal::VideoRateControlMode::vbr;
      cfg.video.rate_control.target_bitrate_bps = 10'000'000ULL;
      cfg.video.rate_control.max_bitrate_bps = 15'000'000ULL;
      cfg.audio.bitrate_bps = 384000U;
      break;

    case ExportPreset::youtube_4k_sdr:
      cfg.video.codec = hal::VideoCodec::h264;
      cfg.video.profile = hal::VideoProfile::h264_high;
      cfg.video.resolution_preset = ResolutionPreset::p2160_4k;
      cfg.video.max_b_frames = 2;
      cfg.video.rate_control.mode = hal::VideoRateControlMode::vbr;
      cfg.video.rate_control.target_bitrate_bps = 40'000'000ULL;
      cfg.video.rate_control.max_bitrate_bps = 60'000'000ULL;
      cfg.audio.bitrate_bps = 384000U;
      break;

    case ExportPreset::tiktok_1080p_vertical:
      cfg.video.codec = hal::VideoCodec::h264;
      cfg.video.profile = hal::VideoProfile::h264_high;
      cfg.video.width = 1080U;
      cfg.video.height = 1920U;
      cfg.video.fps = core::RationalFps{30, 1};
      cfg.video.max_b_frames = 2;
      cfg.video.rate_control.mode = hal::VideoRateControlMode::vbr;
      cfg.video.rate_control.target_bitrate_bps = 12'000'000ULL;
      cfg.video.rate_control.max_bitrate_bps = 18'000'000ULL;
      cfg.audio.bitrate_bps = 192000U;
      break;

    case ExportPreset::bilibili_1080p60:
      cfg.video.codec = hal::VideoCodec::h264;
      cfg.video.profile = hal::VideoProfile::h264_high;
      cfg.video.resolution_preset = ResolutionPreset::p1080;
      cfg.video.fps = core::RationalFps{60, 1};
      cfg.video.max_b_frames = 2;
      cfg.video.rate_control.mode = hal::VideoRateControlMode::vbr;
      cfg.video.rate_control.target_bitrate_bps = 12'000'000ULL;
      cfg.video.rate_control.max_bitrate_bps = 16'000'000ULL;
      cfg.audio.bitrate_bps = 320000U;
      break;

    case ExportPreset::bilibili_4k60:
      cfg.video.codec = hal::VideoCodec::hevc;
      cfg.video.profile = hal::VideoProfile::hevc_main;
      cfg.video.resolution_preset = ResolutionPreset::p2160_4k;
      cfg.video.fps = core::RationalFps{60, 1};
      cfg.video.max_b_frames = 2;
      cfg.video.rate_control.mode = hal::VideoRateControlMode::vbr;
      cfg.video.rate_control.target_bitrate_bps = 25'000'000ULL;
      cfg.video.rate_control.max_bitrate_bps = 40'000'000ULL;
      cfg.audio.bitrate_bps = 320000U;
      break;

    case ExportPreset::web_compat_h264:
      cfg.video.codec = hal::VideoCodec::h264;
      cfg.video.profile = hal::VideoProfile::h264_high;
      cfg.video.rate_control.mode = hal::VideoRateControlMode::preset_auto;
      cfg.video.rate_control.quality_preset = hal::VideoQualityPreset::standard;
      cfg.audio.bitrate_bps = 192000U;
      break;

    case ExportPreset::web_modern_av1:
      cfg.video.codec = hal::VideoCodec::av1;
      cfg.video.profile = hal::VideoProfile::auto_select;
      cfg.video.rate_control.mode = hal::VideoRateControlMode::preset_auto;
      cfg.video.rate_control.quality_preset = hal::VideoQualityPreset::high;
      cfg.audio.bitrate_bps = 192000U;
      break;

    case ExportPreset::youtube_4k_hdr10:
      cfg.video.codec = hal::VideoCodec::hevc;
      cfg.video.profile = hal::VideoProfile::hevc_main10;
      cfg.video.resolution_preset = ResolutionPreset::p2160_4k;
      cfg.video.max_b_frames = 2;
      cfg.video.rate_control.mode = hal::VideoRateControlMode::vbr;
      cfg.video.rate_control.target_bitrate_bps = 50'000'000ULL;
      cfg.video.rate_control.max_bitrate_bps = 75'000'000ULL;
      cfg.video.color = bt2020_pq_limited_10bit();
      cfg.video.hdr_metadata = hal::HdrStaticMetadata{
          .max_content_light_level = 1000.0F,
          .max_frame_average_light_level = 400.0F,
          .mastering_max_luminance = 1000.0F,
          .mastering_min_luminance = 0.005F,
      };
      cfg.audio.bitrate_bps = 384000U;
      break;

    case ExportPreset::mobile_hdr_hlg:
      cfg.video.codec = hal::VideoCodec::hevc;
      cfg.video.profile = hal::VideoProfile::hevc_main10;
      cfg.video.rate_control.mode = hal::VideoRateControlMode::preset_auto;
      cfg.video.rate_control.quality_preset = hal::VideoQualityPreset::high;
      cfg.video.color = bt2020_hlg_limited_10bit();
      cfg.audio.bitrate_bps = 192000U;
      break;

    case ExportPreset::master_prores_422_hq:
      cfg.container.format = "mov";
      cfg.video.codec = hal::VideoCodec::prores;
      cfg.video.profile = hal::VideoProfile::prores_422_hq;
      cfg.video.keyframe_interval = std::chrono::milliseconds{0};
      cfg.video.max_b_frames = 0;
      cfg.video.color = bt709_sdr_limited_10bit();
      cfg.subtitle.mode = SubtitleExportMode::none;
      cfg.subtitle.sidecar_format = SubtitleSidecarFormat::srt;
      cfg.audio.codec = AudioExportCodec::pcm_f32le;
      cfg.audio.bitrate_bps = 0U;
      break;

    case ExportPreset::master_prores_4444_alpha:
      cfg.container.format = "mov";
      cfg.video.codec = hal::VideoCodec::prores;
      cfg.video.profile = hal::VideoProfile::prores_4444;
      cfg.video.keyframe_interval = std::chrono::milliseconds{0};
      cfg.video.max_b_frames = 0;
      cfg.video.preserve_alpha = true;
      cfg.video.color = bt709_sdr_limited_10bit();
      cfg.subtitle.mode = SubtitleExportMode::none;
      cfg.subtitle.sidecar_format = SubtitleSidecarFormat::srt;
      cfg.audio.codec = AudioExportCodec::pcm_f32le;
      cfg.audio.bitrate_bps = 0U;
      break;

    case ExportPreset::proxy_prores:
      cfg.container.format = "mov";
      cfg.video.codec = hal::VideoCodec::prores;
      cfg.video.profile = hal::VideoProfile::prores_proxy;
      cfg.video.keyframe_interval = std::chrono::milliseconds{0};
      cfg.video.max_b_frames = 0;
      cfg.video.color = bt709_sdr_limited_10bit();
      cfg.subtitle.mode = SubtitleExportMode::none;
      cfg.audio.codec = AudioExportCodec::pcm_s16le;
      cfg.audio.bitrate_bps = 0U;
      break;

    case ExportPreset::alpha_webm_vp9:
      cfg.container.format = "webm";
      cfg.container.fast_start = false;
      cfg.video.codec = hal::VideoCodec::vp9;
      cfg.video.profile = hal::VideoProfile::auto_select;
      cfg.video.rate_control.mode = hal::VideoRateControlMode::preset_auto;
      cfg.video.rate_control.quality_preset = hal::VideoQualityPreset::high;
      cfg.video.preserve_alpha = true;
      cfg.subtitle.mode = SubtitleExportMode::none;
      cfg.audio.codec = AudioExportCodec::opus;
      cfg.audio.bitrate_bps = 128000U;
      break;

    case ExportPreset::alpha_apple_hevc:
      cfg.container.format = "mov";
      cfg.video.codec = hal::VideoCodec::hevc;
      cfg.video.profile = hal::VideoProfile::hevc_main;
      cfg.video.rate_control.mode = hal::VideoRateControlMode::preset_auto;
      cfg.video.rate_control.quality_preset = hal::VideoQualityPreset::high;
      cfg.video.preserve_alpha = true;
      cfg.subtitle.mode = SubtitleExportMode::none;
      cfg.audio.codec = AudioExportCodec::aac_lc;
      cfg.audio.bitrate_bps = 192000U;
      break;

    case ExportPreset::audio_master_wav:
      cfg.container.format = "wav";
      cfg.container.fast_start = false;
      cfg.video.enabled = false;
      cfg.subtitle.mode = SubtitleExportMode::none;
      cfg.subtitle.sidecar_format = SubtitleSidecarFormat::srt;
      cfg.audio.codec = AudioExportCodec::pcm_f32le;
      cfg.audio.sample_rate = 48000U;
      cfg.audio.channel_count = 2U;
      cfg.audio.bitrate_bps = 0U;
      break;

    case ExportPreset::audio_podcast_m4a:
      cfg.container.format = "m4a";
      cfg.video.enabled = false;
      cfg.subtitle.mode = SubtitleExportMode::none;
      cfg.audio.codec = AudioExportCodec::aac_lc;
      cfg.audio.sample_rate = 48000U;
      cfg.audio.channel_count = 2U;
      cfg.audio.bitrate_bps = 192000U;
      break;

    case ExportPreset::audio_asr_16k_wav:
      cfg.container.format = "wav";
      cfg.container.fast_start = false;
      cfg.video.enabled = false;
      cfg.subtitle.mode = SubtitleExportMode::none;
      cfg.audio.codec = AudioExportCodec::pcm_s16le;
      cfg.audio.sample_rate = 16000U;
      cfg.audio.channel_count = 1U;
      cfg.audio.bitrate_bps = 0U;
      break;
  }

  return cfg;
}

bool PreflightReport::has_errors() const noexcept {
  return std::any_of(diagnostics.begin(), diagnostics.end(), [](const PreflightDiagnostic& d) {
    return d.severity == PreflightSeverity::error;
  });
}

bool PreflightReport::has_warnings() const noexcept {
  return std::any_of(diagnostics.begin(), diagnostics.end(), [](const PreflightDiagnostic& d) {
    return d.severity == PreflightSeverity::warning;
  });
}

PreflightEnvironment default_preflight_environment() noexcept {
  PreflightEnvironment env{};
#if defined(__APPLE__)
  env.is_macos = true;
#else
  env.is_macos = false;
#endif
#if YACUT_ALLOW_GPL_CODECS
  env.allow_gpl_codecs = true;
#else
  env.allow_gpl_codecs = false;
#endif
  return env;
}

PreflightReport validate_preset_compatibility(const EditorConfig& editor_cfg,
                                              const ExportConfig& export_cfg,
                                              const PreflightEnvironment& env) {
  PreflightReport report{};

  if (!export_cfg.video.enabled && !export_cfg.audio.enabled) {
    push_diag(report, PreflightSeverity::error, "export.no_streams",
              "Both video and audio streams are disabled; nothing to export.");
    return report;
  }

  const std::string fmt = to_lower_ascii(export_cfg.container.format);
  const bool audio_only_container = (fmt == "wav" || fmt == "mp3" || fmt == "m4a");
  if (export_cfg.video.enabled && audio_only_container) {
    push_diag(report, PreflightSeverity::error, "container.video_not_supported",
              "Container '" + fmt + "' only supports audio-only export (set video.enabled=false).",
              "audio_master_wav");
  }

  if (export_cfg.video.enabled) {
    const auto& v = export_cfg.video;
    if ((v.width > 0U && (v.width & 1U) != 0U) || (v.height > 0U && (v.height & 1U) != 0U)) {
      push_diag(report, PreflightSeverity::error, "video.odd_dimensions",
                "Explicit export dimensions must be even for 4:2:0/4:2:2 video codecs.");
    }

    if (env.canvas_width > 0U && env.canvas_height > 0U && v.width > 0U && v.height > 0U) {
      const double canvas_ar =
          static_cast<double>(env.canvas_width) / static_cast<double>(env.canvas_height);
      const double export_ar = static_cast<double>(v.width) / static_cast<double>(v.height);
      if (std::abs(canvas_ar - export_ar) / canvas_ar > 0.01) {
        push_diag(report, PreflightSeverity::warning, "video.aspect_ratio_mismatch",
                  "Explicit export dimensions (" + std::to_string(v.width) + "x" +
                      std::to_string(v.height) + ") differ in aspect ratio from draft canvas (" +
                      std::to_string(env.canvas_width) + "x" + std::to_string(env.canvas_height) +
                      "); output will be letterboxed/cropped according to fill_mode.");
      }
    }

    if (fmt == "webm" && v.codec != hal::VideoCodec::vp9 && v.codec != hal::VideoCodec::av1) {
      push_diag(report, PreflightSeverity::error, "container.codec_incompatible",
                "WebM container only supports VP9 or AV1 video codecs.", "alpha_webm_vp9");
    }
    if (fmt == "mp4" && v.codec == hal::VideoCodec::prores) {
      push_diag(report, PreflightSeverity::error, "container.codec_incompatible",
                "ProRes requires MOV container instead of MP4.", "master_prores_422_hq");
    }

    // 透明 Alpha 编码器与平台约束。
    if (v.preserve_alpha) {
      if (v.codec == hal::VideoCodec::hevc) {
        if (!env.is_macos) {
          push_diag(report, PreflightSeverity::error, "platform.hevc_alpha_macos_only",
                    "HEVC with Alpha ('muxa') requires macOS VideoToolbox and is unavailable on "
                    "this platform.",
                    "alpha_webm_vp9");
        }
        if (fmt != "mov") {
          push_diag(report, PreflightSeverity::error, "container.codec_incompatible",
                    "Apple HEVC with Alpha requires MOV container.", "alpha_apple_hevc");
        }
      } else if (v.codec == hal::VideoCodec::prores) {
        if (v.profile != hal::VideoProfile::prores_4444 &&
            v.profile != hal::VideoProfile::prores_4444_xq) {
          push_diag(report, PreflightSeverity::warning, "video.alpha_requires_prores_4444",
                    "ProRes alpha export requires prores_4444 or prores_4444_xq profile.",
                    "master_prores_4444_alpha");
        }
      } else if (v.codec != hal::VideoCodec::vp9) {
        push_diag(report, PreflightSeverity::error, "video.alpha_unsupported_codec",
                  "preserve_alpha is only supported with ProRes 4444, VP9 Alpha, or macOS HEVC "
                  "Alpha.",
                  "alpha_webm_vp9");
      }
    }

    // 色彩空间与工作精度一致性检查（防 SDR -> 伪 HDR 截断）。
    const bool export_is_hdr =
        is_hdr_transfer(v.color.transfer) || v.color.primaries == hal::ColorPrimaries::bt2020;
    const bool editor_is_hdr_capable =
        (editor_cfg.working_color_space == WorkingColorSpace::bt2020_hdr ||
         editor_cfg.working_color_space == WorkingColorSpace::aces_cg);
    if (export_is_hdr) {
      if (!editor_is_hdr_capable) {
        push_diag(report, PreflightSeverity::warning, "color.sdr_to_hdr_mismatch",
                  "Exporting HDR/BT.2020 from an SDR working color space clips highlights above "
                  "203 nits; switch Editor workflow to hdr_bt2020 or aces_2_0_cinema.",
                  "hdr_bt2020");
      }
      if (editor_cfg.working_precision == WorkingPrecision::bit8) {
        push_diag(report, PreflightSeverity::warning, "color.bit8_to_hdr_mismatch",
                  "Exporting HDR/BT.2020 from an 8-bit working space introduces banding and "
                  "clips specular highlights; use WorkingPrecision::float16.",
                  "hdr_bt2020");
      }
      if (v.color.transfer == hal::TransferFunction::pq && !v.hdr_metadata.has_value()) {
        push_diag(report, PreflightSeverity::info, "color.hdr10_missing_static_metadata",
                  "HDR10 PQ export has no explicit mdcv/clli static metadata; players will rely "
                  "on default mastering display assumptions.");
      }
      if (!editor_cfg.color_management.creative_lut_cube_path.empty()) {
        push_diag(report, PreflightSeverity::warning, "color.creative_lut_on_hdr_export",
                  "Global creative_lut_cube_path runs after ODT (display-referred); applying an "
                  "SDR Rec.709 .cube LUT onto HDR PQ/HLG output can distort tone mapping. Use "
                  "OCIO look_name or an in-pipeline EffectOp for HDR grading.");
      }
    }

    // GPL 软编许可与硬编可用性预检。
    if (!env.allow_gpl_codecs) {
      if (v.codec == hal::VideoCodec::hevc && !env.has_hw_hevc_encoder) {
        push_diag(report, PreflightSeverity::warning, "license.gpl_software_encoder_disabled",
                  "HEVC export has no hardware encoder and GPL software codecs (libx265) are "
                  "disabled in this build.",
                  "web_modern_av1");
      } else if (v.codec == hal::VideoCodec::h264 && !env.has_hw_h264_encoder) {
        push_diag(report, PreflightSeverity::warning, "license.gpl_software_encoder_disabled",
                  "H.264 export has no hardware encoder and GPL software codecs (libx264) are "
                  "disabled in this build.",
                  "web_modern_av1");
      }
    }
  }

  // 字幕导出策略与容器/音视频一致性预检（docs/subtitle_and_font_design.md §3.3）。
  const auto& sub = export_cfg.subtitle;
  if (sub.mode != SubtitleExportMode::soft_mux &&
      sub.soft_codec != SubtitleSoftCodec::auto_select) {
    push_diag(report, PreflightSeverity::warning, "subtitle.unused_soft_codec",
              "subtitle.soft_codec is ignored unless subtitle.mode is soft_mux.");
  }
  for (const std::string& tid : sub.track_ids) {
    const bool blank = std::all_of(tid.begin(), tid.end(), [](unsigned char ch) {
      return std::isspace(ch) != 0;
    });
    if (blank) {
      push_diag(report, PreflightSeverity::error, "subtitle.unknown_track_id",
                "subtitle.track_ids contains an empty or unknown track ID.");
      break;
    }
  }
  if (!export_cfg.video.enabled) {
    if (sub.mode == SubtitleExportMode::burn_in || sub.mode == SubtitleExportMode::soft_mux) {
      push_diag(report, PreflightSeverity::error, "subtitle.audio_only_incompatible",
                "Audio-only export (video.enabled=false) does not support burn_in or soft_mux "
                "subtitles; use subtitle.mode=none (optionally with sidecar_format).");
    }
  } else {
    if (sub.mode == SubtitleExportMode::soft_mux) {
      const bool is_mp4_mov = (fmt == "mp4" || fmt == "mov");
      const bool is_mkv = (fmt == "mkv" || fmt == "matroska");
      const bool is_webm = (fmt == "webm");
      if (!is_mp4_mov && !is_mkv && !is_webm) {
        push_diag(report, PreflightSeverity::error, "subtitle.container_unsupported",
                  "Container '" + fmt + "' does not support soft_mux subtitle streams.");
      } else if (is_mp4_mov && sub.soft_codec != SubtitleSoftCodec::auto_select &&
                 sub.soft_codec != SubtitleSoftCodec::mov_text) {
        push_diag(report, PreflightSeverity::error, "subtitle.codec_incompatible",
                  "Container '" + fmt + "' only supports mov_text soft subtitles.");
      } else if (is_mkv && sub.soft_codec == SubtitleSoftCodec::mov_text) {
        push_diag(report, PreflightSeverity::error, "subtitle.codec_incompatible",
                  "MKV container does not support mov_text soft subtitles; use subrip, ass, or "
                  "webvtt.");
      } else if (is_webm && sub.soft_codec != SubtitleSoftCodec::auto_select &&
                 sub.soft_codec != SubtitleSoftCodec::webvtt) {
        push_diag(report, PreflightSeverity::error, "subtitle.codec_incompatible",
                  "WebM container only supports webvtt soft subtitles.");
      }
    }
    if (sub.mode == SubtitleExportMode::burn_in && env.has_overlapping_subtitle_tracks &&
        (sub.track_ids.empty() || sub.track_ids.size() >= 2U)) {
      push_diag(report, PreflightSeverity::warning, "subtitle.overlapping_tracks",
                "Multiple overlapping subtitle tracks detected in burn_in mode; "
                "specify a single track in subtitle.track_ids (--subtitle-tracks) to avoid "
                "overlapping text.");
    }
  }

  return report;
}

}  // namespace yacut::editor
