// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace yacut::preview_server {

std::filesystem::path get_home_dir();
std::filesystem::path get_self_exe_path();
std::string get_env_utf8(const char* name);

std::filesystem::path path_from_utf8(std::string_view utf8);
std::string path_to_utf8(const std::filesystem::path& path);

// Spawns `exe` with `args` detached (stdin/stderr redirected to null) and reads
// the first newline-terminated stdout line within `timeout_ms`.
bool spawn_detached_and_read_line(const std::filesystem::path& exe,
                                  const std::vector<std::string>& args, int timeout_ms,
                                  std::string& line_out, std::string& err_out);

// Opens an http(s) URL in the OS default browser (best-effort, non-blocking).
bool open_url_in_browser(const std::string& url);

// Opens a native OS Save File dialog and returns the selected UTF-8 path, or std::nullopt if cancelled/unsupported.
std::optional<std::string> show_save_file_dialog(const std::string& default_path,
                                                 const std::string& default_ext);

// Opens a native OS Open File dialog for YACut drafts/media and returns the selected UTF-8 path.
std::optional<std::string> show_open_file_dialog(const std::string& initial_path);

// Opens a native OS Folder Picker dialog for selecting a YACut workspace directory.
std::optional<std::string> show_open_folder_dialog(const std::string& initial_dir);

// Opens a native OS multi-select Open File dialog for media files (video/audio/image).
std::vector<std::string> show_open_media_files_dialog(const std::string& initial_dir);

}  // namespace yacut::preview_server
