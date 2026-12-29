// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 零分配通用 CSS/平台字体族别名工具（供 draft_validator 与 text 引擎共享口径，不对外导出）。

#include <array>
#include <cctype>
#include <cstddef>
#include <string_view>

namespace yacut::core {

inline bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

inline std::string_view trim_ascii_whitespace(std::string_view s) noexcept {
  std::size_t b = 0;
  std::size_t e = s.size();
  while (b < e && std::isspace(static_cast<unsigned char>(s[b])) != 0) ++b;
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1U])) != 0) --e;
  return std::string_view(s.data() + b, e - b);
}

inline bool is_generic_css_font_family(std::string_view raw) noexcept {
  static constexpr std::array<std::string_view, 11> kGenericAliases = {
      "sans-serif", "serif",   "monospace",     "system-ui", "emoji",        "sans",
      "cursive",    "fantasy", "ui-sans-serif", "ui-serif",  "ui-monospace",
  };
  const std::string_view trimmed = trim_ascii_whitespace(raw);
  if (trimmed.empty()) return false;
  for (const std::string_view alias : kGenericAliases) {
    if (ascii_iequals(trimmed, alias)) return true;
  }
  return false;
}

}  // namespace yacut::core
