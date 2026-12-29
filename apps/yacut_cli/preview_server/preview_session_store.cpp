// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "preview_server/preview_session_store.hpp"

#include <filesystem>
#include <fstream>
#include <vector>

#include <nlohmann/json.hpp>

#include "preview_server/platform_process.hpp"

namespace yacut::preview_server {

namespace {

using json = nlohmann::json;
namespace fs = std::filesystem;

fs::path session_state_file_path() { return get_home_dir() / ".yacut" / "preview.json"; }

}  // namespace

std::optional<StoredPreviewSession> read_stored_preview_session() {
  std::ifstream ifs(session_state_file_path(), std::ios::binary);
  if (!ifs) {
    return std::nullopt;
  }
  try {
    json j = json::parse(ifs);
    if (!j.is_object() || !j.contains("port") || !j.contains("token")) {
      return std::nullopt;
    }
    StoredPreviewSession s;
    s.port = static_cast<std::uint16_t>(j["port"].get<unsigned>());
    s.token = j["token"].get<std::string>();
    if (j.contains("pid") && j["pid"].is_number_unsigned()) {
      s.pid = j["pid"].get<std::uint64_t>();
    }
    if (j.contains("static_html") && j["static_html"].is_string()) {
      s.static_html = j["static_html"].get<std::string>();
    }
    if (s.port == 0 || s.token.empty()) {
      return std::nullopt;
    }
    return s;
  } catch (...) {
    return std::nullopt;
  }
}

void write_stored_preview_session(const StoredPreviewSession& session,
                                  const std::string& draft_path, const std::string& resource_root) {
  const fs::path p = session_state_file_path();
  std::error_code ec;
  fs::create_directories(p.parent_path(), ec);
  json j;
  j["port"] = session.port;
  j["token"] = session.token;
  j["pid"] = session.pid;
  j["static_html"] = session.static_html;
  j["draft_path"] = draft_path;
  j["resource_root"] = resource_root;
  std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
  if (ofs) {
    ofs << j.dump(2) << "\n";
  }
}

void remove_stored_preview_session() {
  std::error_code ec;
  fs::remove(session_state_file_path(), ec);
}

std::string resolve_preview_html_path(const std::string& explicit_html) {
  std::error_code ec;
  if (!explicit_html.empty()) {
    const fs::path p = fs::absolute(path_from_utf8(explicit_html), ec);
    return (!ec && fs::is_regular_file(p, ec)) ? path_to_utf8(p) : explicit_html;
  }

  if (const std::string env_html = get_env_utf8("YACUT_PREVIEW_HTML"); !env_html.empty()) {
    const fs::path p = path_from_utf8(env_html);
    if (fs::is_regular_file(p, ec)) {
      return path_to_utf8(fs::absolute(p, ec));
    }
  }

  std::vector<fs::path> candidates;
  if (const fs::path exe_dir = get_self_exe_path().parent_path(); !exe_dir.empty()) {
    candidates.push_back(exe_dir / "preview.html");
    candidates.push_back(exe_dir / "share" / "yacut" / "preview.html");
    candidates.push_back(exe_dir.parent_path() / "share" / "yacut" / "preview.html");
  }

  const fs::path home = get_home_dir();
  candidates.push_back(home / "Doubao" / "skills" / "yacut-editor" / "assets" / "preview.html");
  candidates.push_back(home / "Doubao" / "skills" / "yacut-editor" / "mcp" / "preview.html");
  candidates.push_back(home / ".workbuddy" / "skills" / "yacut-editor" / "assets" / "preview.html");
  candidates.push_back(home / ".workbuddy" / "skills" / "yacut-editor" / "mcp" / "preview.html");
  candidates.push_back(home / ".workbuddy" / "plugins" / "marketplaces" /
                       "workbuddy-plugins-local" / "yacut-editor" / "mcp" / "preview.html");
  candidates.push_back(home / ".gemini" / "config" / "plugins" / "yacut-editor" / "mcp" /
                       "preview.html");
  candidates.push_back(home / ".agents" / "skills" / "yacut-editor" / "assets" / "preview.html");
  candidates.push_back(home / ".claude" / "skills" / "yacut-editor" / "assets" / "preview.html");
  candidates.push_back(home / ".cursor" / "skills" / "yacut-editor" / "assets" / "preview.html");
  candidates.push_back(home / ".codex" / "skills" / "yacut-editor" / "assets" / "preview.html");
  candidates.push_back(home / ".copilot" / "skills" / "yacut-editor" / "assets" / "preview.html");
  candidates.push_back(home / ".windsurf" / "skills" / "yacut-editor" / "assets" / "preview.html");
  candidates.push_back(home / ".trae" / "skills" / "yacut-editor" / "assets" / "preview.html");
  candidates.push_back(home / ".cline" / "skills" / "yacut-editor" / "assets" / "preview.html");
  candidates.push_back(home / ".roo" / "skills" / "yacut-editor" / "assets" / "preview.html");

  for (const fs::path& cand : candidates) {
    if (fs::is_regular_file(cand, ec)) {
      return path_to_utf8(fs::weakly_canonical(cand, ec));
    }
  }
  return {};
}

}  // namespace yacut::preview_server
