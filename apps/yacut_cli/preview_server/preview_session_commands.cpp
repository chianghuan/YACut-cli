// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "preview_server/preview_session.hpp"

#include <algorithm>
#include <utility>

#include <nlohmann/json.hpp>

namespace yacut::preview_server {

namespace {

using json = nlohmann::json;

}  // namespace

void PreviewSession::on_text_message(ClientId client_id, const std::string& message) {
  const json j = json::parse(message, nullptr, /*allow_exceptions=*/false);
  if (j.is_discarded()) {
    {
      std::lock_guard<std::mutex> mlock(metadata_mutex_);
      last_error_ = "Invalid JSON command";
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
  const json parsed = json::parse(raw_notes, nullptr, /*allow_exceptions=*/false);
  j["notes"] = (!parsed.is_discarded() && parsed.is_array()) ? parsed : json::array();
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
    const json req = json::parse(body, nullptr, /*allow_exceptions=*/false);
    if (req.is_discarded()) {
      return {400, "Bad Request", "application/json",
              R"({"ok":false,"error":"Invalid JSON body"})"};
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
