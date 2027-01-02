// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "preview_server/preview_session.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

#include <nlohmann/json.hpp>

#include "preview_server/platform_process.hpp"
#include "preview_server/ws_protocol.hpp"

namespace yacut::preview_server {
namespace {
using json = nlohmann::json;
}  // namespace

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

void PreviewSession::broadcast_timeline() {
  if (thumbnails_) {
    ws_.broadcast_text(thumbnails_->timeline_json());
  }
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
                                             std::string_view query, std::string_view body) {
  if (method == "GET" && path == "/api/state") {
    return {200, "OK", "application/json", build_state_json_impl()};
  }

  if (method == "GET" && path == "/api/timeline") {
    return {200, "OK", "application/json",
            thumbnails_ ? thumbnails_->timeline_json()
                        : R"({"type":"timeline","duration_ms":0,"fps":30.0,"tracks":[]})"};
  }

  if (method == "GET" && path == "/api/thumb") {
    const auto parse_i64 = [](const std::string& s, std::int64_t fallback) noexcept -> std::int64_t {
      std::int64_t val = fallback;
      if (!s.empty()) {
        std::from_chars(s.data(), s.data() + s.size(), val);
      }
      return val;
    };
    const std::string asset = extract_query_param(query, "asset");
    const std::int64_t t_ms = parse_i64(extract_query_param(query, "t_ms"), 0);
    const std::int64_t h_raw = parse_i64(extract_query_param(query, "h"), 90);
    const std::uint32_t height = static_cast<std::uint32_t>(std::clamp<std::int64_t>(h_raw, 48, 180));
    const std::int64_t tol_ms = parse_i64(extract_query_param(query, "tol_ms"), -1);
    if (!thumbnails_) {
      return {503, "Service Unavailable", "application/json",
              R"({"ok":false,"error":"ThumbnailService unavailable"})"};
    }
    const auto jpeg = thumbnails_->get_thumbnail_jpeg(asset, t_ms, height, tol_ms);
    if (!jpeg.has_value() || jpeg->empty()) {
      return {404, "Not Found", "application/json",
              R"({"ok":false,"error":"Thumbnail not available"})"};
    }
    std::string bin(reinterpret_cast<const char*>(jpeg->data()), jpeg->size());
    return {200, "OK", "image/jpeg", std::move(bin)};
  }

  if (method == "GET" && path == "/api/waveform") {
    const auto parse_i64 = [](const std::string& s, std::int64_t fallback) noexcept -> std::int64_t {
      std::int64_t val = fallback;
      if (!s.empty()) {
        std::from_chars(s.data(), s.data() + s.size(), val);
      }
      return val;
    };
    const std::string asset = extract_query_param(query, "asset");
    const std::int64_t bins_raw = parse_i64(extract_query_param(query, "bins"), 512);
    const std::uint32_t bins =
        static_cast<std::uint32_t>(std::clamp<std::int64_t>(bins_raw, 32, 4096));
    if (!thumbnails_) {
      return {503, "Service Unavailable", "application/json",
              R"({"ok":false,"error":"ThumbnailService unavailable"})"};
    }
    const auto wf = thumbnails_->get_waveform(asset, bins);
    if (!wf.has_value() || wf->peaks.empty()) {
      return {404, "Not Found", "application/json",
              R"({"ok":false,"error":"Waveform not available"})"};
    }
    json resp;
    resp["asset"] = asset;
    resp["duration_ms"] = wf->duration_ms;
    resp["bins"] = static_cast<std::uint32_t>(wf->peaks.size());
    json peaks = json::array();
    for (const float p : wf->peaks) {
      peaks.push_back(std::round(static_cast<double>(p) * 10000.0) / 10000.0);
    }
    resp["peaks"] = std::move(peaks);
    return {200, "OK", "application/json", resp.dump()};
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
    std::string note;
    if (req.contains("note") && req["note"].is_string()) {
      note = req["note"].get<std::string>();
    }
    const bool ok = load_draft(draft_path, res_root, note);
    return {ok ? 200 : 400, ok ? "OK" : "Bad Request", "application/json", build_state_json_impl()};
  }

  if (auto hist_resp = handle_history_http_api(method, path, query, body); hist_resp.has_value()) {
    return std::move(*hist_resp);
  }

  if (method == "POST" && path == "/api/browse-save-path") {
    const json req = json::parse(body, nullptr, /*allow_exceptions=*/false);
    std::string def_path;
    std::string def_ext = "mp4";
    if (!req.is_discarded() && req.is_object()) {
      if (req.contains("default_path") && req["default_path"].is_string()) {
        def_path = req["default_path"].get<std::string>();
      }
      if (req.contains("format") && req["format"].is_string() && !req["format"].get<std::string>().empty()) {
        def_ext = req["format"].get<std::string>();
      }
    }
    if (def_path.empty()) {
      std::lock_guard<std::mutex> mlock(metadata_mutex_);
      if (!draft_path_.empty()) {
        const auto p = path_from_utf8(draft_path_);
        const auto dir = p.has_parent_path() ? p.parent_path() : std::filesystem::current_path();
        const std::string stem = path_to_utf8(p.stem());
        def_path = path_to_utf8(dir / path_from_utf8((stem.empty() ? "export" : stem + "_export") + "." + def_ext));
      }
    }
    const auto chosen = show_save_file_dialog(def_path, def_ext);
    json resp;
    resp["ok"] = true;
    resp["cancelled"] = !chosen.has_value();
    resp["path"] = chosen.value_or("");
    return {200, "OK", "application/json", resp.dump()};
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
