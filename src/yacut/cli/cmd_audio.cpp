// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "cli_internal.hpp"

#include <cstdint>
#include <iomanip>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "yacut/editor/media_audio_analyze.hpp"

namespace yacut::cli {
namespace {

ExitCode cmd_audio_analyze(CliContext& ctx, const std::vector<std::string>& args) {
  const bool json_any = ctx.effective_json(args);
  bool json_mode = ctx.default_json();
  std::string raw_file_path;
  editor::AudioAnalyzeOptions opts{};

  for (std::size_t i = 2; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      ctx.write_stdout(
          "Usage: yacut audio analyze <file> [--silence-db N] [--min-silence-ms N]\n"
          "  [--peak-ms N] [--json]\n");
      return ExitCode::ok;
    } else if (arg == "--silence-db" && i + 1 < args.size()) {
      const auto val = parse_float(args[++i]);
      if (!val.has_value() || *val > 0.0F) {
        return ctx.emit_error(json_any, "audio analyze", "invalid_argument",
                              "invalid --silence-db value (expected finite dBFS <= 0)",
                              ExitCode::usage_error);
      }
      opts.silence_threshold_db = *val;
    } else if (arg == "--min-silence-ms" && i + 1 < args.size()) {
      const auto val = parse_integer<std::uint32_t>(args[++i]);
      if (!val.has_value() || *val == 0U) {
        return ctx.emit_error(json_any, "audio analyze", "invalid_argument",
                              "invalid --min-silence-ms value (expected positive integer)",
                              ExitCode::usage_error);
      }
      opts.min_silence_ms = *val;
    } else if (arg == "--peak-ms" && i + 1 < args.size()) {
      const auto val = parse_integer<std::uint32_t>(args[++i]);
      if (!val.has_value() || *val == 0U) {
        return ctx.emit_error(json_any, "audio analyze", "invalid_argument",
                              "invalid --peak-ms value (expected positive integer)",
                              ExitCode::usage_error);
      }
      opts.peak_window_ms = *val;
    } else if (!arg.empty() && arg[0] == '-') {
      return ctx.emit_error(json_any, "audio analyze", "invalid_argument",
                            "unknown or incomplete option: " + arg, ExitCode::usage_error);
    } else if (raw_file_path.empty()) {
      raw_file_path = arg;
    } else {
      return ctx.emit_error(json_any, "audio analyze", "invalid_argument",
                            "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }

  if (raw_file_path.empty()) {
    return ctx.emit_error(json_mode, "audio analyze", "missing_argument",
                          "missing required <file> argument", ExitCode::usage_error);
  }

  std::string path_err_code;
  std::string path_err_msg;
  const auto resolved_file = ctx.resolve_path(raw_file_path, path_err_code, path_err_msg);
  if (!resolved_file.has_value()) {
    return ctx.emit_error(json_mode, "audio analyze", path_err_code, path_err_msg,
                          ExitCode::usage_error);
  }
  const std::string& file_path = *resolved_file;

  if (ctx.is_cancelled()) {
    return ctx.emit_cancelled(json_mode, "audio analyze");
  }

  const core::Expected<editor::AudioAnalysisReport> result =
      editor::analyze_media_audio(file_path, opts);
  if (!result) {
    return ctx.emit_error(json_mode, "audio analyze", error_code_slug(result.error()),
                          std::string("failed to analyze audio: ") +
                              std::string(core::error_message(result.error())),
                          ExitCode::runtime_error);
  }

  const editor::AudioAnalysisReport& r = result.value();
  if (json_mode) {
    json peaks = json::array();
    for (const auto& bin : r.waveform_peaks) {
      peaks.push_back({
          {"start_ms", bin.start_ms},
          {"end_ms", bin.end_ms},
          {"peak_linear", bin.peak_linear},
          {"rms_db", bin.rms_db},
      });
    }
    json silences = json::array();
    for (const auto& seg : r.silence_segments) {
      silences.push_back({
          {"start_ms", seg.start_ms},
          {"end_ms", seg.end_ms},
          {"duration_ms", seg.duration_ms},
      });
    }
    ctx.emit_json_ok("audio analyze", {
                                          {"path", file_path},
                                          {"duration_ms", r.duration_ms},
                                          {"sample_rate", r.sample_rate},
                                          {"channels", r.channel_count},
                                          {"integrated_lufs", r.integrated_lufs},
                                          {"max_short_term_lufs", r.max_short_term_lufs},
                                          {"max_momentary_lufs", r.max_momentary_lufs},
                                          {"true_peak_dbtp", r.true_peak_dbtp},
                                          {"waveform_peaks", std::move(peaks)},
                                          {"silence_segments", std::move(silences)},
                                      });
    return ExitCode::ok;
  }

  std::ostringstream out;
  out << std::fixed << std::setprecision(2) << "Audio Analysis: " << file_path << "\n"
      << "  Duration: " << r.duration_ms << " ms | " << r.sample_rate << " Hz, "
      << r.channel_count << " ch\n"
      << "  Loudness: integrated=" << r.integrated_lufs
      << " LUFS, max_short_term=" << r.max_short_term_lufs
      << " LUFS, max_momentary=" << r.max_momentary_lufs
      << " LUFS, true_peak=" << r.true_peak_dbtp << " dBTP\n"
      << "  Waveform bins: " << r.waveform_peaks.size()
      << " | Silence segments: " << r.silence_segments.size() << "\n";
  ctx.write_stdout(out.str());
  return ExitCode::ok;
}

}  // namespace

ExitCode cmd_audio(CliContext& ctx, const std::vector<std::string>& args) {
  const bool json_mode = ctx.effective_json(args);
  if (args.size() < 2) {
    return ctx.emit_error(json_mode, "audio", "missing_argument",
                          "missing audio subcommand (expected: analyze)", ExitCode::usage_error);
  }
  if (args[1] == "--help" || args[1] == "-h") {
    ctx.write_stdout(
        "Usage: yacut audio analyze <file> [--silence-db N] [--min-silence-ms N]\n"
        "  [--peak-ms N] [--json]\n");
    return ExitCode::ok;
  }
  if (args[1] == "analyze") {
    return cmd_audio_analyze(ctx, args);
  }
  return ctx.emit_error(json_mode, "audio", "invalid_argument",
                        "unknown audio subcommand: " + args[1], ExitCode::usage_error);
}

}  // namespace yacut::cli
