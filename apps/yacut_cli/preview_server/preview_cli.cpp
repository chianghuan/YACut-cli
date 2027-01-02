// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "preview_server/preview_cli.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "preview_server/local_http_client.hpp"
#include "preview_server/platform_process.hpp"
#include "preview_server/preview_session_store.hpp"

namespace yacut::preview_server {

namespace {

using json = nlohmann::json;
namespace fs = std::filesystem;

void print_usage() {
  std::cerr << "Usage: yacut preview <subcommand> [options]\n"
            << "Subcommands:\n"
            << "  open [<draft.json|media>] [--resource-root <dir>] [--static-html <path>]\n"
            << "                            [--port <N>] [--idle-timeout-sec <N>] [--open-browser]\n"
            << "                            [--watch|--no-watch] [--cpu] [--json]\n"
            << "  notes [--json]          Fetch canvas review notes from running Review Deck\n"
            << "  clear-notes [--json]    Clear resolved review notes from running Review Deck\n"
            << "  status [--json]         Show current Review Deck server status\n"
            << "  stop [--json]           Stop the background Review Deck server\n";
}

int print_error(const std::string& message, int exit_code) {
  json err;
  err["ok"] = false;
  err["error"] = message;
  std::cout << err.dump() << "\n";
  return exit_code;
}

std::string build_preview_url(const StoredPreviewSession& s) {
  return "http://127.0.0.1:" + std::to_string(s.port) + "/?token=" + s.token;
}

std::string build_ws_url(const StoredPreviewSession& s) {
  return "ws://127.0.0.1:" + std::to_string(s.port) + "/ws?token=" + s.token;
}

void print_open_result(const StoredPreviewSession& s, bool reused, const std::string& draft_path,
                       const std::string& resource_root, const std::string& static_html,
                       const json& state) {
  json out;
  out["ok"] = true;
  out["reused"] = reused;
  out["preview_url"] = build_preview_url(s);
  out["ws_url"] = build_ws_url(s);
  out["port"] = s.port;
  out["token"] = s.token;
  out["pid"] = s.pid;
  out["draft_path"] = draft_path;
  out["resource_root"] = resource_root;
  if (!static_html.empty()) {
    out["static_html"] = static_html;
  }
  if (!state.is_null()) {
    out["state"] = state;
  }
  std::cout << out.dump() << "\n";
}

struct OpenOptions {
  std::string draft_path;
  std::string resource_root;
  std::string note;
  std::string static_html;
  std::uint16_t port = 0;
  std::uint32_t hibernate_sec = 20;
  std::uint32_t idle_timeout_sec = 3600;
  bool open_browser = false;
  bool prefer_gpu = true;
  bool watch = true;
  bool show_help = false;
};

bool parse_open_args(const std::vector<std::string>& args, OpenOptions& opts) {
  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string_view a = args[i];
    if (a == "-h" || a == "--help") {
      opts.show_help = true;
      return true;
    }
    if (a == "--json") {
      continue;
    }
    if (a == "--open-browser" || a == "--browser") {
      opts.open_browser = true;
      continue;
    }
    if (a == "--watch") {
      opts.watch = true;
      continue;
    }
    if (a == "--no-watch") {
      opts.watch = false;
      continue;
    }
    if (a == "--cpu") {
      opts.prefer_gpu = false;
      continue;
    }
    if ((a == "--draft" || a == "-i") && i + 1 < args.size()) {
      opts.draft_path = args[++i];
      continue;
    }
    if (a == "--resource-root" && i + 1 < args.size()) {
      opts.resource_root = args[++i];
      continue;
    }
    if (a == "--note" && i + 1 < args.size()) {
      opts.note = args[++i];
      continue;
    }
    if (a == "--static-html" && i + 1 < args.size()) {
      opts.static_html = args[++i];
      continue;
    }
    if (a == "--port" && i + 1 < args.size()) {
      try {
        opts.port = static_cast<std::uint16_t>(std::stoul(args[++i]));
      } catch (...) {
        return false;
      }
      continue;
    }
    if (a == "--idle-timeout-sec" && i + 1 < args.size()) {
      try {
        opts.idle_timeout_sec = static_cast<std::uint32_t>(std::stoul(args[++i]));
      } catch (...) {
        return false;
      }
      continue;
    }
    if (!a.empty() && a[0] != '-' && opts.draft_path.empty()) {
      opts.draft_path = std::string(a);
      continue;
    }
    std::cerr << "Unknown option for `yacut preview open`: " << a << "\n";
    return false;
  }
  return true;
}

json wait_for_initial_state(const StoredPreviewSession& s, bool expect_loaded) {
  json state;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
  while (std::chrono::steady_clock::now() < deadline) {
    const auto r = local_http_request(s.port, "GET", "/api/state?token=" + s.token, {}, 1500);
    if (r.connected && r.status_code == 200) {
      const json parsed = json::parse(r.body, nullptr, /*allow_exceptions=*/false);
      if (!parsed.is_discarded() && parsed.is_object()) {
        state = parsed;
        if (!expect_loaded || state.value("loaded", false) ||
            (state.contains("error") && state["error"].is_string())) {
          break;
        }
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
  }
  return state;
}

int cmd_open(const std::vector<std::string>& args) {
  OpenOptions opts;
  if (!parse_open_args(args, opts)) {
    print_usage();
    return 2;
  }
  if (opts.show_help) {
    print_usage();
    return 0;
  }

  std::error_code ec;
  const bool has_draft = !opts.draft_path.empty();
  std::string resolved_draft;
  std::string resolved_root;
  if (has_draft) {
    const fs::path abs_draft = fs::absolute(path_from_utf8(opts.draft_path), ec);
    if (ec || !fs::exists(abs_draft, ec)) {
      return print_error("Draft or media file not found: " + opts.draft_path, 1);
    }
    resolved_draft = path_to_utf8(abs_draft);
    resolved_root =
        opts.resource_root.empty()
            ? path_to_utf8(abs_draft.parent_path())
            : path_to_utf8(fs::absolute(path_from_utf8(opts.resource_root), ec));
  } else if (!opts.resource_root.empty()) {
    resolved_root = path_to_utf8(fs::absolute(path_from_utf8(opts.resource_root), ec));
  }
  const std::string resolved_html = resolve_preview_html_path(opts.static_html);

  // 1. Try reusing an existing live preview-server.
  if (const auto stored = read_stored_preview_session(); stored.has_value()) {
    const bool html_ok = opts.static_html.empty() || stored->static_html == resolved_html;
    const bool port_ok = (opts.port == 0) || (stored->port == opts.port);
    if (html_ok && port_ok && is_local_server_alive(stored->port)) {
      const auto resp =
          has_draft
              ? local_http_request(stored->port, "POST", "/api/load?token=" + stored->token,
                                   json{{"draft_path", resolved_draft},
                                        {"resource_root", resolved_root},
                                        {"note", opts.note}}
                                       .dump(),
                                   15000)
              : local_http_request(stored->port, "GET", "/api/state?token=" + stored->token, {},
                                   3000);
      if (resp.connected && resp.status_code == 200) {
        json state;
        if (const json parsed = json::parse(resp.body, nullptr, /*allow_exceptions=*/false);
            !parsed.is_discarded()) {
          state = parsed;
        }
        const std::string active_draft =
            has_draft ? resolved_draft : state.value("draft_path", std::string{});
        const std::string active_root =
            has_draft ? resolved_root : state.value("resource_root", std::string{});
        if (has_draft) {
          write_stored_preview_session(*stored, active_draft, active_root);
        }
        print_open_result(*stored, /*reused=*/true, active_draft, active_root,
                          stored->static_html, state);
        if (opts.open_browser) {
          static_cast<void>(open_url_in_browser(build_preview_url(*stored)));
        }
        return 0;
      }
    }
  }

  // 2. Spawn a fresh detached preview-server (with or without an initial draft).
  std::vector<std::string> child_args = {
      "preview-server",
      "--hibernate-sec",
      std::to_string(opts.hibernate_sec),
      "--idle-timeout-sec",
      std::to_string(opts.idle_timeout_sec),
  };
  if (has_draft) {
    child_args.push_back("--draft");
    child_args.push_back(resolved_draft);
  }
  if (!resolved_root.empty()) {
    child_args.push_back("--resource-root");
    child_args.push_back(resolved_root);
  }
  if (!opts.note.empty()) {
    child_args.push_back("--note");
    child_args.push_back(opts.note);
  }
  if (opts.port != 0) {
    child_args.push_back("--port");
    child_args.push_back(std::to_string(opts.port));
  }
  if (!resolved_html.empty()) {
    child_args.push_back("--static-html");
    child_args.push_back(resolved_html);
  }
  if (!opts.prefer_gpu) {
    child_args.push_back("--cpu");
  }
  child_args.push_back(opts.watch ? "--watch" : "--no-watch");

  std::string handshake_line;
  std::string spawn_err;
  if (!spawn_detached_and_read_line(get_self_exe_path(), child_args, 10000, handshake_line,
                                    spawn_err)) {
    return print_error(spawn_err, 1);
  }

  StoredPreviewSession launched;
  try {
    json hs = json::parse(handshake_line);
    launched.port = static_cast<std::uint16_t>(hs.at("port").get<unsigned>());
    launched.token = hs.at("token").get<std::string>();
    launched.pid = hs.value("pid", static_cast<std::uint64_t>(0));
    launched.static_html = resolved_html;
  } catch (const std::exception& e) {
    return print_error(std::string("Invalid preview-server handshake: ") + e.what(), 1);
  }

  write_stored_preview_session(launched, resolved_draft, resolved_root);
  const json state = wait_for_initial_state(launched, /*expect_loaded=*/has_draft);
  if (opts.open_browser) {
    static_cast<void>(open_url_in_browser(build_preview_url(launched)));
  }
  print_open_result(launched, /*reused=*/false, resolved_draft, resolved_root, resolved_html,
                    state);
  return 0;
}

int cmd_notes() {
  const auto stored = read_stored_preview_session();
  if (!stored.has_value() || !is_local_server_alive(stored->port)) {
    std::cout << json({{"ok", true}, {"running", false}, {"count", 0}, {"notes", json::array()}})
                     .dump()
              << "\n";
    return 0;
  }
  const auto r =
      local_http_request(stored->port, "GET", "/api/review-notes?token=" + stored->token, {}, 3000);
  if (!r.connected || r.status_code != 200) {
    return print_error("Failed to fetch review notes from preview-server", 1);
  }
  try {
    json payload = json::parse(r.body);
    const json notes = payload.contains("notes") && payload["notes"].is_array() ? payload["notes"]
                                                                                : json::array();
    json out{
        {"ok", true},
        {"running", true},
        {"draft_path", payload.value("draft_path", std::string{})},
        {"resource_root", payload.value("resource_root", std::string{})},
        {"count", notes.size()},
        {"notes", notes},
    };
    std::cout << out.dump() << "\n";
    return 0;
  } catch (const std::exception& e) {
    return print_error(std::string("Invalid review notes payload: ") + e.what(), 1);
  }
}

int cmd_clear_notes() {
  const auto stored = read_stored_preview_session();
  if (!stored.has_value() || !is_local_server_alive(stored->port)) {
    std::cout << json({{"ok", true}, {"running", false}, {"cleared", false}}).dump() << "\n";
    return 0;
  }
  const auto r = local_http_request(stored->port, "POST", "/api/clear-notes?token=" + stored->token,
                                    "{}", 3000);
  const bool ok = r.connected && r.status_code == 200;
  std::cout << json({{"ok", ok}, {"running", true}, {"cleared", ok}}).dump() << "\n";
  return ok ? 0 : 1;
}

int cmd_status() {
  const auto stored = read_stored_preview_session();
  if (!stored.has_value() || !is_local_server_alive(stored->port)) {
    std::cout << json({{"ok", true}, {"running", false}}).dump() << "\n";
    return 0;
  }
  const auto r =
      local_http_request(stored->port, "GET", "/api/state?token=" + stored->token, {}, 3000);
  json out{
      {"ok", true},
      {"running", true},
      {"port", stored->port},
      {"pid", stored->pid},
      {"preview_url", build_preview_url(*stored)},
  };
  if (r.connected && r.status_code == 200) {
    if (const json parsed = json::parse(r.body, nullptr, /*allow_exceptions=*/false);
        !parsed.is_discarded()) {
      out["state"] = parsed;
    }
  }
  std::cout << out.dump() << "\n";
  return 0;
}

int cmd_stop() {
  const auto stored = read_stored_preview_session();
  bool stopped = false;
  if (stored.has_value() && is_local_server_alive(stored->port)) {
    const auto r =
        local_http_request(stored->port, "POST", "/api/shutdown?token=" + stored->token, "{}", 2000);
    stopped = r.connected && r.status_code == 200;
  }
  remove_stored_preview_session();
  std::cout << json({{"ok", true}, {"stopped", stopped}}).dump() << "\n";
  return 0;
}

}  // namespace

int run_preview_cli(const std::vector<std::string>& args) {
  if (args.empty() || args[0] == "-h" || args[0] == "--help") {
    print_usage();
    return args.empty() ? 2 : 0;
  }
  const std::string_view sub = args[0];
  std::vector<std::string> rest(args.begin() + 1, args.end());
  if (sub == "open") return cmd_open(rest);
  if (sub == "notes") return cmd_notes();
  if (sub == "clear-notes") return cmd_clear_notes();
  if (sub == "status") return cmd_status();
  if (sub == "stop") return cmd_stop();

  std::cerr << "Unknown preview subcommand: " << sub << "\n";
  print_usage();
  return 2;
}

}  // namespace yacut::preview_server
