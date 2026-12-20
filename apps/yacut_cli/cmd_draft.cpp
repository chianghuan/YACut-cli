// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "cli_common.hpp"

#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "yacut/draft/draft_loader.hpp"
#include "yacut/draft/draft_validator.hpp"
#include "yacut/editor/exporter.hpp"
#include "yacut/editor/presets.hpp"

namespace yacut::cli {
namespace {

ExitCode emit_export_result(bool json_mode, bool ok, const json& payload, ExitCode code) {
  if (json_mode) {
    json line = payload;
    line["event"] = "result";
    line["ok"] = ok;
    line["command"] = "export";
    std::cout << line.dump() << "\n";
    std::cout.flush();
  }
  return code;
}

}  // namespace

// ---- Subcommand: validate --------------------------------------------------

ExitCode cmd_validate(const std::vector<std::string>& args) {
  const bool json_any = has_json_flag(args);
  bool json_mode = false;
  std::string draft_path;
  std::string resource_root;
  std::string workflow_name;
  std::string preset_name;

  for (std::size_t i = 1; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      std::cout << "Usage: yacut validate <draft.json> [--resource-root <dir>]\n"
                   "  [--workflow <id>] [--preset <id>] [--json]\n";
      return ExitCode::ok;
    } else if (arg == "--resource-root" && i + 1 < args.size()) {
      resource_root = args[++i];
    } else if (arg == "--workflow" && i + 1 < args.size()) {
      workflow_name = args[++i];
    } else if (arg == "--preset" && i + 1 < args.size()) {
      preset_name = args[++i];
    } else if (!arg.empty() && arg[0] == '-') {
      return emit_error(json_any, "validate", "invalid_argument",
                        "unknown or incomplete option: " + arg, ExitCode::usage_error);
    } else if (draft_path.empty()) {
      draft_path = arg;
    } else {
      return emit_error(json_any, "validate", "invalid_argument",
                        "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }

  if (draft_path.empty()) {
    return emit_error(json_mode, "validate", "missing_argument",
                      "missing required <draft.json> argument", ExitCode::usage_error);
  }

  editor::EditorConfig editor_cfg{};
  if (!workflow_name.empty()) {
    const auto wf = editor::parse_workflow_preset(workflow_name);
    if (!wf.has_value()) {
      return emit_error(json_mode, "validate", "invalid_preset",
                        "unknown workflow preset: " + workflow_name, ExitCode::usage_error);
    }
    editor_cfg = editor::make_editor_config(*wf);
  }

  editor::ExportConfig export_cfg{};
  if (!preset_name.empty()) {
    const auto ep = editor::parse_export_preset(preset_name);
    if (!ep.has_value()) {
      return emit_error(json_mode, "validate", "invalid_preset",
                        "unknown export preset: " + preset_name, ExitCode::usage_error);
    }
    export_cfg = editor::make_export_config(*ep);
  }

  std::string read_err;
  const std::optional<std::string> draft_json = read_text_file(draft_path, read_err);
  if (!draft_json.has_value()) {
    return emit_error(json_mode, "validate", "io_error", read_err, ExitCode::runtime_error);
  }

  const std::string res_root = resolve_resource_root(draft_path, resource_root);

  json issues = json::array();
  json errors = json::array();
  json warnings = json::array();
  json diagnostics = json::array();

  draft::ValidationOptions val_opts{};
  val_opts.resource_root = res_root;
  val_opts.check_asset_files = true;
  const draft::ValidationReport val_report = draft::validate_draft_json(*draft_json, val_opts);

  for (const auto& issue : val_report.issues) {
    json item = {
        {"severity", validation_severity_name(issue.severity)},
        {"path", issue.path},
        {"code", issue.code},
        {"message", issue.message},
    };
    if (!issue.hint.empty()) {
      item["hint"] = issue.hint;
    }
    issues.push_back(item);
    if (issue.severity == draft::ValidationSeverity::error) {
      errors.push_back(std::move(item));
    } else if (issue.severity == draft::ValidationSeverity::warning) {
      warnings.push_back(std::move(item));
    }
  }

  std::uint32_t canvas_w = 0;
  std::uint32_t canvas_h = 0;
  const core::Expected<draft::ParseResult> parsed = draft::parse_draft(*draft_json);
  if (parsed) {
    const draft::DraftDocument& doc = parsed.value().document;
    if (doc.media != nullptr) {
      canvas_w = doc.media->canvas.width;
      canvas_h = doc.media->canvas.height;
    }

    editor::PreflightEnvironment env = editor::default_preflight_environment();
    env.canvas_width = canvas_w;
    env.canvas_height = canvas_h;
    const editor::PreflightReport preflight =
        editor::validate_preset_compatibility(editor_cfg, export_cfg, env);
    diagnostics = serialize_diagnostics(preflight);
    for (const auto& d : preflight.diagnostics) {
      json item = {
          {"severity", severity_name(d.severity)},
          {"path", ""},
          {"code", d.code},
          {"message", d.message},
      };
      if (!d.suggested_preset.empty()) {
        item["hint"] = "Try preset: " + d.suggested_preset;
      }
      if (d.severity == editor::PreflightSeverity::error) {
        issues.push_back(item);
        errors.push_back(std::move(item));
      } else if (d.severity == editor::PreflightSeverity::warning) {
        issues.push_back(item);
        warnings.push_back(std::move(item));
      }
    }
  }

  const bool valid = errors.empty();
  const json data = {
      {"valid", valid},
      {"draft_path", draft_path},
      {"resource_root", res_root},
      {"canvas_width", canvas_w},
      {"canvas_height", canvas_h},
      {"issues", issues},
      {"errors", errors},
      {"warnings", warnings},
      {"diagnostics", diagnostics},
  };

  if (!valid) {
    if (json_mode) {
      return emit_error(true, "validate", "validation_failed",
                        "draft validation failed with " + std::to_string(errors.size()) +
                            " error(s)",
                        ExitCode::validation_error, data);
    }
    std::cerr << "Validation failed (" << errors.size() << " error(s)):\n";
    for (const auto& e : errors) {
      const std::string path = e.value("path", "");
      std::cerr << "  [error] " << e.value("code", "");
      if (!path.empty()) {
        std::cerr << " (" << path << ")";
      }
      std::cerr << ": " << e.value("message", "") << "\n";
      const std::string hint = e.value("hint", "");
      if (!hint.empty()) {
        std::cerr << "          hint: " << hint << "\n";
      }
    }
    return ExitCode::validation_error;
  }

  if (json_mode) {
    emit_json_ok("validate", data);
  } else {
    std::cout << "Draft valid (" << canvas_w << "x" << canvas_h << ")";
    if (!warnings.empty()) {
      std::cout << " with " << warnings.size() << " warning(s)";
    }
    std::cout << ".\n";
  }
  return ExitCode::ok;
}

// ---- Subcommand: export ----------------------------------------------------

ExitCode cmd_export(const std::vector<std::string>& args) {
  const bool json_any = has_json_flag(args);
  bool json_mode = false;
  std::string draft_path;
  std::string output_path;
  std::string workflow_name;
  std::string preset_name;
  std::string resource_root;
  std::optional<std::uint32_t> width;
  std::optional<std::uint32_t> height;
  std::optional<core::RationalFps> fps;
  std::optional<std::uint64_t> bitrate;
  std::optional<std::int64_t> in_ms;
  std::optional<std::int64_t> out_ms;
  bool no_video = false;
  bool no_audio = false;
  bool cpu_only = false;

  for (std::size_t i = 1; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      std::cout << "Usage: yacut export <draft.json> -o <out> [--workflow <id>] [--preset <id>]\n"
                   "  [--width N] [--height N] [--fps N/D] [--bitrate N]\n"
                   "  [--in <ms>] [--out <ms>] [--no-video] [--no-audio] [--cpu]\n"
                   "  [--resource-root <dir>] [--json]\n";
      return ExitCode::ok;
    } else if ((arg == "-o" || arg == "--output") && i + 1 < args.size()) {
      output_path = args[++i];
    } else if (arg == "--workflow" && i + 1 < args.size()) {
      workflow_name = args[++i];
    } else if (arg == "--preset" && i + 1 < args.size()) {
      preset_name = args[++i];
    } else if (arg == "--width" && i + 1 < args.size()) {
      width = parse_integer<std::uint32_t>(args[++i]);
      if (!width.has_value() || *width == 0U) {
        return emit_error(json_any, "export", "invalid_argument", "invalid --width value",
                          ExitCode::usage_error);
      }
    } else if (arg == "--height" && i + 1 < args.size()) {
      height = parse_integer<std::uint32_t>(args[++i]);
      if (!height.has_value() || *height == 0U) {
        return emit_error(json_any, "export", "invalid_argument", "invalid --height value",
                          ExitCode::usage_error);
      }
    } else if (arg == "--fps" && i + 1 < args.size()) {
      fps = parse_fps(args[++i]);
      if (!fps.has_value()) {
        return emit_error(json_any, "export", "invalid_argument",
                          "invalid --fps value (expected N or N/D)", ExitCode::usage_error);
      }
    } else if (arg == "--bitrate" && i + 1 < args.size()) {
      bitrate = parse_integer<std::uint64_t>(args[++i]);
      if (!bitrate.has_value() || *bitrate == 0ULL) {
        return emit_error(json_any, "export", "invalid_argument", "invalid --bitrate value",
                          ExitCode::usage_error);
      }
    } else if (arg == "--in" && i + 1 < args.size()) {
      in_ms = parse_integer<std::int64_t>(args[++i]);
      if (!in_ms.has_value() || *in_ms < 0) {
        return emit_error(json_any, "export", "invalid_argument", "invalid --in value",
                          ExitCode::usage_error);
      }
    } else if (arg == "--out" && i + 1 < args.size()) {
      out_ms = parse_integer<std::int64_t>(args[++i]);
      if (!out_ms.has_value() || *out_ms < 0) {
        return emit_error(json_any, "export", "invalid_argument", "invalid --out value",
                          ExitCode::usage_error);
      }
    } else if (arg == "--no-video") {
      no_video = true;
    } else if (arg == "--no-audio") {
      no_audio = true;
    } else if (arg == "--cpu") {
      cpu_only = true;
    } else if (arg == "--resource-root" && i + 1 < args.size()) {
      resource_root = args[++i];
    } else if (!arg.empty() && arg[0] == '-') {
      return emit_error(json_any, "export", "invalid_argument",
                        "unknown or incomplete option: " + arg, ExitCode::usage_error);
    } else if (draft_path.empty()) {
      draft_path = arg;
    } else {
      return emit_error(json_any, "export", "invalid_argument",
                        "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }

  if (draft_path.empty() || output_path.empty()) {
    return emit_error(json_mode, "export", "missing_argument",
                      "export requires <draft.json> and -o <out>", ExitCode::usage_error);
  }
  if (in_ms.has_value() && out_ms.has_value() && *out_ms > 0 && *out_ms <= *in_ms) {
    return emit_error(json_mode, "export", "invalid_argument",
                      "--out must be greater than --in", ExitCode::usage_error);
  }

  editor::EditorConfig editor_cfg{};
  if (!workflow_name.empty()) {
    const auto wf = editor::parse_workflow_preset(workflow_name);
    if (!wf.has_value()) {
      return emit_error(json_mode, "export", "invalid_preset",
                        "unknown workflow preset: " + workflow_name, ExitCode::usage_error);
    }
    editor_cfg = editor::make_editor_config(*wf);
  }
  if (cpu_only) {
    editor_cfg.prefer_gpu = false;
  }

  editor::ExportConfig export_cfg{};
  if (!preset_name.empty()) {
    const auto ep = editor::parse_export_preset(preset_name);
    if (!ep.has_value()) {
      return emit_error(json_mode, "export", "invalid_preset",
                        "unknown export preset: " + preset_name, ExitCode::usage_error);
    }
    export_cfg = editor::make_export_config(*ep, output_path);
  } else {
    export_cfg.output_path = output_path;
    export_cfg.container.format = infer_container_format(output_path);
  }

  if (width.has_value()) export_cfg.video.width = *width;
  if (height.has_value()) export_cfg.video.height = *height;
  if (fps.has_value()) export_cfg.video.fps = *fps;
  if (bitrate.has_value()) {
    export_cfg.video.rate_control.mode = hal::VideoRateControlMode::vbr;
    export_cfg.video.rate_control.target_bitrate_bps = *bitrate;
  }
  if (in_ms.has_value()) export_cfg.export_in = std::chrono::milliseconds(*in_ms);
  if (out_ms.has_value()) export_cfg.export_out = std::chrono::milliseconds(*out_ms);
  if (no_video) export_cfg.video.enabled = false;
  if (no_audio) export_cfg.audio.enabled = false;

  std::string err_code;
  std::string err_msg;
  auto opened = open_draft_editor(draft_path, resource_root, editor_cfg, !cpu_only,
                                  err_code, err_msg);
  if (!opened.has_value()) {
    if (json_mode) {
      return emit_export_result(true, false,
                                {{"error", {{"code", err_code}, {"message", err_msg}}}},
                                ExitCode::runtime_error);
    }
    std::cerr << "Error [" << err_code << "]: " << err_msg << "\n";
    return ExitCode::runtime_error;
  }

  editor::YACutEditor& ed = *opened->editor;
  editor::PreflightEnvironment env = editor::default_preflight_environment();
  env.canvas_width = ed.canvas_width();
  env.canvas_height = ed.canvas_height();

  const editor::PreflightReport preflight =
      editor::validate_preset_compatibility(editor_cfg, export_cfg, env);
  const json preflight_diag = serialize_diagnostics(preflight);
  json warnings_json = json::array();
  for (const std::string& w : ed.warnings()) {
    warnings_json.push_back(w);
  }
  for (const auto& d : preflight.diagnostics) {
    if (d.severity == editor::PreflightSeverity::warning) {
      warnings_json.push_back(d.code + ": " + d.message);
    }
  }

  if (preflight.has_errors()) {
    std::string first_err = "preflight compatibility check failed";
    for (const auto& d : preflight.diagnostics) {
      if (d.severity == editor::PreflightSeverity::error) {
        first_err = d.code + ": " + d.message;
        break;
      }
    }
    if (json_mode) {
      return emit_export_result(
          true, false,
          {
              {"error", {{"code", "preflight_failed"}, {"message", first_err}}},
              {"data", {{"diagnostics", preflight_diag}, {"warnings", warnings_json}}},
          },
          ExitCode::validation_error);
    }
    std::cerr << "Preflight failed:\n";
    for (const auto& d : preflight.diagnostics) {
      if (d.severity == editor::PreflightSeverity::error) {
        std::cerr << "  [error] " << d.code << ": " << d.message << "\n";
      }
    }
    return ExitCode::validation_error;
  }

  const core::Status attach_st = ed.attach_exporter(export_cfg);
  if (!attach_st.ok()) {
    const std::string msg = std::string("failed to attach exporter: ") +
                            std::string(core::error_message(attach_st.error()));
    if (json_mode) {
      return emit_export_result(
          true, false,
          {{"error", {{"code", error_code_slug(attach_st.error())}, {"message", msg}}}},
          ExitCode::runtime_error);
    }
    std::cerr << "Error [" << error_code_slug(attach_st.error()) << "]: " << msg << "\n";
    return ExitCode::runtime_error;
  }

  std::mutex io_mutex;
  auto on_progress = [&](const editor::ExportSnapshot& snap) {
    const std::int64_t pts_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(snap.exported_pts).count();
    std::lock_guard<std::mutex> lock(io_mutex);
    if (json_mode) {
      const json evt = {
          {"event", "progress"},
          {"progress", snap.progress},
          {"frames", snap.committed_frames},
          {"pts_ms", pts_ms},
      };
      std::cout << evt.dump() << "\n";
      std::cout.flush();
    } else {
      std::cerr << "\rExporting: " << std::fixed << std::setprecision(1)
                << (snap.progress * 100.0) << "% (" << snap.committed_frames << " frames, "
                << pts_ms << " ms)" << std::flush;
    }
  };

  core::Status st = ed.exporter().start(on_progress);
  if (st.ok()) {
    st = ed.exporter().wait();
  }
  const editor::ExportSnapshot final_snap = ed.exporter().snapshot();
  static_cast<void>(ed.detach_target());

  if (!json_mode) {
    std::cerr << "\n";
  }

  if (!st.ok() || final_snap.state != editor::ExportState::completed) {
    const core::ErrorCode ec = !st.ok() ? st.error() : final_snap.error.error();
    const std::string msg =
        std::string("export failed: ") + std::string(core::error_message(ec));
    if (json_mode) {
      return emit_export_result(
          true, false,
          {{"error", {{"code", error_code_slug(ec)}, {"message", msg}}}},
          ExitCode::runtime_error);
    }
    std::cerr << "Error [" << error_code_slug(ec) << "]: " << msg << "\n";
    return ExitCode::runtime_error;
  }

  const std::int64_t export_dur_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(final_snap.export_duration).count();
  const json data = {
      {"output_path", output_path},
      {"bytes_written", final_snap.bytes_written},
      {"committed_frames", final_snap.committed_frames},
      {"total_frames", final_snap.total_frames},
      {"duration_ms", export_dur_ms},
      {"active_video_backend", final_snap.active_video_backend},
      {"active_audio_backend", final_snap.active_audio_backend},
      {"warnings", warnings_json},
      {"diagnostics", preflight_diag},
  };

  if (json_mode) {
    return emit_export_result(true, true, {{"data", data}}, ExitCode::ok);
  }

  std::cout << "Export completed: " << output_path << " (" << final_snap.bytes_written
            << " bytes, " << final_snap.committed_frames << " frames, video="
            << final_snap.active_video_backend << ", audio=" << final_snap.active_audio_backend
            << ")\n";
  return ExitCode::ok;
}

}  // namespace yacut::cli
