// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "preview_server/preview_session.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <utility>

#include <nlohmann/json.hpp>

#include "preview_common/preview_host.hpp"
#include "yacut/sdk.hpp"

#if defined(_WIN32)
#include "yacut/platform/windows/wasapi_audio_output.hpp"
#elif defined(__APPLE__)
#include "yacut/platform/macos/coreaudio_output.hpp"
#endif

namespace yacut::preview_server {

namespace {

using json = nlohmann::json;

std::filesystem::path path_from_utf8(const std::string& utf8) {
  const std::u8string u8(utf8.begin(), utf8.end());
  return std::filesystem::path(u8);
}

std::uint8_t transport_to_code(yacut::core::TransportState st, bool scrubbing) noexcept {
  if (scrubbing) {
    return 3U;
  }
  switch (st) {
    case yacut::core::TransportState::stopped:
      return 0U;
    case yacut::core::TransportState::playing:
      return 1U;
    case yacut::core::TransportState::paused:
      return 2U;
  }
  return 0U;
}

}  // namespace

PreviewSession::PreviewSession(WsServer& ws, SessionConfig config,
                               std::function<void()> on_shutdown_request)
    : ws_(ws), config_(config), on_shutdown_request_(std::move(on_shutdown_request)) {
  surface_ = std::make_shared<WebStreamVideoSurface>(
      nullptr, config_.jpeg_quality,
      [this](const std::uint8_t* data, std::size_t size) { ws_.broadcast_binary(data, size); },
      [this]() -> std::uint8_t { return current_state_code(); });
}

PreviewSession::~PreviewSession() { shutdown(); }

std::uint8_t PreviewSession::current_state_code() const noexcept {
  return last_state_code_.load(std::memory_order_relaxed);
}

const char* PreviewSession::state_code_to_string(std::uint8_t code) noexcept {
  switch (code) {
    case 1U:
      return "playing";
    case 2U:
      return "paused";
    case 3U:
      return "scrubbing";
    case 0U:
    default:
      return "stopped";
  }
}

std::shared_ptr<yacut::hal::IAudioOutput> PreviewSession::create_platform_audio_output(
    yacut::editor::YACutEditor& editor) {
#if defined(_WIN32)
  (void)editor;
  return std::make_shared<yacut::platform::windows::DesktopAudioOutput>();
#elif defined(__APPLE__)
  (void)editor;
  return std::make_shared<yacut::platform::macos::DesktopAudioOutput>();
#else
  const auto devices = editor.backends().available(yacut::core::BackendKind::audio_device);
  for (const auto& info : devices) {
    auto created = editor.backends().create(yacut::core::BackendKind::audio_device, info.name);
    if (created && created.value()) {
      auto* wrapper = dynamic_cast<yacut::hal::AudioOutputBackend*>(created.value().get());
      if (wrapper != nullptr) {
        std::unique_ptr<yacut::hal::IAudioOutput> out = wrapper->take_output();
        if (out) {
          return std::shared_ptr<yacut::hal::IAudioOutput>(std::move(out));
        }
      }
    }
  }
  return nullptr;
#endif
}

std::unique_ptr<yacut::hal::IImageEncoder> PreviewSession::create_image_encoder(
    yacut::editor::YACutEditor& editor) {
  const auto encoders = editor.backends().available(yacut::core::BackendKind::image_encoder);
  for (const auto& info : encoders) {
    auto created = editor.backends().create(yacut::core::BackendKind::image_encoder, info.name);
    if (created && created.value()) {
      if (dynamic_cast<yacut::hal::IImageEncoder*>(created.value().get()) != nullptr) {
        return std::unique_ptr<yacut::hal::IImageEncoder>(
            static_cast<yacut::hal::IImageEncoder*>(created.value().release()));
      }
    }
  }
  return nullptr;
}

bool PreviewSession::load_draft(const std::string& draft_path, const std::string& resource_root) {
  auto set_error_and_broadcast = [&](std::string err) {
    {
      std::lock_guard<std::mutex> mlock(metadata_mutex_);
      last_error_ = std::move(err);
    }
    broadcast_state();
  };

  std::lock_guard<std::mutex> lock(engine_mutex_);

  if (draft_path.empty()) {
    set_error_and_broadcast("draft_path is empty");
    return false;
  }

  const std::filesystem::path fs_path = path_from_utf8(draft_path);
  std::error_code ec;
  if (!std::filesystem::is_regular_file(fs_path, ec) || ec) {
    set_error_and_broadcast("File not found: " + draft_path);
    return false;
  }

  std::string draft_json;
  std::string resolved_root;

  if (yacut::preview_common::has_json_suffix(fs_path)) {
    // Read into memory and close the file handle immediately (no persistent file lock on Windows).
    {
      std::ifstream ifs(fs_path, std::ios::binary);
      if (!ifs) {
        set_error_and_broadcast("Failed to open draft file: " + draft_path);
        return false;
      }
      draft_json.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
    }
    if (draft_json.empty()) {
      set_error_and_broadcast("Draft file is empty: " + draft_path);
      return false;
    }
    resolved_root =
        resource_root.empty() ? yacut::preview_common::resolve_resource_root(fs_path) : resource_root;
  } else {
    yacut::preview_common::PreviewOptions opts{};
    opts.fps = config_.fps;
    opts.prefer_gpu = config_.prefer_gpu;
    opts.input_path = fs_path;
    const auto prepared = yacut::preview_common::prepare_draft(opts);
    if (!prepared.has_value()) {
      set_error_and_broadcast("Failed to probe media file: " + draft_path);
      return false;
    }
    draft_json = prepared->draft_json;
    resolved_root = resource_root.empty() ? prepared->resource_root : resource_root;
  }

  // Cleanly detach any previous editor instance.
  if (editor_) {
    if (scrubbing_) {
      static_cast<void>(editor_->player().end_scrub());
      scrubbing_ = false;
      scrub_was_playing_ = false;
    }
    editor_->player().set_progress_callback({});
    static_cast<void>(editor_->detach_surface());
    editor_.reset();
  }
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    loaded_ = false;
  }
  suspended_ = false;
  surface_->clear_last_packet();

  auto opener = std::make_shared<yacut::preview_common::DesktopAssetOpener>();
  yacut::editor::EditorConfig editor_cfg{};
  editor_cfg.resource_root = resolved_root;
  editor_cfg.asset_opener = opener;
  editor_cfg.fps = yacut::core::RationalFps{config_.fps, 1};
  editor_cfg.prefer_gpu = config_.prefer_gpu;

  auto created = yacut::editor::YACutEditor::create(std::move(editor_cfg));
  if (!created) {
    set_error_and_broadcast("Failed to create YACutEditor");
    return false;
  }
  editor_ = std::move(created.value());
  static_cast<void>(yacut::register_default_backends(editor_->backends()));

  auto img_encoder = create_image_encoder(*editor_);
  if (!img_encoder) {
    editor_.reset();
    set_error_and_broadcast("No hal::IImageEncoder backend available");
    return false;
  }
  surface_->set_encoder(std::move(img_encoder));

  const yacut::core::Status load_st = editor_->load(draft_json);
  if (!load_st.ok()) {
    editor_.reset();
    set_error_and_broadcast(
        "Failed to load draft (error code " + std::to_string(static_cast<int>(load_st.error())) +
        ")");
    return false;
  }

  if (editor_->duration().count() <= 0) {
    editor_.reset();
    set_error_and_broadcast("Draft has no playable clips (duration is 0)");
    return false;
  }

  const std::uint32_t w = editor_->canvas_width();
  const std::uint32_t h = editor_->canvas_height();
  const std::int64_t dur = editor_->duration().count();
  const auto rfps = editor_->fps();
  const double fps = (rfps.den > 0) ? (static_cast<double>(rfps.num) / static_cast<double>(rfps.den))
                                    : static_cast<double>(config_.fps);

  const std::uint32_t max_dim = std::max(w, h);
  float scale = 1.0F;
  if (config_.max_edge > 0 && max_dim > config_.max_edge) {
    scale = static_cast<float>(config_.max_edge) / static_cast<float>(max_dim);
  }
  player_config_ = yacut::editor::PlayerConfig{};
  player_config_.preview_scale = std::clamp(scale, 0.1F, 1.0F);
  player_config_.allow_silent_audio_fallback = true;

  surface_->set_viewport_size(w, h);
  audio_output_ = create_platform_audio_output(*editor_);

  yacut::core::Status attach_st = editor_->attach_surface(surface_, audio_output_, player_config_);
  if (!attach_st.ok() && attach_st.error() == yacut::core::ErrorCode::audio_failed) {
    audio_output_.reset();
    attach_st = editor_->attach_surface(surface_, nullptr, player_config_);
  }
  if (!attach_st.ok()) {
    editor_.reset();
    set_error_and_broadcast("Failed to attach preview surface (error code " +
                            std::to_string(static_cast<int>(attach_st.error())) + ")");
    return false;
  }

  float vol = 1.0F;
  bool mut = false;
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    loaded_ = true;
    draft_path_ = draft_path;
    resource_root_ = resolved_root;
    duration_ns_ = dur;
    fps_ = fps;
    canvas_width_ = w;
    canvas_height_ = h;
    last_error_.reset();
    vol = volume_;
    mut = muted_;
  }
  hibernated_ = false;
  last_pts_ns_.store(0, std::memory_order_relaxed);
  last_state_code_.store(2U, std::memory_order_relaxed);  // paused at 0

  auto& player = editor_->player();
  static_cast<void>(player.set_volume(vol));
  static_cast<void>(player.set_mute(mut));

  player.set_progress_callback([this](const yacut::core::TransportSnapshot& snap) {
    const std::uint8_t prev = last_state_code_.load(std::memory_order_relaxed);
    const bool is_scrub = (prev == 3U);
    const std::uint8_t code = transport_to_code(snap.state, is_scrub);
    last_pts_ns_.store(snap.playhead.count(), std::memory_order_relaxed);
    if (!is_scrub) {
      last_state_code_.store(code, std::memory_order_relaxed);
    }

    const auto now = std::chrono::steady_clock::now();
    bool should_broadcast = false;
    {
      std::lock_guard<std::mutex> pb_lock(progress_broadcast_mutex_);
      const bool state_changed = (code != last_broadcast_state_code_);
      if (state_changed || (now - last_progress_broadcast_) >= std::chrono::milliseconds(100)) {
        last_progress_broadcast_ = now;
        last_broadcast_state_code_ = code;
        should_broadcast = true;
      }
    }
    if (should_broadcast) {
      // Safe: build_state_json_impl() only acquires leaf metadata_mutex_, never engine_mutex_.
      ws_.broadcast_text(build_state_json_impl());
    }
  });

  // Synchronously present the first frame at t=0.
  static_cast<void>(player.seek(std::chrono::nanoseconds::zero()));

  broadcast_state();
  broadcast_agent_status("updated");
  return true;
}

void PreviewSession::ensure_resumed_locked() {
  // No-op: we keep the player paused (audio stopped) when 0 WS clients are connected,
  // and let idle-timeout exit the process cleanly after 20s without detach/resume churn.
}

void PreviewSession::on_client_connect(ClientId client_id) {
  std::string wake_draft;
  std::string wake_root;
  {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    if (hibernated_) {
      hibernated_ = false;
      std::lock_guard<std::mutex> mlock(metadata_mutex_);
      wake_draft = draft_path_;
      wake_root = resource_root_;
    }
  }
  if (!wake_draft.empty()) {
    static_cast<void>(load_draft(wake_draft, wake_root));
  }

  std::string state_json;
  std::string notes_json;
  std::vector<std::uint8_t> cached_frame;
  {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    ensure_resumed_locked();
    state_json = build_state_json_impl();
    notes_json = build_review_notes_json_impl();
    if (surface_) {
      cached_frame = surface_->last_packet();
    }
  }
  ws_.send_text(client_id, state_json);
  ws_.send_text(client_id, notes_json);
  if (!cached_frame.empty()) {
    ws_.send_binary(client_id, cached_frame.data(), cached_frame.size());
  }
}

void PreviewSession::on_all_clients_disconnected() {
  std::lock_guard<std::mutex> lock(engine_mutex_);
  bool is_loaded = false;
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    is_loaded = loaded_;
  }
  if (!editor_ || !is_loaded || suspended_) {
    return;
  }
  auto& player = editor_->player();
  if (scrubbing_) {
    static_cast<void>(player.end_scrub());
    scrubbing_ = false;
    scrub_was_playing_ = false;
  }
  if (player.snapshot().state == yacut::core::TransportState::playing) {
    static_cast<void>(player.pause());
  }
  last_state_code_.store(2U, std::memory_order_relaxed);
}

void PreviewSession::on_text_message(ClientId client_id, const std::string& message) {
  json j;
  try {
    j = json::parse(message);
  } catch (const std::exception& e) {
    {
      std::lock_guard<std::mutex> mlock(metadata_mutex_);
      last_error_ = std::string("Invalid JSON command: ") + e.what();
    }
    ws_.send_text(client_id, build_state_json_impl());
    return;
  }

  if (!j.is_object()) {
    return;
  }

  std::string cmd;
  if (j.contains("type") && j["type"].is_string()) {
    cmd = j["type"].get<std::string>();
  } else if (j.contains("cmd") && j["cmd"].is_string()) {
    cmd = j["cmd"].get<std::string>();
  } else {
    return;
  }

  if (cmd == "load") {
    std::string draft_path;
    if (j.contains("draft_path") && j["draft_path"].is_string()) {
      draft_path = j["draft_path"].get<std::string>();
    } else if (j.contains("path") && j["path"].is_string()) {
      draft_path = j["path"].get<std::string>();
    }
    std::string res_root;
    if (j.contains("resource_root") && j["resource_root"].is_string()) {
      res_root = j["resource_root"].get<std::string>();
    }
    static_cast<void>(load_draft(draft_path, res_root));
    return;
  }

  if (cmd == "shutdown") {
    if (on_shutdown_request_) {
      on_shutdown_request_();
    }
    return;
  }

  if (cmd == "get_state") {
    ws_.send_text(client_id, build_state_json_impl());
    return;
  }

  if (cmd == "get_review_notes") {
    ws_.send_text(client_id, build_review_notes_json_impl());
    notify_agent_reading_notes();
    return;
  }

  if (cmd == "set_review_notes") {
    if (j.contains("notes") && j["notes"].is_array()) {
      {
        std::lock_guard<std::mutex> mlock(metadata_mutex_);
        review_notes_json_ = j["notes"].dump();
      }
      broadcast_review_notes();
    }
    return;
  }

  if (cmd == "clear_review_notes") {
    {
      std::lock_guard<std::mutex> mlock(metadata_mutex_);
      review_notes_json_ = "[]";
    }
    broadcast_review_notes();
    return;
  }

  std::lock_guard<std::mutex> lock(engine_mutex_);

  if (cmd == "set_volume") {
    if (j.contains("volume") && j["volume"].is_number()) {
      const float vol = std::clamp(j["volume"].get<float>(), 0.0F, 2.0F);
      bool is_loaded = false;
      {
        std::lock_guard<std::mutex> mlock(metadata_mutex_);
        volume_ = vol;
        is_loaded = loaded_;
      }
      if (editor_ && is_loaded && !suspended_) {
        static_cast<void>(editor_->player().set_volume(vol));
      }
      broadcast_state();
    }
    return;
  }

  if (cmd == "set_mute") {
    if (j.contains("muted") && j["muted"].is_boolean()) {
      const bool mut = j["muted"].get<bool>();
      bool is_loaded = false;
      {
        std::lock_guard<std::mutex> mlock(metadata_mutex_);
        muted_ = mut;
        is_loaded = loaded_;
      }
      if (editor_ && is_loaded && !suspended_) {
        static_cast<void>(editor_->player().set_mute(mut));
      }
      broadcast_state();
    }
    return;
  }

  bool is_loaded = false;
  std::int64_t dur = 0;
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    is_loaded = loaded_;
    dur = duration_ns_;
  }
  if (!editor_ || !is_loaded) {
    {
      std::lock_guard<std::mutex> mlock(metadata_mutex_);
      last_error_ = "No draft loaded";
    }
    ws_.send_text(client_id, build_state_json_impl());
    return;
  }

  ensure_resumed_locked();
  auto& player = editor_->player();
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    last_error_.reset();
  }

  if (cmd == "play") {
    if (scrubbing_) {
      static_cast<void>(player.end_scrub());
      scrubbing_ = false;
      scrub_was_playing_ = false;
    }
    const auto snap = player.snapshot();
    if (dur > 0 && snap.playhead.count() >= dur) {
      static_cast<void>(player.seek(std::chrono::nanoseconds::zero()));
      last_pts_ns_.store(0, std::memory_order_relaxed);
    }
    const yacut::core::Status st = player.play();
    if (!st.ok()) {
      std::lock_guard<std::mutex> mlock(metadata_mutex_);
      last_error_ = "play failed (error code " + std::to_string(static_cast<int>(st.error())) + ")";
    } else {
      last_state_code_.store(1U, std::memory_order_relaxed);
    }
    broadcast_state();
    return;
  }

  if (cmd == "pause") {
    if (scrubbing_) {
      static_cast<void>(player.end_scrub());
      scrubbing_ = false;
      scrub_was_playing_ = false;
    }
    static_cast<void>(player.pause());
    last_pts_ns_.store(player.snapshot().playhead.count(), std::memory_order_relaxed);
    last_state_code_.store(2U, std::memory_order_relaxed);
    broadcast_state();
    return;
  }

  if (cmd == "seek") {
    if (j.contains("pts_ns") && j["pts_ns"].is_number()) {
      const std::int64_t raw_ns = j["pts_ns"].get<std::int64_t>();
      const std::int64_t clamped = std::clamp<std::int64_t>(raw_ns, 0, dur);
      static_cast<void>(player.seek(std::chrono::nanoseconds{clamped}));
      last_pts_ns_.store(clamped, std::memory_order_relaxed);
      const auto snap = player.snapshot();
      last_state_code_.store(transport_to_code(snap.state, scrubbing_), std::memory_order_relaxed);
      broadcast_state();
    }
    return;
  }

  if (cmd == "scrub_begin") {
    if (!scrubbing_) {
      scrub_was_playing_ = (player.snapshot().state == yacut::core::TransportState::playing);
      scrubbing_ = true;
      last_state_code_.store(3U, std::memory_order_relaxed);
      static_cast<void>(player.begin_scrub());
      broadcast_state();
    }
    return;
  }

  if (cmd == "scrub_to") {
    if (j.contains("pts_ns") && j["pts_ns"].is_number()) {
      const std::int64_t raw_ns = j["pts_ns"].get<std::int64_t>();
      const std::int64_t clamped = std::clamp<std::int64_t>(raw_ns, 0, dur);
      if (!scrubbing_) {
        scrub_was_playing_ = (player.snapshot().state == yacut::core::TransportState::playing);
        scrubbing_ = true;
        static_cast<void>(player.begin_scrub());
      }
      last_state_code_.store(3U, std::memory_order_relaxed);
      last_pts_ns_.store(clamped, std::memory_order_relaxed);
      static_cast<void>(player.scrub_to(std::chrono::nanoseconds{clamped}));
    }
    return;
  }

  if (cmd == "scrub_end") {
    std::optional<std::chrono::nanoseconds> final_pos;
    if (j.contains("pts_ns") && j["pts_ns"].is_number()) {
      const std::int64_t raw_ns = j["pts_ns"].get<std::int64_t>();
      const std::int64_t clamped = std::clamp<std::int64_t>(raw_ns, 0, dur);
      final_pos = std::chrono::nanoseconds{clamped};
      last_pts_ns_.store(clamped, std::memory_order_relaxed);
    }
    if (scrubbing_) {
      scrubbing_ = false;
      static_cast<void>(player.end_scrub(final_pos));
      const bool resume = std::exchange(scrub_was_playing_, false);
      if (resume) {
        static_cast<void>(player.play());
        last_state_code_.store(1U, std::memory_order_relaxed);
      } else {
        last_state_code_.store(2U, std::memory_order_relaxed);
      }
      broadcast_state();
    } else if (final_pos.has_value()) {
      static_cast<void>(player.seek(*final_pos));
      broadcast_state();
    }
    return;
  }
}

void PreviewSession::hibernate() {
  std::lock_guard<std::mutex> lock(engine_mutex_);
  if (ws_.client_count() > 0 || !editor_) {
    return;
  }
  if (scrubbing_) {
    static_cast<void>(editor_->player().end_scrub());
    scrubbing_ = false;
    scrub_was_playing_ = false;
  }
  editor_->player().set_progress_callback({});
  static_cast<void>(editor_->detach_surface());
  editor_.reset();
  if (surface_) {
    surface_->clear_last_packet();
    surface_->set_encoder(nullptr);
  }
  audio_output_.reset();
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    loaded_ = false;
  }
  last_state_code_.store(0U, std::memory_order_relaxed);
  suspended_ = false;
  hibernated_ = true;
}

void PreviewSession::shutdown() {
  std::lock_guard<std::mutex> lock(engine_mutex_);
  if (editor_) {
    if (scrubbing_) {
      static_cast<void>(editor_->player().end_scrub());
      scrubbing_ = false;
      scrub_was_playing_ = false;
    }
    editor_->player().set_progress_callback({});
    static_cast<void>(editor_->detach_surface());
    editor_.reset();
  }
  if (surface_) {
    surface_->stop();
  }
  audio_output_.reset();
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    loaded_ = false;
  }
  suspended_ = false;
  hibernated_ = false;
}

std::string PreviewSession::build_state_json() const { return build_state_json_impl(); }

std::string PreviewSession::build_state_json_impl() const {
  json j;
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    j["type"] = "state";
    j["loaded"] = loaded_;
    j["draft_path"] = draft_path_;
    j["resource_root"] = resource_root_;
    j["duration_ns"] = duration_ns_;
    j["fps"] = fps_;
    j["width"] = canvas_width_;
    j["height"] = canvas_height_;
    j["volume"] = volume_;
    j["muted"] = muted_;
    if (last_error_.has_value()) {
      j["error"] = *last_error_;
    } else {
      j["error"] = nullptr;
    }
  }
  j["state"] = state_code_to_string(current_state_code());
  j["pts_ns"] = last_pts_ns_.load(std::memory_order_relaxed);
  return j.dump();
}

void PreviewSession::broadcast_state() { ws_.broadcast_text(build_state_json_impl()); }

std::string PreviewSession::build_review_notes_json_impl() const {
  json j;
  std::string raw_notes;
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    j["type"] = "review_notes";
    j["draft_path"] = draft_path_;
    j["resource_root"] = resource_root_;
    raw_notes = review_notes_json_;
  }
  try {
    j["notes"] = json::parse(raw_notes);
  } catch (...) {
    j["notes"] = json::array();
  }
  return j.dump();
}

void PreviewSession::broadcast_review_notes() {
  ws_.broadcast_text(build_review_notes_json_impl());
}

void PreviewSession::broadcast_agent_status(std::string_view status, std::size_t note_count) {
  json j;
  j["type"] = "agent_status";
  j["status"] = status;
  if (note_count > 0) {
    j["note_count"] = note_count;
  }
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    j["draft_path"] = draft_path_;
  }
  ws_.broadcast_text(j.dump());
}

void PreviewSession::notify_agent_reading_notes() {
  std::string raw_notes;
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    raw_notes = review_notes_json_;
  }
  const json parsed = json::parse(raw_notes, nullptr, /*allow_exceptions=*/false);
  if (!parsed.is_discarded() && parsed.is_array() && !parsed.empty()) {
    broadcast_agent_status("editing", parsed.size());
  }
}

HttpResponse PreviewSession::handle_http_api(std::string_view method, std::string_view path,
                                             std::string_view /*query*/, std::string_view body) {
  if (method == "GET" && path == "/api/state") {
    return {200, "OK", "application/json", build_state_json_impl()};
  }

  if (method == "GET" && path == "/api/review-notes") {
    const std::string payload = build_review_notes_json_impl();
    notify_agent_reading_notes();
    return {200, "OK", "application/json", payload};
  }

  if (method == "POST" && path == "/api/clear-notes") {
    {
      std::lock_guard<std::mutex> mlock(metadata_mutex_);
      review_notes_json_ = "[]";
    }
    broadcast_review_notes();
    return {200, "OK", "application/json", R"({"ok":true,"notes":[]})"};
  }

  if (method == "POST" && path == "/api/load") {
    json req;
    try {
      req = json::parse(body);
    } catch (const std::exception& e) {
      json err;
      err["ok"] = false;
      err["error"] = std::string("Invalid JSON body: ") + e.what();
      return {400, "Bad Request", "application/json", err.dump()};
    }
    if (!req.is_object()) {
      return {400, "Bad Request", "application/json",
              R"({"ok":false,"error":"JSON body must be an object"})"};
    }
    std::string draft_path;
    if (req.contains("draft_path") && req["draft_path"].is_string()) {
      draft_path = req["draft_path"].get<std::string>();
    } else if (req.contains("path") && req["path"].is_string()) {
      draft_path = req["path"].get<std::string>();
    }
    std::string res_root;
    if (req.contains("resource_root") && req["resource_root"].is_string()) {
      res_root = req["resource_root"].get<std::string>();
    }
    const bool ok = load_draft(draft_path, res_root);
    return {ok ? 200 : 400, ok ? "OK" : "Bad Request", "application/json", build_state_json_impl()};
  }

  if (method == "POST" && path == "/api/shutdown") {
    if (on_shutdown_request_) {
      on_shutdown_request_();
    }
    return {200, "OK", "application/json", R"({"ok":true})"};
  }

  return {404, "Not Found", "application/json", R"({"ok":false,"error":"Unknown API endpoint"})"};
}

}  // namespace yacut::preview_server
