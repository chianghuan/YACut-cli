// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/cli/cli.hpp"

#include <cctype>
#include <string>
#include <string_view>
#include <vector>

namespace yacut::cli {

core::Expected<std::vector<std::string>> tokenize_command_line(std::string_view command_line) {
  std::vector<std::string> tokens;
  std::string current;
  bool in_token = false;
  bool in_single = false;
  bool in_double = false;

  const std::size_t n = command_line.size();
  for (std::size_t i = 0; i < n; ++i) {
    const char ch = command_line[i];

    if (in_single) {
      if (ch == '\'') {
        in_single = false;
      } else {
        current.push_back(ch);
      }
      continue;
    }

    if (in_double) {
      if (ch == '"') {
        in_double = false;
      } else if (ch == '\\' && i + 1U < n) {
        const char next = command_line[i + 1U];
        if (next == '"' || next == '\\') {
          current.push_back(next);
          ++i;
        } else {
          // Preserve ordinary backslashes (e.g. Windows paths like "C:\dir\a.mp4").
          current.push_back(ch);
        }
      } else {
        current.push_back(ch);
      }
      continue;
    }

    if (std::isspace(static_cast<unsigned char>(ch)) != 0) {
      if (in_token) {
        tokens.push_back(std::move(current));
        current.clear();
        in_token = false;
      }
      continue;
    }

    if (ch == '\'') {
      in_single = true;
      in_token = true;
      continue;
    }

    if (ch == '"') {
      in_double = true;
      in_token = true;
      continue;
    }

    if (ch == '\\' && i + 1U < n) {
      const char next = command_line[i + 1U];
      if (next == ' ' || next == '\t' || next == '"' || next == '\'' || next == '\\') {
        current.push_back(next);
        in_token = true;
        ++i;
        continue;
      }
    }

    current.push_back(ch);
    in_token = true;
  }

  if (in_single || in_double) {
    return core::ErrorCode::invalid_argument;
  }

  if (in_token) {
    tokens.push_back(std::move(current));
  }

  return tokens;
}

}  // namespace yacut::cli
