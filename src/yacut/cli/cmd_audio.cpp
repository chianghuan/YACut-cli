// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "audio_waveform_render.hpp"
#include "cli_internal.hpp"
#include "inspect_visual_helpers.hpp"

#include <cstdint>
#include <iomanip>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "yacut/editor/draft_audio_analyze.hpp"
#include "yacut/editor/media_audio_analyze.hpp"

namespace yacut::cli {
namespace {

AudioWaveformRenderInput build_waveform_input(const editor::AudioAnalysisReport& r,
                                              const std::vector<std::int64_t>& video_cuts_ms) {
  AudioWaveformRenderInput wf{};
  wf.duration_ms = r.duration_ms;
  wf.integrated_lufs = r.integrated_lufs;
  wf.true_peak_dbtp = r.true_peak_dbtp;
  wf.lra_lu = r.lra_lu;
  wf.estimated_bpm = r.beats_analyzed ? r.estimated_bpm : 0.0;
  wf.peaks.reserve(r.waveform_peaks.size());
  for (const auto& b : r.waveform_peaks) {
    wf.peaks.push_back(WaveformPeakSample{b.start_ms, b.end_ms, b.peak_linear, b.rms_db});
  }
  wf.short_term_lufs.reserve(r.short_term_lufs.size());
  for (const auto& s : r.short_term_lufs) {
    wf.short_term_lufs.push_back(WaveformShortTermLufsSample{s.start_ms, s.end_ms, s.lufs});
  }
  wf.silence_segments.reserve(r.silence_segments.size());
  for (const auto& seg : r.silence_segments) {
    wf.silence_segments.push_back(WaveformSilenceSpan{seg.start_ms, seg.end_ms});
  }
  wf.video_cuts_ms = video_cuts_ms;
  wf.beat_timestamps_ms = r.beat_timestamps_ms;
  wf.energy_drops_ms = r.energy_drops_ms;
  return wf;
}

json serialize_silence_segments(const std::vector<editor::SilenceSegment>& segs) {
  json arr = json::array();
  for (const auto& seg : segs) {
    arr.push_back({
        {"start_ms", seg.start_ms},
        {"end_ms", seg.end_ms},
        {"duration_ms", seg.duration_ms},
    });
  }
  return arr;
}

ExitCode cmd_audio_analyze(CliContext& ctx, const std::vector<std::string>& args) {
  const bool json_any = ctx.effective_json(args);
  bool json_mode = ctx.default_json();
  std::string raw_input_path;
  std::string raw_resource_root;
  std::string raw_waveform_path;
  editor::AudioAnalyzeOptions opts{};

  for (std::size_t i = 2; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      ctx.write_stdout(
          "Usage: yacut audio analyze <file|draft.json> [--silence-db N] [--min-silence-ms N]\n"
          "  [--peak-ms N] [--beats] [--waveform <out.png>] [--resource-root <dir>] [--json]\n");
      return ExitCode::ok;
    } else if (arg == "--beats") {
      opts.detect_beats = true;
    } else if (arg == "--waveform" && i + 1 < args.size()) {
      raw_waveform_path = args[++i];
    } else if (arg == "--resource-root" && i + 1 < args.size()) {
      raw_resource_root = args[++i];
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
    } else if (raw_input_path.empty()) {
      raw_input_path = arg;
    } else {
      return ctx.emit_error(json_any, "audio analyze", "invalid_argument",
                            "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }

  if (raw_input_path.empty()) {
    return ctx.emit_error(json_mode, "audio analyze", "missing_argument",
                          "missing required <file|draft.json> argument", ExitCode::usage_error);
  }

  std::string path_err_code;
  std::string path_err_msg;
  const auto resolved_input = ctx.resolve_path(raw_input_path, path_err_code, path_err_msg);
  if (!resolved_input.has_value()) {
    return ctx.emit_error(json_mode, "audio analyze", path_err_code, path_err_msg,
                          ExitCode::usage_error);
  }
  const std::string& input_path = *resolved_input;

  std::string waveform_path;
  if (!raw_waveform_path.empty()) {
    const auto resolved_wf = ctx.resolve_path(raw_waveform_path, path_err_code, path_err_msg);
    if (!resolved_wf.has_value()) {
      return ctx.emit_error(json_mode, "audio analyze", path_err_code, path_err_msg,
                            ExitCode::usage_error);
    }
    waveform_path = *resolved_wf;
  }

  std::string explicit_root;
  if (!raw_resource_root.empty()) {
    const auto resolved_root = ctx.resolve_path(raw_resource_root, path_err_code, path_err_msg);
    if (!resolved_root.has_value()) {
      return ctx.emit_error(json_mode, "audio analyze", path_err_code, path_err_msg,
                            ExitCode::usage_error);
    }
    explicit_root = *resolved_root;
  }

  if (ctx.is_cancelled()) {
    return ctx.emit_cancelled(json_mode, "audio analyze");
  }

  const bool is_draft = is_json_file(input_path);
  editor::AudioAnalysisReport report{};
  std::vector<std::int64_t> video_cuts_ms;
  std::vector<editor::SilenceSegment> unexpected_silent_ranges;

  if (is_draft) {
    const std::string res_root = resolve_resource_root(input_path, explicit_root);
    auto draft_res = editor::analyze_draft_audio(input_path, res_root, opts);
    if (!draft_res) {
      return ctx.emit_error(json_mode, "audio analyze", error_code_slug(draft_res.error()),
                            std::string("failed to analyze draft audio: ") +
                                std::string(core::error_message(draft_res.error())),
                            ExitCode::runtime_error);
    }
    report = std::move(draft_res.value().audio);
    video_cuts_ms = std::move(draft_res.value().video_cuts_ms);
    unexpected_silent_ranges = std::move(draft_res.value().unexpected_silent_ranges);
  } else {
    auto media_res = editor::analyze_media_audio(input_path, opts);
    if (!media_res) {
      return ctx.emit_error(json_mode, "audio analyze", error_code_slug(media_res.error()),
                            std::string("failed to analyze audio: ") +
                                std::string(core::error_message(media_res.error())),
                            ExitCode::runtime_error);
    }
    report = std::move(media_res.value());
  }

  if (!waveform_path.empty()) {
    const AudioWaveformRenderInput wf_in = build_waveform_input(report, video_cuts_ms);
    const core::Status wf_st = render_audio_waveform_png(wf_in, waveform_path);
    if (!wf_st.ok()) {
      return ctx.emit_error(json_mode, "audio analyze", error_code_slug(wf_st.error()),
                            std::string("failed to render waveform PNG: ") +
                                std::string(core::error_message(wf_st.error())),
                            ExitCode::runtime_error);
    }
  }

  if (json_mode) {
    json peaks = json::array();
    for (const auto& bin : report.waveform_peaks) {
      peaks.push_back({
          {"start_ms", bin.start_ms},
          {"end_ms", bin.end_ms},
          {"peak_linear", bin.peak_linear},
          {"rms_db", bin.rms_db},
      });
    }
    json st_lufs = json::array();
    for (const auto& bin : report.short_term_lufs) {
      st_lufs.push_back({
          {"start_ms", bin.start_ms},
          {"end_ms", bin.end_ms},
          {"lufs", bin.lufs},
      });
    }
    json data = {
        {"path", input_path},
        {"is_draft", is_draft},
        {"duration_ms", report.duration_ms},
        {"sample_rate", report.sample_rate},
        {"channels", report.channel_count},
        {"integrated_lufs", report.integrated_lufs},
        {"max_short_term_lufs", report.max_short_term_lufs},
        {"max_momentary_lufs", report.max_momentary_lufs},
        {"true_peak_dbtp", report.true_peak_dbtp},
        {"lra_lu", report.lra_lu},
        {"short_term_lufs", std::move(st_lufs)},
        {"waveform_peaks", std::move(peaks)},
        {"silence_segments", serialize_silence_segments(report.silence_segments)},
        {"beats_analyzed", report.beats_analyzed},
        {"estimated_bpm", report.estimated_bpm},
        {"bpm_confidence", report.bpm_confidence},
        {"beat_timestamps_ms", report.beat_timestamps_ms},
        {"energy_drops_ms", report.energy_drops_ms},
        {"video_cuts_ms", video_cuts_ms},
        {"unexpected_silent_ranges", serialize_silence_segments(unexpected_silent_ranges)},
    };
    if (!waveform_path.empty()) {
      data["waveform_path"] = waveform_path;
    }
    ctx.emit_json_ok("audio analyze", data);
    return ExitCode::ok;
  }

  std::ostringstream out;
  out << std::fixed << std::setprecision(2) << "Audio Analysis: " << input_path << "\n"
      << "  Duration: " << report.duration_ms << " ms | " << report.sample_rate << " Hz, "
      << report.channel_count << " ch\n"
      << "  Loudness: integrated=" << report.integrated_lufs
      << " LUFS, max_short_term=" << report.max_short_term_lufs
      << " LUFS, max_momentary=" << report.max_momentary_lufs
      << " LUFS, true_peak=" << report.true_peak_dbtp << " dBTP, LRA=" << report.lra_lu
      << " LU\n"
      << "  Waveform bins: " << report.waveform_peaks.size()
      << " | Silence segments: " << report.silence_segments.size();
  if (report.beats_analyzed) {
    out << " | BPM: " << report.estimated_bpm << " (conf=" << report.bpm_confidence
        << ", beats=" << report.beat_timestamps_ms.size()
        << ", drops=" << report.energy_drops_ms.size() << ")";
  }
  out << "\n";
  if (!waveform_path.empty()) {
    out << "  Waveform PNG: " << waveform_path << "\n";
  }
  ctx.write_stdout(out.str());
  return ExitCode::ok;
}

ExitCode cmd_audio_at(CliContext& ctx, const std::vector<std::string>& args) {
  const bool json_any = ctx.effective_json(args);
  bool json_mode = ctx.default_json();
  std::string raw_draft_path;
  std::string raw_resource_root;
  std::optional<std::vector<std::int64_t>> timestamps_ms;
  std::uint32_t window_ms = 100U;

  for (std::size_t i = 2; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      ctx.write_stdout(
          "Usage: yacut audio at <draft.json> --at <ms[,ms...]> [--window-ms 100]\n"
          "  [--resource-root <dir>] [--json]\n");
      return ExitCode::ok;
    } else if (arg == "--at" && i + 1 < args.size()) {
      timestamps_ms = parse_timestamp_list(args[++i]);
      if (!timestamps_ms.has_value()) {
        return ctx.emit_error(
            json_any, "audio at", "invalid_argument",
            "invalid --at value (expected non-negative ms or comma-separated ms list)",
            ExitCode::usage_error);
      }
    } else if (arg == "--window-ms" && i + 1 < args.size()) {
      const auto val = parse_integer<std::uint32_t>(args[++i]);
      if (!val.has_value() || *val == 0U || *val > 5000U) {
        return ctx.emit_error(json_any, "audio at", "invalid_argument",
                              "invalid --window-ms value (expected 1..5000)",
                              ExitCode::usage_error);
      }
      window_ms = *val;
    } else if (arg == "--resource-root" && i + 1 < args.size()) {
      raw_resource_root = args[++i];
    } else if (!arg.empty() && arg[0] == '-') {
      return ctx.emit_error(json_any, "audio at", "invalid_argument",
                            "unknown or incomplete option: " + arg, ExitCode::usage_error);
    } else if (raw_draft_path.empty()) {
      raw_draft_path = arg;
    } else if (!timestamps_ms.has_value()) {
      timestamps_ms = parse_timestamp_list(arg);
      if (!timestamps_ms.has_value()) {
        return ctx.emit_error(json_any, "audio at", "invalid_argument",
                              "invalid timestamp argument: " + arg, ExitCode::usage_error);
      }
    } else {
      return ctx.emit_error(json_any, "audio at", "invalid_argument",
                            "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }

  if (raw_draft_path.empty() || !timestamps_ms.has_value() || timestamps_ms->empty()) {
    return ctx.emit_error(json_mode, "audio at", "missing_argument",
                          "audio at requires <draft.json> and --at <ms[,ms...]>",
                          ExitCode::usage_error);
  }

  std::string path_err_code;
  std::string path_err_msg;
  const auto resolved_draft = ctx.resolve_path(raw_draft_path, path_err_code, path_err_msg);
  if (!resolved_draft.has_value()) {
    return ctx.emit_error(json_mode, "audio at", path_err_code, path_err_msg,
                          ExitCode::usage_error);
  }
  const std::string& draft_path = *resolved_draft;

  std::string explicit_root;
  if (!raw_resource_root.empty()) {
    const auto resolved_root = ctx.resolve_path(raw_resource_root, path_err_code, path_err_msg);
    if (!resolved_root.has_value()) {
      return ctx.emit_error(json_mode, "audio at", path_err_code, path_err_msg,
                            ExitCode::usage_error);
    }
    explicit_root = *resolved_root;
  }

  if (ctx.is_cancelled()) {
    return ctx.emit_cancelled(json_mode, "audio at");
  }

  const std::string res_root = resolve_resource_root(draft_path, explicit_root);
  auto snap_res = editor::inspect_draft_audio_at(draft_path, res_root, *timestamps_ms, window_ms);
  if (!snap_res) {
    return ctx.emit_error(json_mode, "audio at", error_code_slug(snap_res.error()),
                          std::string("failed to inspect draft audio: ") +
                              std::string(core::error_message(snap_res.error())),
                          ExitCode::runtime_error);
  }

  if (json_mode) {
    json snaps = json::array();
    for (const auto& s : snap_res.value()) {
      json tracks = json::array();
      for (const auto& t : s.active_tracks) {
        tracks.push_back({
            {"track_id", t.track_id},
            {"clip_id", t.clip_id},
            {"asset_id", t.asset_id},
            {"muted", t.muted},
            {"source_offset_ms", t.source_offset_ms},
            {"speed", t.speed},
            {"reversed", t.reversed},
            {"clip_volume", t.clip_volume},
            {"track_volume", t.track_volume},
            {"fade_gain", t.fade_gain},
            {"effective_gain_linear", t.effective_gain_linear},
            {"effective_gain_db", t.effective_gain_db},
            {"track_rms_db", t.track_rms_db},
            {"track_peak_db", t.track_peak_db},
        });
      }
      snaps.push_back({
          {"timestamp_ms", s.timestamp_ms},
          {"window_ms", s.window_ms},
          {"active_tracks", std::move(tracks)},
          {"mix_rms_db", s.mix_rms_db},
          {"mix_peak_db", s.mix_peak_db},
          {"clipping_risk", s.clipping_risk},
          {"silent_gap", s.silent_gap},
      });
    }
    ctx.emit_json_ok("audio at", {
                                     {"path", draft_path},
                                     {"window_ms", window_ms},
                                     {"snapshots", std::move(snaps)},
                                 });
    return ExitCode::ok;
  }

  std::ostringstream out;
  out << std::fixed << std::setprecision(2);
  for (const auto& s : snap_res.value()) {
    out << "@ " << s.timestamp_ms << " ms (win=" << s.window_ms << " ms): mix_rms=" << s.mix_rms_db
        << " dBFS, mix_peak=" << s.mix_peak_db << " dBFS"
        << (s.clipping_risk ? " [CLIPPING_RISK]" : "") << (s.silent_gap ? " [SILENT]" : "")
        << ", tracks=" << s.active_tracks.size() << "\n";
    for (const auto& t : s.active_tracks) {
      out << "    " << t.track_id << "/" << t.clip_id << " (" << t.asset_id
          << "): gain=" << t.effective_gain_db << " dB, rms=" << t.track_rms_db
          << " dBFS, peak=" << t.track_peak_db << " dBFS" << (t.muted ? " [MUTED]" : "") << "\n";
    }
  }
  ctx.write_stdout(out.str());
  return ExitCode::ok;
}

}  // namespace

ExitCode cmd_audio(CliContext& ctx, const std::vector<std::string>& args) {
  const bool json_mode = ctx.effective_json(args);
  if (args.size() < 2) {
    return ctx.emit_error(json_mode, "audio", "missing_argument",
                          "missing audio subcommand (expected: analyze | at)",
                          ExitCode::usage_error);
  }
  if (args[1] == "--help" || args[1] == "-h") {
    ctx.write_stdout(
        "Usage:\n"
        "  yacut audio analyze <file|draft.json> [--silence-db N] [--min-silence-ms N]\n"
        "    [--peak-ms N] [--beats] [--waveform <out.png>] [--resource-root <dir>] [--json]\n"
        "  yacut audio at <draft.json> --at <ms[,ms...]> [--window-ms 100]\n"
        "    [--resource-root <dir>] [--json]\n");
    return ExitCode::ok;
  }
  if (args[1] == "analyze") {
    return cmd_audio_analyze(ctx, args);
  }
  if (args[1] == "at") {
    return cmd_audio_at(ctx, args);
  }
  return ctx.emit_error(json_mode, "audio", "invalid_argument",
                        "unknown audio subcommand: " + args[1], ExitCode::usage_error);
}

}  // namespace yacut::cli
