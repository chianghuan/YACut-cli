// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "cli_internal.hpp"

#include <iomanip>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#include "yacut/editor/presets.hpp"
#include "yacut/text/font_registry.hpp"
#include "yacut_build_info.hpp"

namespace yacut::cli {
namespace {

constexpr bool kHasOcio = (YACUT_HAS_OCIO != 0);
constexpr bool kHasVulkan = (YACUT_HAS_VULKAN != 0);
constexpr bool kHasMetal = (YACUT_HAS_METAL != 0);
constexpr bool kAllowGplCodecs = (YACUT_ALLOW_GPL_CODECS != 0);

std::string_view platform_name() noexcept {
#if defined(_WIN32)
  return "windows";
#elif defined(__APPLE__)
#if defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE
  return "ios";
#else
  return "macos";
#endif
#elif defined(__ANDROID__)
  return "android";
#elif defined(__OHOS__)
  return "ohos";
#elif defined(__linux__)
  return "linux";
#else
  return "unknown";
#endif
}

std::string_view arch_name() noexcept {
#if defined(__x86_64__) || defined(_M_X64)
  return "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
  return "arm64";
#elif defined(__i386__) || defined(_M_IX86)
  return "x86";
#elif defined(__arm__) || defined(_M_ARM)
  return "arm";
#else
  return "unknown";
#endif
}

json build_metadata_json() {
  return {
      {"version", YACUT_VERSION_STRING},
      {"git_sha", YACUT_GIT_SHA},
      {"build_date", YACUT_BUILD_DATE},
      {"platform", platform_name()},
      {"arch", arch_name()},
      {"license_flavor", YACUT_LICENSE_FLAVOR},
      {"ocio", kHasOcio},
      {"vulkan", kHasVulkan},
      {"metal", kHasMetal},
      {"gpl_codecs", kAllowGplCodecs},
  };
}

std::vector<std::string> collect_backends(const core::BackendRegistry& reg,
                                          core::BackendKind kind) {
  const std::vector<core::BackendInfo> items = reg.available(kind);
  std::vector<std::string> names;
  names.reserve(items.size());
  for (const auto& info : items) {
    names.push_back(info.name);
  }
  return names;
}

std::string join_names(const std::vector<std::string>& names) {
  if (names.empty()) {
    return "(none)";
  }
  std::string out;
  for (std::size_t i = 0; i < names.size(); ++i) {
    if (i > 0) {
      out += ", ";
    }
    out += names[i];
  }
  return out;
}

constexpr std::string_view kCommandReferenceMarkdown = R"(# YACut CLI Command Reference

All commands accept `--json` for machine-readable output (standard JSON envelope `{"ok": true|false, "command": "...", "data"|"error": ...}`; `export --json` streams JSONL progress events followed by a final `{"event": "result", ...}` line).

## Commands
- `--version [--json]` — Print build version, platform, and feature flags.
- `doctor [--json]` — Inspect runtime capabilities and registered hardware backends.
- `presets [--json]` — List available workflow presets and export presets.
- `probe <file> [--json]` — Probe container, video/audio/subtitle streams, orientation, and HDR/color metadata.
- `inspect-video <file|draft.json> [-o <out_path_or_dir>] [--detect-scenes | --at <ms[,ms,...]> | --range <start:end:step> | --keyframes | --onion <start:end:count>] [--contact-sheet <cols>x<rows>|auto] [--by-scene] [--max-cells N] [--show-bounds] [--safe-area [auto|vertical-9x16|reels-ads|title-safe|T,R,B,L]] [--crop <x,y,w,h>] [--format png|jpg|webp] [--resource-root <dir>] [--json]` — Detect scenes, capture frame(s), onion-skin trails, bounds/safe-area overlays, or scene-aware/targeted contact sheets for visual inspection.
- `extract-audio <file|draft.json> -o <out.wav|out.m4a> [--preset <id>] [--sample-rate <N>] [--channels <N>] [--resource-root <dir>] [--json]` — Extract audio track (defaults to 16kHz mono WAV for ASR, or M4A AAC).
- `audio analyze <file|draft.json> [--silence-db N] [--min-silence-ms N] [--peak-ms N] [--beats] [--waveform <out.png>] [--resource-root <dir>] [--json]` — Measure EBU R128 loudness (LUFS/dBTP/LRA/short-term), waveform peaks, silence segments, optional BPM/beat/drop detection, and diagnostic waveform PNG.
- `audio at <draft.json> --at <ms[,ms...]> [--window-ms 100] [--resource-root <dir>] [--json]` — Inspect per-track and mixed audio gain, RMS, peak, clipping risk, and silence at specific draft timestamps.
- `color analyze <media> [--samples <N>] [--at <ms>] [--chroma-key] [--keyframes] [--cut-threshold <float>] [--json]` — Measure ACEScct log-space exposure percentiles, gray-world white balance (`suggested_levels` for `levels.yafx`), optional 2-pass anti-flicker smoothed L1 keyframes with scene-cut breaks, and optional chroma-key background sampling (`suggested_chroma_key` for `chroma_key.yafx`).
- `color match <src_media> --ref <ref_media_or_image> -o <out.cube> [--size <17|33>] [--strength <0..1>] [--src-at <ms>] [--ref-at <ms>] [--samples <N>] [--json]` — Match source shot color distribution to a reference media/image in Oklab space and export a standard Adobe `.cube` 3D LUT.
- `effect check <path> [--json]` — Compile and validate a `.yafx` archive, source effect directory (`manifest.json` / `package.json`), or standalone `.frag` GLSL shader, reporting reflected `std140` UBO offsets, texture slots, and line-mapped diagnostics.
- `effect pack <src_dir> -o <out.yafx> [--mode precompiled|source] [--json]` — Deterministically compile and pack a `.yafx` effect package with zero external tools.
- `effect inspect <path> [--json]` — Fast manifest-only inspection of a `.yafx` archive or effect directory (metadata, transition layout, outputs, and typed params without shader compilation).
- `effect list [--dir <dir>] [--json]` — List bundled or directory `.yafx` effect packages sorted by kind and id with lean metadata and parameter names.
- `validate <draft.json> [--resource-root <dir>] [--workflow <id>] [--preset <id>] [--strict-portable] [--json]` — Validate Draft v1 JSON schema, asset existence, glyph coverage, and preset preflight compatibility.
- `history list|save|restore|clear <draft.json> [--limit N] [--note "..."] [--rev N] [--resource-root <dir>] [--json]` — Inspect, save, restore, or clear full-JSON draft revision snapshots under `<draft_dir>/.yacut-history/<stem>/`.
- `undo <draft.json> [--steps N] [--resource-root <dir>] [--json]` — Restore a previous draft revision (auto-saving external edits first and reporting drifted external assets).
- `redo <draft.json> [--steps N] [--resource-root <dir>] [--json]` — Re-apply a previously undone draft revision.
- `export <draft.json> -o <out> [--workflow <id>] [--preset <id>] [--width N] [--height N] [--fps N/D] [--bitrate N] [--lufs <target|none>] [--in <ms>] [--out <ms>] [--no-video] [--no-audio] [--cpu] [--subtitles burn|soft|none] [--subtitle-codec auto|mov_text|srt|ass|vtt] [--subtitle-sidecar none|srt|vtt|ass] [--subtitle-tracks <id1,id2>] [--resource-root <dir>] [--json]` — Render and export a Draft v1 project.

## Exit Codes
- `0`: Success
- `1`: Runtime / I/O / codec error
- `2`: Usage / invalid argument / sandbox violation
- `3`: Draft validation or preflight error
- `4`: Cancelled
)";

}  // namespace

std::string_view command_reference_markdown() noexcept { return kCommandReferenceMarkdown; }

void print_usage(CliContext& ctx) {
  std::ostringstream out;
  out << "YACut CLI (" << YACUT_VERSION_STRING << ")\n"
      << "Usage:\n"
      << "  yacut --help | --version [--json]\n"
      << "  yacut doctor [--json]\n"
      << "  yacut presets [--json]\n"
      << "  yacut probe <file> [--json]\n"
      << "  yacut inspect-video <file|draft.json> [-o <out_path_or_dir>]\n"
      << "      [--detect-scenes] [--at <ms[,ms,...]>] [--range <start:end:step>]\n"
      << "      [--keyframes] [--onion <start:end:count>]\n"
      << "      [--contact-sheet <cols>x<rows>|auto] [--by-scene] [--max-cells N]\n"
      << "      [--show-bounds] [--safe-area [auto|vertical-9x16|reels-ads|title-safe|T,R,B,L]]\n"
      << "      [--crop <x,y,w,h>] [--format png|jpg|webp] [--resource-root <dir>] [--json]\n"
      << "  yacut extract-audio <file|draft.json> -o <out.wav|out.m4a>\n"
      << "      [--preset <id>] [--sample-rate <N>] [--channels <N>]\n"
      << "      [--resource-root <dir>] [--json]\n"
      << "  yacut validate <draft.json> [--resource-root <dir>]\n"
      << "      [--workflow <id>] [--preset <id>] [--strict-portable] [--json]\n"
      << "  yacut export <draft.json> -o <out> [--workflow <id>] [--preset <id>]\n"
      << "      [--width N] [--height N] [--fps N/D] [--bitrate N] [--lufs <target|none>]\n"
      << "      [--in <ms>] [--out <ms>] [--no-video] [--no-audio] [--cpu]\n"
      << "      [--subtitles burn|soft|none] [--subtitle-codec auto|mov_text|srt|ass|vtt]\n"
      << "      [--subtitle-sidecar none|srt|vtt|ass] [--subtitle-tracks <id1,id2>]\n"
      << "      [--resource-root <dir>] [--json]\n"
      << "  yacut audio analyze <file|draft.json> [--silence-db N] [--min-silence-ms N]\n"
      << "      [--peak-ms N] [--beats] [--waveform <out.png>] [--resource-root <dir>] [--json]\n"
      << "  yacut audio at <draft.json> --at <ms[,ms...]> [--window-ms 100]\n"
      << "      [--resource-root <dir>] [--json]\n"
      << "  yacut color analyze <media> [--samples <N>] [--at <ms>] [--chroma-key]\n"
      << "      [--keyframes] [--cut-threshold <float>] [--json]\n"
      << "  yacut color match <src_media> --ref <ref_media_or_image> -o <out.cube>\n"
      << "      [--size <17|33>] [--strength <0..1>] [--src-at <ms>] [--ref-at <ms>]\n"
      << "      [--samples <N>] [--json]\n"
      << "  yacut effect check <path> [--json]\n"
      << "  yacut effect pack <src_dir> -o <out.yafx>\n"
      << "      [--mode precompiled|source] [--json]\n"
      << "  yacut effect inspect <path> [--json]\n"
      << "  yacut effect list [--dir <dir>] [--json]\n"
      << "  yacut preview <open|notes|clear-notes|status|stop> [options]\n";
  ctx.write_stdout(out.str());
}

ExitCode cmd_version(CliContext& ctx, const std::vector<std::string>& args) {
  bool json_mode = ctx.default_json();
  for (std::size_t i = 1; i < args.size(); ++i) {
    if (args[i] == "--json") {
      json_mode = true;
    } else if (args[i] == "--help" || args[i] == "-h") {
      ctx.write_stdout("Usage: yacut --version [--json]\n");
      return ExitCode::ok;
    } else {
      return ctx.emit_error(ctx.effective_json(args), "version", "invalid_argument",
                            "unknown option: " + args[i], ExitCode::usage_error);
    }
  }

  if (json_mode) {
    ctx.emit_json_ok("version", build_metadata_json());
  } else {
    std::ostringstream out;
    out << "yacut " << YACUT_VERSION_STRING << " (git " << YACUT_GIT_SHA << ", "
        << YACUT_LICENSE_FLAVOR << ", built " << YACUT_BUILD_DATE << ")\n";
    ctx.write_stdout(out.str());
  }
  return ExitCode::ok;
}

ExitCode cmd_doctor(CliContext& ctx, const std::vector<std::string>& args) {
  bool json_mode = ctx.default_json();
  for (std::size_t i = 1; i < args.size(); ++i) {
    if (args[i] == "--json") {
      json_mode = true;
    } else if (args[i] == "--help" || args[i] == "-h") {
      ctx.write_stdout("Usage: yacut doctor [--json]\n");
      return ExitCode::ok;
    } else {
      return ctx.emit_error(ctx.effective_json(args), "doctor", "invalid_argument",
                            "unknown option: " + args[i], ExitCode::usage_error);
    }
  }

  core::BackendRegistry registry;
  register_platform_backends(registry);

  const std::vector<std::string> video_decoders =
      collect_backends(registry, core::BackendKind::decoder);
  const std::vector<std::string> video_encoders =
      collect_backends(registry, core::BackendKind::encoder);
  const std::vector<std::string> audio_decoders =
      collect_backends(registry, core::BackendKind::audio_decoder);
  const std::vector<std::string> audio_encoders =
      collect_backends(registry, core::BackendKind::audio_encoder);
  const std::vector<std::string> image_decoders =
      collect_backends(registry, core::BackendKind::image_decoder);
  const std::vector<std::string> image_encoders =
      collect_backends(registry, core::BackendKind::image_encoder);
  const std::vector<std::string> renderers =
      collect_backends(registry, core::BackendKind::renderer);
  const std::vector<std::string> audio_devices =
      collect_backends(registry, core::BackendKind::audio_device);
  text::FontRegistry probe_font_reg(text::FontDiscoveryMode::system_fallback);
  const std::size_t bundled_fonts_count = probe_font_reg.register_bundled_default_fonts();

  if (json_mode) {
    ctx.emit_json_ok("doctor",
                     {
                         {"build", build_metadata_json()},
                         {"capabilities",
                          {
                              {"ocio", kHasOcio},
                              {"vulkan", kHasVulkan},
                              {"metal", kHasMetal},
                              {"gpl_codecs", kAllowGplCodecs},
                              {"cpu_renderer", true},
                              {"ffmpeg_software_codecs", true},
                              {"bundled_default_fonts", bundled_fonts_count},
                              {"system_font_fallback", true},
                          }},
                         {"backends",
                          {
                              {"video_decoders", video_decoders},
                              {"video_encoders", video_encoders},
                              {"audio_decoders", audio_decoders},
                              {"audio_encoders", audio_encoders},
                              {"image_decoders", image_decoders},
                              {"image_encoders", image_encoders},
                              {"renderers", renderers},
                              {"audio_devices", audio_devices},
                          }},
                     });
    return ExitCode::ok;
  }

  std::ostringstream out;
  out << "YACut Doctor\n"
      << "  Version:        " << YACUT_VERSION_STRING << " (git " << YACUT_GIT_SHA << ", "
      << YACUT_LICENSE_FLAVOR << ")\n"
      << "  Build Date:     " << YACUT_BUILD_DATE << "\n"
      << "  Platform:       " << platform_name() << "/" << arch_name() << "\n"
      << "  OCIO:           " << (kHasOcio ? "enabled" : "disabled (builtin)") << "\n"
      << "  Vulkan:         " << (kHasVulkan ? "compiled" : "disabled") << "\n"
      << "  Metal:          " << (kHasMetal ? "compiled" : "disabled") << "\n"
      << "  GPL Codecs:     " << (kAllowGplCodecs ? "enabled" : "disabled") << "\n\n"
      << "Backends:\n"
      << "  Video Decoders: " << join_names(video_decoders) << " (+ builtin ffmpeg_soft)\n"
      << "  Video Encoders: " << join_names(video_encoders) << " (+ builtin ffmpeg_soft)\n"
      << "  Audio Decoders: " << join_names(audio_decoders) << " (+ builtin ffmpeg_soft)\n"
      << "  Audio Encoders: " << join_names(audio_encoders) << " (+ builtin ffmpeg_soft)\n"
      << "  Image Decoders: " << join_names(image_decoders) << " (+ builtin ffmpeg_soft)\n"
      << "  Image Encoders: " << join_names(image_encoders) << " (+ builtin ffmpeg_soft)\n"
      << "  Renderers:      " << join_names(renderers) << " (+ builtin cpu)\n"
      << "  Audio Devices:  " << join_names(audio_devices) << "\n";
  ctx.write_stdout(out.str());
  return ExitCode::ok;
}

ExitCode cmd_presets(CliContext& ctx, const std::vector<std::string>& args) {
  bool json_mode = ctx.default_json();
  for (std::size_t i = 1; i < args.size(); ++i) {
    if (args[i] == "--json") {
      json_mode = true;
    } else if (args[i] == "--help" || args[i] == "-h") {
      ctx.write_stdout("Usage: yacut presets [--json]\n");
      return ExitCode::ok;
    } else {
      return ctx.emit_error(ctx.effective_json(args), "presets", "invalid_argument",
                            "unknown option: " + args[i], ExitCode::usage_error);
    }
  }

  const auto workflows = editor::list_workflow_presets();
  const auto exports = editor::list_export_presets();

  if (json_mode) {
    json wf_arr = json::array();
    for (const auto& wf : workflows) {
      wf_arr.push_back({
          {"id", wf.name},
          {"description", wf.description},
          {"reference_width", wf.reference_width},
          {"reference_height", wf.reference_height},
      });
    }
    json exp_arr = json::array();
    for (const auto& ep : exports) {
      json item = {
          {"id", ep.name},
          {"group", ep.group},
          {"description", ep.description},
          {"target_lufs", ep.target_lufs.has_value() ? json(*ep.target_lufs) : json(nullptr)},
      };
      exp_arr.push_back(std::move(item));
    }
    ctx.emit_json_ok("presets", {
                                    {"workflow_presets", std::move(wf_arr)},
                                    {"export_presets", std::move(exp_arr)},
                                });
    return ExitCode::ok;
  }

  std::ostringstream out;
  out << "Workflow Presets (" << workflows.size() << "):\n";
  for (const auto& wf : workflows) {
    out << "  " << std::left << std::setw(24) << wf.name << " " << wf.reference_width << "x"
        << wf.reference_height << "  " << wf.description << "\n";
  }
  out << "\nExport Presets (" << exports.size() << "):\n";
  for (const auto& ep : exports) {
    out << "  " << std::left << std::setw(26) << ep.name << " [" << ep.group << "] ";
    if (ep.target_lufs.has_value()) {
      out << "(" << *ep.target_lufs << " LUFS) ";
    }
    out << ep.description << "\n";
  }
  ctx.write_stdout(out.str());
  return ExitCode::ok;
}

}  // namespace yacut::cli
