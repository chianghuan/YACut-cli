// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include "preview_server/export_runner.hpp"
#include "preview_server/thumbnail_service.hpp"
#include "preview_server/web_video_surface.hpp"
#include "preview_server/ws_server.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/hal/audio_output.hpp"

namespace yacut::preview_server {

struct SessionConfig {
  std::uint32_t fps = 30;
  std::uint32_t max_edge = 1280;
  int jpeg_quality = 80;
  bool prefer_gpu = true;
};

// Owns the YACutEditor, WebStreamVideoSurface, and platform IAudioOutput.
// Serializes all engine operations under `engine_mutex_` (YACutEditor is thread-compatible).
class PreviewSession {
 public:
  PreviewSession(WsServer& ws, SessionConfig config, std::function<void()> on_shutdown_request);
  ~PreviewSession();

  PreviewSession(const PreviewSession&) = delete;
  PreviewSession& operator=(const PreviewSession&) = delete;

  // Load a draft.json or single media file into the engine.
  bool load_draft(const std::string& draft_path, const std::string& resource_root = {},
                  const std::string& note = {});

  // Non-destructive reload of the current JSON draft preserving playhead and play/pause state.
  // On parse or load error, keeps the existing loaded editor/frame intact and broadcasts reload_error.
  bool reload_current_draft();

  // Poll the loaded JSON draft file for mtime/size changes (debounced ~250ms) and hot-reload.
  void poll_watch();

  // WebSocket event handlers.
  void on_client_connect(ClientId client_id);
  void on_all_clients_disconnected();
  void on_text_message(ClientId client_id, const std::string& message);

  // Local HTTP control API handler (/api/state, /api/load, /api/review-notes, /api/clear-notes,
  // /api/shutdown).
  HttpResponse handle_http_api(std::string_view method, std::string_view path,
                               std::string_view query, std::string_view body);

  // Cleanly tear down editor, surface, and audio output.
  void shutdown();

  // Release heavy engine/GPU/audio resources while keeping draft_path & review notes
  // so the next WS client reconnect automatically reloads the draft.
  void hibernate();

  // Returns current state JSON string.
  std::string build_state_json() const;

 private:
  std::uint8_t current_state_code() const noexcept;
  static const char* state_code_to_string(std::uint8_t code) noexcept;
  static std::uint8_t transport_to_code(yacut::core::TransportState st, bool scrubbing) noexcept;
  std::shared_ptr<yacut::hal::IAudioOutput> create_platform_audio_output(
      yacut::editor::YACutEditor& editor);
  std::unique_ptr<yacut::hal::IImageEncoder> create_image_encoder(
      yacut::editor::YACutEditor& editor);

  void broadcast_state();
  std::string build_state_json_impl() const;
  std::string build_review_notes_json_impl() const;
  void broadcast_review_notes();
  void broadcast_timeline();
  void broadcast_agent_status(std::string_view status, std::size_t note_count = 0);
  void notify_agent_reading_notes();
  void detach_editor_locked();
  void install_progress_callback_locked();
  void apply_preview_settings(std::optional<std::uint32_t> max_edge,
                              std::optional<std::uint32_t> fps);
  bool set_canvas_aspect(std::uint32_t width, std::uint32_t height, std::string& error_out);
  void record_draft_file_stamp(const std::filesystem::path& fs_path);
  void broadcast_reload_error(std::string_view error);
  bool handle_workspace_ws_command(ClientId client_id, std::string_view cmd,
                                   const std::string& raw_json);
  void record_draft_history_snapshot(const std::string& draft_path,
                                     const std::string& resource_root, std::string_view trigger,
                                     std::string_view note);
  bool handle_history_ws_command(ClientId client_id, std::string_view cmd,
                                 const std::string& raw_json);
  std::optional<HttpResponse> handle_history_http_api(std::string_view method,
                                                      std::string_view path,
                                                      std::string_view query,
                                                      std::string_view body);

  WsServer& ws_;
  SessionConfig config_;
  std::function<void()> on_shutdown_request_;

  mutable std::mutex engine_mutex_;
  std::unique_ptr<yacut::editor::YACutEditor> editor_;
  std::shared_ptr<WebStreamVideoSurface> surface_;
  std::shared_ptr<yacut::hal::IAudioOutput> audio_output_;
  std::unique_ptr<ThumbnailService> thumbnails_;
  std::unique_ptr<ExportRunner> exporter_;
  yacut::editor::PlayerConfig player_config_{};

  bool suspended_ = false;
  bool hibernated_ = false;
  bool scrubbing_ = false;
  bool scrub_was_playing_ = false;

  // Leaf lock protecting lightweight state fields read by build_state_json() and ProgressCallback.
  // Never held while calling into YACutEditor / YACutPlayer or WsServer.
  mutable std::mutex metadata_mutex_;
  bool loaded_ = false;
  std::string draft_path_;
  std::string resource_root_;
  std::int64_t duration_ns_ = 0;
  double fps_ = 30.0;
  std::uint32_t canvas_width_ = 0;
  std::uint32_t canvas_height_ = 0;
  std::uint32_t preview_max_edge_ = 1280;
  std::uint32_t preview_width_ = 0;
  std::uint32_t preview_height_ = 0;
  std::uint32_t preview_fps_ = 30;
  float volume_ = 1.0F;
  bool muted_ = false;
  double speed_ = 1.0;
  std::optional<std::string> last_error_;
  std::string review_notes_json_ = "[]";

  // Atomics readable lock-free from encoder thread and progress callback.
  std::atomic<std::int64_t> last_pts_ns_{0};
  std::atomic<std::uint8_t> last_state_code_{0};  // 0=stopped, 1=playing, 2=paused, 3=scrubbing

  // Throttle progress state broadcasts to avoid flooding WS text channel.
  mutable std::mutex progress_broadcast_mutex_;
  std::chrono::steady_clock::time_point last_progress_broadcast_{};
  std::uint8_t last_broadcast_state_code_ = 255;

  // File watcher state for --watch hot reload (debounced ~250ms).
  mutable std::mutex watch_mutex_;
  bool watch_has_stamp_ = false;
  std::filesystem::file_time_type watch_loaded_mtime_{};
  std::uintmax_t watch_loaded_size_ = 0;
  bool watch_pending_ = false;
  std::filesystem::file_time_type watch_pending_mtime_{};
  std::uintmax_t watch_pending_size_ = 0;
  std::chrono::steady_clock::time_point watch_pending_since_{};
};

}  // namespace yacut::preview_server
