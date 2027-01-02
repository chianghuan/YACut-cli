// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "preview_server/preview_session.hpp"

#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "preview_server/ws_protocol.hpp"
#include "yacut/draft/draft_history.hpp"

namespace yacut::preview_server {
namespace {

using json = nlohmann::json;

json serialize_history_list(const std::string& draft_path,
                            const yacut::draft::HistoryListResult& lr) {
  json entries = json::array();
  for (const auto& e : lr.entries) {
    entries.push_back({
        {"rev", e.rev},
        {"file", e.file},
        {"ts", e.ts},
        {"sha256", e.sha256},
        {"trigger", e.trigger},
        {"change_level", e.change_level},
        {"note", e.note},
        {"asset_count", e.assets.size()},
    });
  }
  return {
      {"type", "history_list"},
      {"ok", true},
      {"draft_path", draft_path},
      {"cursor", lr.cursor},
      {"max_entries", lr.max_entries},
      {"can_undo", lr.can_undo},
      {"can_redo", lr.can_redo},
      {"entries", std::move(entries)},
  };
}

json serialize_restore_payload(std::string_view type_name, const std::string& draft_path,
                               const yacut::draft::HistoryRestoreResult& res) {
  json warnings = json::array();
  for (const auto& rel : res.drifted_assets) {
    warnings.push_back("External asset changed or missing since snapshot: " + rel);
  }
  return {
      {"type", type_name},
      {"ok", true},
      {"draft_path", draft_path},
      {"from_rev", res.from_rev},
      {"to_rev", res.to_rev},
      {"note", res.note},
      {"auto_saved_external", res.auto_saved_external},
      {"drifted_assets", res.drifted_assets},
      {"warnings", std::move(warnings)},
  };
}

std::size_t parse_positive_size(const std::string& s, std::size_t fallback) noexcept {
  std::size_t v = fallback;
  if (!s.empty()) {
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || ptr != s.data() + s.size() || v == 0U) {
      return fallback;
    }
  }
  return v;
}

}  // namespace

void PreviewSession::record_draft_history_snapshot(const std::string& draft_path,
                                                   const std::string& resource_root,
                                                   std::string_view trigger,
                                                   std::string_view note) {
  if (draft_path.size() < 5U) {
    return;
  }
  const std::string_view tail(draft_path.data() + draft_path.size() - 5U, 5U);
  const auto eq_ci = [](char a, char b) {
    return (a >= 'A' && a <= 'Z' ? static_cast<char>(a - 'A' + 'a') : a) == b;
  };
  if (!(tail[0] == '.' && eq_ci(tail[1], 'j') && eq_ci(tail[2], 's') &&
        eq_ci(tail[3], 'o') && eq_ci(tail[4], 'n'))) {
    return;
  }
  static_cast<void>(
      yacut::draft::DraftHistoryStore::record_snapshot(draft_path, resource_root, trigger, note));
}

bool PreviewSession::handle_history_ws_command(ClientId client_id, std::string_view cmd,
                                               const std::string& raw_json) {
  if (cmd != "history_list" && cmd != "history_undo" && cmd != "history_redo" &&
      cmd != "history_restore") {
    return false;
  }
  std::string draft_path;
  std::string res_root;
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    draft_path = draft_path_;
    res_root = resource_root_;
  }
  if (draft_path.empty()) {
    ws_.send_text(client_id,
                  json({{"type", cmd}, {"ok", false}, {"error", "No draft loaded"}}).dump());
    return true;
  }
  const json j = json::parse(raw_json, nullptr, /*allow_exceptions=*/false);

  if (cmd == "history_list") {
    std::size_t limit = yacut::draft::DraftHistoryStore::kDefaultMaxEntries;
    if (!j.is_discarded() && j.contains("limit") && j["limit"].is_number_unsigned()) {
      limit = j["limit"].get<std::size_t>();
    }
    const auto lr = yacut::draft::DraftHistoryStore::list(draft_path, limit);
    if (!lr) {
      ws_.send_text(client_id,
                    json({{"type", "history_list"},
                          {"ok", false},
                          {"error", std::string(yacut::core::error_message(lr.error()))}})
                        .dump());
      return true;
    }
    ws_.send_text(client_id, serialize_history_list(draft_path, lr.value()).dump());
    return true;
  }

  yacut::core::Expected<yacut::draft::HistoryRestoreResult> res =
      yacut::core::ErrorCode::invalid_argument;
  if (cmd == "history_undo") {
    std::size_t steps = 1U;
    if (!j.is_discarded() && j.contains("steps") && j["steps"].is_number_unsigned()) {
      steps = j["steps"].get<std::size_t>();
    }
    res = yacut::draft::DraftHistoryStore::undo(draft_path, res_root, steps);
  } else if (cmd == "history_redo") {
    std::size_t steps = 1U;
    if (!j.is_discarded() && j.contains("steps") && j["steps"].is_number_unsigned()) {
      steps = j["steps"].get<std::size_t>();
    }
    res = yacut::draft::DraftHistoryStore::redo(draft_path, res_root, steps);
  } else if (cmd == "history_restore") {
    if (!j.is_discarded() && j.contains("rev") && j["rev"].is_number_unsigned()) {
      res = yacut::draft::DraftHistoryStore::restore(draft_path, res_root,
                                                     j["rev"].get<std::uint64_t>());
    }
  }

  if (!res) {
    ws_.send_text(client_id,
                  json({{"type", cmd},
                        {"ok", false},
                        {"error", std::string(yacut::core::error_message(res.error()))}})
                      .dump());
    return true;
  }

  static_cast<void>(reload_current_draft());
  ws_.broadcast_text(serialize_restore_payload(cmd, draft_path, res.value()).dump());
  if (const auto lr = yacut::draft::DraftHistoryStore::list(draft_path); lr) {
    ws_.broadcast_text(serialize_history_list(draft_path, lr.value()).dump());
  }
  return true;
}

std::optional<HttpResponse> PreviewSession::handle_history_http_api(std::string_view method,
                                                                    std::string_view path,
                                                                    std::string_view query,
                                                                    std::string_view body) {
  if (!((method == "GET" && path == "/api/history") ||
        (method == "POST" && (path == "/api/undo" || path == "/api/redo" || path == "/api/restore")))) {
    return std::nullopt;
  }

  std::string draft_path;
  std::string res_root;
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    draft_path = draft_path_;
    res_root = resource_root_;
  }
  if (draft_path.empty()) {
    return HttpResponse{400, "Bad Request", "application/json",
                        R"({"ok":false,"error":"No draft loaded"})"};
  }

  if (method == "GET" && path == "/api/history") {
    const std::size_t limit = parse_positive_size(
        extract_query_param(query, "limit"), yacut::draft::DraftHistoryStore::kDefaultMaxEntries);
    const auto lr = yacut::draft::DraftHistoryStore::list(draft_path, limit);
    if (!lr) {
      return HttpResponse{500, "Internal Server Error", "application/json",
                          json({{"ok", false},
                                {"error", std::string(yacut::core::error_message(lr.error()))}})
                              .dump()};
    }
    return HttpResponse{200, "OK", "application/json",
                        serialize_history_list(draft_path, lr.value()).dump()};
  }

  const json req = json::parse(body, nullptr, /*allow_exceptions=*/false);
  yacut::core::Expected<yacut::draft::HistoryRestoreResult> res =
      yacut::core::ErrorCode::invalid_argument;
  std::string_view type_name = "history_restore";

  if (path == "/api/undo") {
    type_name = "history_undo";
    std::size_t steps = 1U;
    if (!req.is_discarded() && req.is_object() && req.contains("steps") &&
        req["steps"].is_number_unsigned()) {
      steps = req["steps"].get<std::size_t>();
    }
    res = yacut::draft::DraftHistoryStore::undo(draft_path, res_root, steps);
  } else if (path == "/api/redo") {
    type_name = "history_redo";
    std::size_t steps = 1U;
    if (!req.is_discarded() && req.is_object() && req.contains("steps") &&
        req["steps"].is_number_unsigned()) {
      steps = req["steps"].get<std::size_t>();
    }
    res = yacut::draft::DraftHistoryStore::redo(draft_path, res_root, steps);
  } else if (path == "/api/restore") {
    if (!req.is_discarded() && req.is_object() && req.contains("rev") &&
        req["rev"].is_number_unsigned()) {
      res = yacut::draft::DraftHistoryStore::restore(draft_path, res_root,
                                                     req["rev"].get<std::uint64_t>());
    }
  }

  if (!res) {
    return HttpResponse{400, "Bad Request", "application/json",
                        json({{"ok", false},
                              {"error", std::string(yacut::core::error_message(res.error()))}})
                            .dump()};
  }

  static_cast<void>(reload_current_draft());
  const std::string payload = serialize_restore_payload(type_name, draft_path, res.value()).dump();
  ws_.broadcast_text(payload);
  if (const auto lr = yacut::draft::DraftHistoryStore::list(draft_path); lr) {
    ws_.broadcast_text(serialize_history_list(draft_path, lr.value()).dump());
  }
  return HttpResponse{200, "OK", "application/json", payload};
}

}  // namespace yacut::preview_server
