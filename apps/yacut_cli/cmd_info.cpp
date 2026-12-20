// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "cli_common.hpp"

#include <iomanip>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "yacut/editor/presets.hpp"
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
  return "macos";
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

}  // namespace

void print_usage(std::ostream& out) {
  out << "YACut CLI (" << YACUT_VERSION_STRING << ")\n"
      << "Usage:\n"
      << "  yacut --help | --version [--json]\n"
      << "  yacut doctor [--json]\n"
      << "  yacut presets [--json]\n"
      << "  yacut probe <file> [--json]\n"
      << "  yacut inspect-video <file|draft.json> -o <out_path_or_dir>\n"
      << "      [--at <ms>] [--range <start:end:step>] [--keyframes]\n"
      << "      [--contact-sheet <cols>x<rows>] [--format png|jpg|webp]\n"
      << "      [--resource-root <dir>] [--json]\n"
      << "  yacut extract-audio <file|draft.json> -o <out.wav|out.m4a>\n"
      << "      [--preset <id>] [--sample-rate <N>] [--channels <N>]\n"
      << "      [--resource-root <dir>] [--json]\n"
      << "  yacut validate <draft.json> [--resource-root <dir>]\n"
      << "      [--workflow <id>] [--preset <id>] [--json]\n"
      << "  yacut export <draft.json> -o <out> [--workflow <id>] [--preset <id>]\n"
      << "      [--width N] [--height N] [--fps N/D] [--bitrate N]\n"
      << "      [--in <ms>] [--out <ms>] [--no-video] [--no-audio] [--cpu]\n"
      << "      [--resource-root <dir>] [--json]\n"
      << "  yacut audio analyze <file> [--silence-db N] [--min-silence-ms N]\n"
      << "      [--peak-ms N] [--json]\n";
}

ExitCode cmd_version(const std::vector<std::string>& args) {
  bool json_mode = false;
  for (std::size_t i = 1; i < args.size(); ++i) {
    if (args[i] == "--json") {
      json_mode = true;
    } else if (args[i] == "--help" || args[i] == "-h") {
      std::cout << "Usage: yacut --version [--json]\n";
      return ExitCode::ok;
    } else {
      return emit_error(has_json_flag(args), "version", "invalid_argument",
                        "unknown option: " + args[i], ExitCode::usage_error);
    }
  }

  if (json_mode) {
    emit_json_ok("version", build_metadata_json());
  } else {
    std::cout << "yacut " << YACUT_VERSION_STRING << " (git " << YACUT_GIT_SHA << ", "
              << YACUT_LICENSE_FLAVOR << ", built " << YACUT_BUILD_DATE << ")\n";
  }
  return ExitCode::ok;
}

ExitCode cmd_doctor(const std::vector<std::string>& args) {
  bool json_mode = false;
  for (std::size_t i = 1; i < args.size(); ++i) {
    if (args[i] == "--json") {
      json_mode = true;
    } else if (args[i] == "--help" || args[i] == "-h") {
      std::cout << "Usage: yacut doctor [--json]\n";
      return ExitCode::ok;
    } else {
      return emit_error(has_json_flag(args), "doctor", "invalid_argument",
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

  if (json_mode) {
    emit_json_ok("doctor",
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

  std::cout << "YACut Doctor\n"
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
  return ExitCode::ok;
}

ExitCode cmd_presets(const std::vector<std::string>& args) {
  bool json_mode = false;
  for (std::size_t i = 1; i < args.size(); ++i) {
    if (args[i] == "--json") {
      json_mode = true;
    } else if (args[i] == "--help" || args[i] == "-h") {
      std::cout << "Usage: yacut presets [--json]\n";
      return ExitCode::ok;
    } else {
      return emit_error(has_json_flag(args), "presets", "invalid_argument",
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
    emit_json_ok("presets", {
                                {"workflow_presets", std::move(wf_arr)},
                                {"export_presets", std::move(exp_arr)},
                            });
    return ExitCode::ok;
  }

  std::cout << "Workflow Presets (" << workflows.size() << "):\n";
  for (const auto& wf : workflows) {
    std::cout << "  " << std::left << std::setw(24) << wf.name << " " << wf.reference_width << "x"
              << wf.reference_height << "  " << wf.description << "\n";
  }
  std::cout << "\nExport Presets (" << exports.size() << "):\n";
  for (const auto& ep : exports) {
    std::cout << "  " << std::left << std::setw(26) << ep.name << " [" << ep.group << "] ";
    if (ep.target_lufs.has_value()) {
      std::cout << "(" << *ep.target_lufs << " LUFS) ";
    }
    std::cout << ep.description << "\n";
  }
  return ExitCode::ok;
}

}  // namespace yacut::cli
