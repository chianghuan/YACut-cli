// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "preview_server/export_runner.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <string_view>
#include <utility>

#include <nlohmann/json.hpp>

#include "preview_server/platform_process.hpp"
#include "yacut/editor/presets.hpp"

namespace yacut::preview_server {

namespace {

using json = nlohmann::json;
namespace fs = std::filesystem;

std::string apply_resolution_to_suffix(std::string suffix, const std::string& resolution_override) {
  if (resolution_override.empty()) {
    return suffix;
  }
  const std::string tag = (resolution_override == "match_canvas") ? "canvas" : resolution_override;
  static constexpr std::array<std::string_view, 6> kResTokens = {
      "2160p", "1440p", "1080p", "720p", "480p", "4k",
  };
  for (std::string_view tok : kResTokens) {
    const std::size_t pos = suffix.find(tok);
    if (pos != std::string::npos) {
      suffix.replace(pos, tok.size(), tag);
      return suffix;
    }
  }
  return suffix + "_" + tag;
}

std::string build_default_output_path(const std::string& draft_path, const std::string& preset_name,
                                      const std::string& container_format,
                                      const std::string& resolution_override) {
  const std::string ext = container_format.empty() ? "mp4" : container_format;
  const fs::path src = path_from_utf8(draft_path);
  const fs::path dir = src.has_parent_path() ? src.parent_path() : fs::current_path();
  const std::string stem = path_to_utf8(src.stem());
  const std::string base = stem.empty() ? "yacut_export" : stem;
  std::string suffix = preset_name.empty() ? "export" : preset_name;
  suffix = apply_resolution_to_suffix(std::move(suffix), resolution_override);
  return path_to_utf8(dir / path_from_utf8(base + "_" + suffix + "." + ext));
}

void apply_request_overrides(const ExportRequest& req, yacut::editor::ExportConfig& cfg) {
  bool resolution_overridden = false;
  if (req.resolution == "match_canvas") {
    cfg.video.width = 0;
    cfg.video.height = 0;
    cfg.video.resolution_preset = yacut::editor::ResolutionPreset::match_canvas;
    resolution_overridden = true;
  } else if (req.resolution == "480p") {
    cfg.video.width = 0;
    cfg.video.height = 0;
    cfg.video.resolution_preset = yacut::editor::ResolutionPreset::p480;
    resolution_overridden = true;
  } else if (req.resolution == "720p") {
    cfg.video.width = 0;
    cfg.video.height = 0;
    cfg.video.resolution_preset = yacut::editor::ResolutionPreset::p720;
    resolution_overridden = true;
  } else if (req.resolution == "1080p") {
    cfg.video.width = 0;
    cfg.video.height = 0;
    cfg.video.resolution_preset = yacut::editor::ResolutionPreset::p1080;
    resolution_overridden = true;
  } else if (req.resolution == "1440p") {
    cfg.video.width = 0;
    cfg.video.height = 0;
    cfg.video.resolution_preset = yacut::editor::ResolutionPreset::p1440_2k;
    resolution_overridden = true;
  } else if (req.resolution == "2160p") {
    cfg.video.width = 0;
    cfg.video.height = 0;
    cfg.video.resolution_preset = yacut::editor::ResolutionPreset::p2160_4k;
    resolution_overridden = true;
  }

  // When overriding resolution on a fixed-bitrate VBR preset (e.g. youtube_1080p_sdr -> 480p),
  // switch to resolution-adaptive preset_auto unless the user explicitly chose a quality preset.
  if (resolution_overridden && req.quality.empty() &&
      cfg.video.rate_control.mode == yacut::hal::VideoRateControlMode::vbr) {
    cfg.video.rate_control.mode = yacut::hal::VideoRateControlMode::preset_auto;
    cfg.video.rate_control.quality_preset = yacut::hal::VideoQualityPreset::standard;
    cfg.video.rate_control.target_bitrate_bps = 0;
    cfg.video.rate_control.max_bitrate_bps = 0;
  }

  if (req.fps >= 12U && req.fps <= 120U) {
    cfg.video.fps = yacut::core::RationalFps{req.fps, 1U};
  }

  if (req.codec == "h264") {
    cfg.video.enabled = true;
    cfg.video.codec = yacut::hal::VideoCodec::h264;
    cfg.video.profile = yacut::hal::VideoProfile::auto_select;
  } else if (req.codec == "hevc") {
    cfg.video.enabled = true;
    cfg.video.codec = yacut::hal::VideoCodec::hevc;
    cfg.video.profile = yacut::hal::VideoProfile::auto_select;
  } else if (req.codec == "av1") {
    cfg.video.enabled = true;
    cfg.video.codec = yacut::hal::VideoCodec::av1;
    cfg.video.profile = yacut::hal::VideoProfile::auto_select;
  } else if (req.codec == "vp9") {
    cfg.video.enabled = true;
    cfg.video.codec = yacut::hal::VideoCodec::vp9;
    cfg.video.profile = yacut::hal::VideoProfile::auto_select;
    if (req.format.empty() && cfg.container.format == "mp4") {
      cfg.container.format = "webm";
    }
  } else if (req.codec == "prores") {
    cfg.video.enabled = true;
    cfg.video.codec = yacut::hal::VideoCodec::prores;
    cfg.video.profile = yacut::hal::VideoProfile::prores_422_hq;
    if (req.format.empty() && cfg.container.format != "mov") {
      cfg.container.format = "mov";
    }
  }

  if (req.quality == "low") {
    cfg.video.rate_control.mode = yacut::hal::VideoRateControlMode::preset_auto;
    cfg.video.rate_control.quality_preset = yacut::hal::VideoQualityPreset::low;
  } else if (req.quality == "standard") {
    cfg.video.rate_control.mode = yacut::hal::VideoRateControlMode::preset_auto;
    cfg.video.rate_control.quality_preset = yacut::hal::VideoQualityPreset::standard;
  } else if (req.quality == "high") {
    cfg.video.rate_control.mode = yacut::hal::VideoRateControlMode::preset_auto;
    cfg.video.rate_control.quality_preset = yacut::hal::VideoQualityPreset::high;
  } else if (req.quality == "ultra") {
    cfg.video.rate_control.mode = yacut::hal::VideoRateControlMode::preset_auto;
    cfg.video.rate_control.quality_preset = yacut::hal::VideoQualityPreset::ultra;
  }

  if (!req.format.empty()) {
    cfg.container.format = req.format;
    if (req.format == "wav" || req.format == "m4a" || req.format == "mp3") {
      cfg.video.enabled = false;
    }
  }

  if (req.subtitle_mode == "burn_in") {
    cfg.subtitle.mode = yacut::editor::SubtitleExportMode::burn_in;
  } else if (req.subtitle_mode == "soft_mux") {
    cfg.subtitle.mode = yacut::editor::SubtitleExportMode::soft_mux;
  } else if (req.subtitle_mode == "none") {
    cfg.subtitle.mode = yacut::editor::SubtitleExportMode::none;
  }

  if (req.subtitle_sidecar == "none") {
    cfg.subtitle.sidecar_format = yacut::editor::SubtitleSidecarFormat::none;
  } else if (req.subtitle_sidecar == "srt") {
    cfg.subtitle.sidecar_format = yacut::editor::SubtitleSidecarFormat::srt;
  } else if (req.subtitle_sidecar == "vtt") {
    cfg.subtitle.sidecar_format = yacut::editor::SubtitleSidecarFormat::vtt;
  } else if (req.subtitle_sidecar == "ass") {
    cfg.subtitle.sidecar_format = yacut::editor::SubtitleSidecarFormat::ass;
  }
}

std::vector<std::string> collect_sidecar_paths(const std::string& output_path,
                                               yacut::editor::SubtitleSidecarFormat fmt) {
  std::vector<std::string> out;
  std::string ext;
  switch (fmt) {
    case yacut::editor::SubtitleSidecarFormat::srt:
      ext = ".srt";
      break;
    case yacut::editor::SubtitleSidecarFormat::vtt:
      ext = ".vtt";
      break;
    case yacut::editor::SubtitleSidecarFormat::ass:
      ext = ".ass";
      break;
    case yacut::editor::SubtitleSidecarFormat::none:
    default:
      return out;
  }

  const fs::path target = path_from_utf8(output_path);
  const fs::path dir = target.has_parent_path() ? target.parent_path() : fs::current_path();
  const std::string stem = path_to_utf8(target.stem());
  if (stem.empty()) {
    return out;
  }

  auto to_lower = [](std::string s) {
    for (char& ch : s) {
      ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
  };
  const std::string stem_low = to_lower(stem);
  const std::string exact_low = stem_low + ext;
  const std::string prefix_low = stem_low + ".";

  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(dir, ec)) {
    if (ec) {
      break;
    }
    if (!entry.is_regular_file(ec)) {
      continue;
    }
    const std::string name_low = to_lower(path_to_utf8(entry.path().filename()));
    const bool exact_match = (name_low == exact_low);
    const bool multi_match =
        name_low.size() > prefix_low.size() + ext.size() &&
        name_low.compare(0, prefix_low.size(), prefix_low) == 0 &&
        name_low.compare(name_low.size() - ext.size(), ext.size(), ext) == 0;
    if (exact_match || multi_match) {
      out.push_back(path_to_utf8(entry.path()));
    }
  }
  std::sort(out.begin(), out.end());
  return out;
}

const char* export_state_str(yacut::editor::ExportState st) noexcept {
  switch (st) {
    case yacut::editor::ExportState::running:
      return "running";
    case yacut::editor::ExportState::completed:
      return "completed";
    case yacut::editor::ExportState::cancelled:
      return "cancelled";
    case yacut::editor::ExportState::failed:
      return "failed";
    case yacut::editor::ExportState::paused:
      return "paused";
    case yacut::editor::ExportState::idle:
    default:
      return "idle";
  }
}

}  // namespace

ExportRunner::ExportRunner(StatusCallback on_status) : on_status_(std::move(on_status)) {}

ExportRunner::~ExportRunner() { shutdown(); }

bool ExportRunner::running() const noexcept { return running_.load(std::memory_order_relaxed); }

void ExportRunner::join_worker() {
  std::thread t;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (worker_.joinable()) {
      t = std::move(worker_);
    }
  }
  if (t.joinable()) {
    t.join();
  }
}

void ExportRunner::cancel() {
  std::shared_ptr<yacut::editor::YACutEditor> ed;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    ed = active_editor_;
  }
  if (ed) {
    static_cast<void>(ed->exporter().cancel());
  }
}

void ExportRunner::shutdown() {
  cancel();
  join_worker();
}

std::string ExportRunner::status_json() const {
  std::lock_guard<std::mutex> lock(mutex_);
  json j;
  j["type"] = "export_status";
  j["state"] = state_;
  j["progress"] = progress_;
  j["committed_frames"] = committed_frames_;
  j["total_frames"] = total_frames_;
  j["bytes_written"] = bytes_written_;
  j["elapsed_ms"] = elapsed_ms_;
  j["output_path"] = output_path_;
  j["sidecar_paths"] = sidecar_paths_;
  j["preset"] = preset_;
  if (error_.empty()) {
    j["error"] = nullptr;
  } else {
    j["error"] = error_;
  }
  return j.dump();
}

std::string ExportRunner::capabilities_json() {
  const auto env = yacut::editor::default_preflight_environment();
  const yacut::editor::EditorConfig dummy_editor_cfg{};

  auto check_codec = [&](const std::string& id, yacut::hal::VideoCodec codec) -> json {
    if (codec == yacut::hal::VideoCodec::h264 && !env.allow_gpl_codecs && !env.has_hw_h264_encoder) {
      return {{"supported", false},
              {"reason", "H.264 unavailable under current license/platform (no HW encoder & GPL disabled)"}};
    }
    if (codec == yacut::hal::VideoCodec::hevc && !env.allow_gpl_codecs && !env.has_hw_hevc_encoder) {
      return {{"supported", false},
              {"reason", "H.265/HEVC unavailable under current license/platform (no HW encoder & GPL disabled)"}};
    }
    yacut::editor::ExportConfig cfg =
        yacut::editor::make_export_config(yacut::editor::ExportPreset::youtube_1080p_sdr);
    cfg.video.codec = codec;
    if (codec == yacut::hal::VideoCodec::prores) {
      cfg.container.format = "mov";
    } else if (codec == yacut::hal::VideoCodec::vp9) {
      cfg.container.format = "webm";
    }
    const auto report = yacut::editor::validate_preset_compatibility(dummy_editor_cfg, cfg, env);
    for (const auto& d : report.diagnostics) {
      if (d.severity == yacut::editor::PreflightSeverity::error) {
        return {{"supported", false}, {"reason", d.message}};
      }
    }
    (void)id;
    return {{"supported", true}, {"reason", ""}};
  };

  json codecs;
  codecs["h264"] = check_codec("h264", yacut::hal::VideoCodec::h264);
  codecs["hevc"] = check_codec("hevc", yacut::hal::VideoCodec::hevc);
  codecs["av1"] = check_codec("av1", yacut::hal::VideoCodec::av1);
  codecs["vp9"] = check_codec("vp9", yacut::hal::VideoCodec::vp9);
  codecs["prores"] = check_codec("prores", yacut::hal::VideoCodec::prores);

  json presets;
  for (const auto& info : yacut::editor::list_export_presets()) {
    const auto cfg = yacut::editor::make_export_config(info.id);
    const auto report = yacut::editor::validate_preset_compatibility(dummy_editor_cfg, cfg, env);
    std::string reason;
    for (const auto& d : report.diagnostics) {
      if (d.severity == yacut::editor::PreflightSeverity::error) {
        reason = d.message;
        break;
      }
    }
    presets[std::string(info.name)] = {{"supported", reason.empty()}, {"reason", reason}};
  }

  json out;
  out["type"] = "export_capabilities";
  out["is_macos"] = env.is_macos;
  out["allow_gpl_codecs"] = env.allow_gpl_codecs;
  out["has_hw_h264"] = env.has_hw_h264_encoder;
  out["has_hw_hevc"] = env.has_hw_hevc_encoder;
  out["codecs"] = std::move(codecs);
  out["presets"] = std::move(presets);
  return out.dump();
}

void ExportRunner::emit_status_locked() {
  json j;
  j["type"] = "export_status";
  j["state"] = state_;
  j["progress"] = progress_;
  j["committed_frames"] = committed_frames_;
  j["total_frames"] = total_frames_;
  j["bytes_written"] = bytes_written_;
  j["elapsed_ms"] = elapsed_ms_;
  j["output_path"] = output_path_;
  j["sidecar_paths"] = sidecar_paths_;
  j["preset"] = preset_;
  if (error_.empty()) {
    j["error"] = nullptr;
  } else {
    j["error"] = error_;
  }
  const std::string payload = j.dump();
  if (on_status_) {
    on_status_(payload);
  }
}

bool ExportRunner::start(std::unique_ptr<yacut::editor::YACutEditor> cloned_editor,
                         const std::string& draft_path, const ExportRequest& req,
                         std::string& error_out) {
  if (running_.load(std::memory_order_relaxed)) {
    error_out = "An export job is already running";
    return false;
  }
  join_worker();

  if (!cloned_editor) {
    error_out = "Failed to clone editor for export";
    return false;
  }

  const auto preset_opt = yacut::editor::parse_export_preset(req.preset);
  const yacut::editor::ExportPreset preset =
      preset_opt.value_or(yacut::editor::ExportPreset::youtube_1080p_sdr);
  const std::string preset_name(yacut::editor::export_preset_name(preset));

  yacut::editor::ExportConfig cfg = yacut::editor::make_export_config(preset);
  apply_request_overrides(req, cfg);
  cfg.output_path =
      req.output_path.empty()
          ? build_default_output_path(draft_path, preset_name, cfg.container.format, req.resolution)
          : req.output_path;

  std::shared_ptr<yacut::editor::YACutEditor> shared_editor(std::move(cloned_editor));
  {
    std::lock_guard<std::mutex> lock(mutex_);
    active_editor_ = shared_editor;
    state_ = "running";
    progress_ = 0.0;
    committed_frames_ = 0;
    total_frames_ = 0;
    bytes_written_ = 0;
    elapsed_ms_ = 0;
    started_at_ = std::chrono::steady_clock::now();
    output_path_ = cfg.output_path;
    sidecar_paths_.clear();
    preset_ = preset_name;
    error_.clear();
    running_.store(true, std::memory_order_relaxed);
    emit_status_locked();
  }

  worker_ = std::thread([this, shared_editor = std::move(shared_editor), cfg = std::move(cfg)]() {
    auto last_emit = std::chrono::steady_clock::now();

    const auto attach_st = shared_editor->attach_exporter(cfg);
    if (!attach_st.ok()) {
      std::lock_guard<std::mutex> lock(mutex_);
      state_ = "failed";
      error_ = "attach_exporter failed (code " + std::to_string(static_cast<int>(attach_st.error())) +
               ")";
      active_editor_.reset();
      running_.store(false, std::memory_order_relaxed);
      emit_status_locked();
      return;
    }

    auto& exporter = shared_editor->exporter();
    const auto start_st = exporter.start([this, &last_emit](const yacut::editor::ExportSnapshot& s) {
      const auto now = std::chrono::steady_clock::now();
      const bool terminal = (s.state != yacut::editor::ExportState::running);
      if (!terminal && (now - last_emit) < std::chrono::milliseconds(150)) {
        return;
      }
      last_emit = now;
      std::lock_guard<std::mutex> lock(mutex_);
      state_ = export_state_str(s.state);
      progress_ = s.progress;
      committed_frames_ = s.committed_frames;
      total_frames_ = s.total_frames;
      bytes_written_ = s.bytes_written;
      elapsed_ms_ =
          std::chrono::duration_cast<std::chrono::milliseconds>(now - started_at_).count();
      if (!s.error.ok()) {
        error_ = std::string(yacut::core::error_message(s.error.error())) + " (code " +
                 std::to_string(static_cast<int>(s.error.error())) + ")";
      }
      emit_status_locked();
    });

    if (!start_st.ok()) {
      static_cast<void>(shared_editor->detach_target());
      std::lock_guard<std::mutex> lock(mutex_);
      state_ = "failed";
      error_ = "exporter.start failed (code " + std::to_string(static_cast<int>(start_st.error())) +
               ")";
      active_editor_.reset();
      running_.store(false, std::memory_order_relaxed);
      emit_status_locked();
      return;
    }

    static_cast<void>(exporter.wait());
    const auto final_snap = exporter.snapshot();
    static_cast<void>(shared_editor->detach_target());
    std::vector<std::string> sidecars;
    if (final_snap.state == yacut::editor::ExportState::completed) {
      sidecars = collect_sidecar_paths(cfg.output_path, cfg.subtitle.sidecar_format);
    }

    const auto finished_at = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(mutex_);
    state_ = export_state_str(final_snap.state);
    progress_ = (final_snap.state == yacut::editor::ExportState::completed) ? 1.0 : final_snap.progress;
    committed_frames_ = final_snap.committed_frames;
    total_frames_ = final_snap.total_frames;
    bytes_written_ = final_snap.bytes_written;
    elapsed_ms_ =
        std::chrono::duration_cast<std::chrono::milliseconds>(finished_at - started_at_).count();
    sidecar_paths_ = std::move(sidecars);
    if (final_snap.state == yacut::editor::ExportState::failed && error_.empty()) {
      error_ = std::string(yacut::core::error_message(final_snap.error.error())) + " (code " +
               std::to_string(static_cast<int>(final_snap.error.error())) + ")";
    }
    active_editor_.reset();
    running_.store(false, std::memory_order_relaxed);
    emit_status_locked();
  });

  return true;
}

}  // namespace yacut::preview_server
