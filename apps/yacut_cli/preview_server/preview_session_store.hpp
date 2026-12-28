// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace yacut::preview_server {

struct StoredPreviewSession {
  std::uint16_t port = 0;
  std::string token;
  std::uint64_t pid = 0;
  std::string static_html;
};

std::optional<StoredPreviewSession> read_stored_preview_session();
void write_stored_preview_session(const StoredPreviewSession& session,
                                  const std::string& draft_path, const std::string& resource_root);
void remove_stored_preview_session();

// Resolves the Review Deck `preview.html` path from explicit arg, env var,
// executable directory, or installed skill/plugin locations.
std::string resolve_preview_html_path(const std::string& explicit_html);

}  // namespace yacut::preview_server
