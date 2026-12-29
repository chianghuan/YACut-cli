// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "yacut/editor/editor.hpp"

namespace yacut::preview_server {

struct ExportRequest {
  std::string preset = "youtube_1080p_sdr";
  std::string output_path;
  std::string resolution;     // "", "match_canvas", "480p", "720p", "1080p", "1440p", "2160p"
  std::uint32_t fps = 0;      // 0 = preset/draft default
  std::string codec;          // "", "h264", "hevc", "av1", "vp9", "prores"
  std::string quality;        // "", "low", "standard", "high", "ultra"
  std::string format;            // "", "mp4", "mov", "mkv", "webm", "m4a", "wav"
  std::string subtitle_mode;     // "", "burn_in", "soft_mux", "none"
  std::string subtitle_sidecar;  // "", "none", "srt", "vtt", "ass"
};

// Runs offline export asynchronously on a cloned YACutEditor so live preview playback
// is never blocked. Broadcasts throttled `export_status` JSON updates via callback.
class ExportRunner {
 public:
  using StatusCallback = std::function<void(const std::string& json_payload)>;

  explicit ExportRunner(StatusCallback on_status);
  ~ExportRunner();

  ExportRunner(const ExportRunner&) = delete;
  ExportRunner& operator=(const ExportRunner&) = delete;

  // Starts an export job using a pre-cloned YACutEditor (in EditorTarget::none state).
  // Returns false and sets `error_out` if an export is already running or options are invalid.
  bool start(std::unique_ptr<yacut::editor::YACutEditor> cloned_editor,
             const std::string& draft_path, const ExportRequest& req, std::string& error_out);

  void cancel();
  void shutdown();
  bool running() const noexcept;
  std::string status_json() const;
  static std::string capabilities_json();

 private:
  void emit_status_locked();
  void join_worker();

  StatusCallback on_status_;
  mutable std::mutex mutex_;
  std::thread worker_;
  std::atomic<bool> running_{false};
  std::shared_ptr<yacut::editor::YACutEditor> active_editor_;

  std::string state_ = "idle";
  double progress_ = 0.0;
  std::uint64_t committed_frames_ = 0;
  std::uint64_t total_frames_ = 0;
  std::uint64_t bytes_written_ = 0;
  std::int64_t elapsed_ms_ = 0;
  std::chrono::steady_clock::time_point started_at_{};
  std::string output_path_;
  std::vector<std::string> sidecar_paths_;
  std::string preset_;
  std::string error_;
};

}  // namespace yacut::preview_server
