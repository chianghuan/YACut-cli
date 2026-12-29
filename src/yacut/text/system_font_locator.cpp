// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// 平台无关系统字体回落与随包默认字体目录定位编排（零 OS SDK 头、零 #ifdef）。
// 底层 OS 能力由 text/platform/system_font_*.cpp 按构建目标物理分文件提供。

#include "yacut/text/font_registry_internal.hpp"

#include <array>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "yacut/core/font_family_utils.hpp"
#include "yacut/core/platform/atomic_file.hpp"

namespace yacut::text::detail {
namespace {

bool has_bundled_font_files(const std::filesystem::path& dir) {
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec) || ec) return false;
  return std::filesystem::is_regular_file(dir / "Inter-Variable.ttf", ec) ||
         std::filesystem::is_regular_file(dir / "NotoSansSC-Regular.otf", ec);
}

std::string_view script_filename_hint(char32_t cp) noexcept {
  if ((cp >= 0x0600U && cp <= 0x06FFU) || (cp >= 0x0750U && cp <= 0x077FU) ||
      (cp >= 0xFB50U && cp <= 0xFDFFU) || (cp >= 0xFE70U && cp <= 0xFEFFU)) {
    return "arabic";
  }
  if (cp >= 0x0590U && cp <= 0x05FFU) return "hebrew";
  if (cp >= 0x0E00U && cp <= 0x0E7FU) return "thai";
  if (cp >= 0x0E80U && cp <= 0x0EFFU) return "lao";
  if (cp >= 0x0900U && cp <= 0x097FU) return "devanagari";
  if (cp >= 0x0980U && cp <= 0x09FFU) return "bengali";
  if (cp >= 0x0B80U && cp <= 0x0BFFU) return "tamil";
  if (cp >= 0x0C00U && cp <= 0x0C7FU) return "telugu";
  if (cp >= 0x0C80U && cp <= 0x0CFFU) return "kannada";
  if (cp >= 0x0D00U && cp <= 0x0D7FU) return "malayalam";
  if (cp >= 0x0A80U && cp <= 0x0AFFU) return "gujarati";
  if (cp >= 0x0A00U && cp <= 0x0A7FU) return "gurmukhi";
  if (cp >= 0x1000U && cp <= 0x109FU) return "myanmar";
  if (cp >= 0x1780U && cp <= 0x17FFU) return "khmer";
  if (cp >= 0x0F00U && cp <= 0x0FFFU) return "tibetan";
  if (cp >= 0x10A0U && cp <= 0x10FFU) return "georgian";
  if (cp >= 0x0530U && cp <= 0x058FU) return "armenian";
  if ((cp >= 0xAC00U && cp <= 0xD7AFU) || (cp >= 0x1100U && cp <= 0x11FFU)) return "kr";
  if (is_cjk_codepoint(cp)) return "cjk";
  return {};
}

const std::vector<std::string>& cached_all_os_font_paths() {
  static const std::vector<std::string> kAllPaths = []() -> std::vector<std::string> {
    std::vector<std::string> out;
    std::unordered_set<std::string> seen;
    std::error_code ec;
    for (const auto& dir : platform_os_font_root_dirs()) {
      if (!std::filesystem::is_directory(dir, ec) || ec) continue;
      for (auto it = std::filesystem::recursive_directory_iterator(
               dir, std::filesystem::directory_options::skip_permission_denied, ec);
           !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        if (!it->is_regular_file(ec) || ec) continue;
        const std::string path_str = core::path_to_utf8(it->path());
        if (is_ignored_fallback_font(path_str)) continue;
        if (seen.insert(path_str).second) {
          out.push_back(path_str);
        }
      }
    }
    return out;
  }();
  return kAllPaths;
}

}  // namespace

bool is_ignored_fallback_font(std::string_view path_utf8, std::string_view family,
                              std::string_view postscript) {
  if (!postscript.empty() && ascii_lower(postscript).find("lastresort") != std::string::npos) {
    return true;
  }
  if (!family.empty() && ascii_lower(family).find("lastresort") != std::string::npos) {
    return true;
  }
  const std::filesystem::path p = core::utf8_to_path(path_utf8);
  const std::string ext = ascii_lower(core::path_to_utf8(p.extension()));
  if (!is_supported_font_extension(ext)) return true;
  const std::string fname = ascii_lower(core::path_to_utf8(p.filename()));
  return fname == "lastresort.otf" || fname == "lastresort.ttf";
}

std::vector<std::uint16_t> utf32_to_utf16_no_vs(std::u32string_view cps) {
  std::vector<std::uint16_t> out;
  out.reserve(cps.size() * 2U);
  for (const char32_t cp : cps) {
    if (cp == 0xFE0EU || cp == 0xFE0FU) continue;
    if (cp <= 0xFFFFU) {
      if (cp < 0xD800U || cp > 0xDFFFU) {
        out.push_back(static_cast<std::uint16_t>(cp));
      }
    } else if (cp <= 0x10FFFFU) {
      const char32_t v = cp - 0x10000U;
      out.push_back(static_cast<std::uint16_t>(0xD800U | ((v >> 10U) & 0x3FFU)));
      out.push_back(static_cast<std::uint16_t>(0xDC00U | (v & 0x3FFU)));
    }
  }
  return out;
}

std::filesystem::path discover_bundled_fonts_dir(std::string_view explicit_dir) {
  if (!explicit_dir.empty()) {
    const std::filesystem::path p = core::utf8_to_path(explicit_dir);
    return has_bundled_font_files(p) ? p : std::filesystem::path{};
  }
  if (const char* env_dir = std::getenv("YACUT_FONTS_DIR");
      env_dir != nullptr && *env_dir != '\0') {
    const std::filesystem::path p = core::utf8_to_path(env_dir);
    return has_bundled_font_files(p) ? p : std::filesystem::path{};
  }

  for (const std::filesystem::path& anchor : platform_module_anchor_dirs()) {
    if (anchor.empty()) continue;
    const std::array<std::filesystem::path, 4> direct = {
        anchor / ".." / "share" / "yacut" / "fonts",
        anchor / "share" / "yacut" / "fonts",
        anchor / ".." / "Resources" / "fonts",
        anchor / "fonts",
    };
    for (const auto& cand : direct) {
      if (has_bundled_font_files(cand)) {
        std::error_code ec;
        const auto norm = std::filesystem::weakly_canonical(cand, ec);
        return ec ? cand.lexically_normal() : norm;
      }
    }
    std::filesystem::path anc = anchor;
    for (int depth = 0; depth < 6 && !anc.empty(); ++depth) {
      for (const char* sub : {"share/yacut/fonts", "assets/fonts"}) {
        const std::filesystem::path cand = anc / sub;
        if (has_bundled_font_files(cand)) {
          std::error_code ec;
          const auto norm = std::filesystem::weakly_canonical(cand, ec);
          return ec ? cand.lexically_normal() : norm;
        }
      }
      const std::filesystem::path parent = anc.parent_path();
      if (parent == anc) break;
      anc = parent;
    }
  }
  return {};
}

std::optional<SystemFontMatch> locate_system_font_for_family(std::string_view family,
                                                             std::uint16_t weight, bool italic) {
  const std::string_view trimmed = core::trim_ascii_whitespace(family);
  if (trimmed.empty() || core::is_generic_css_font_family(trimmed)) {
    return std::nullopt;
  }
  return platform_locate_system_font_for_family(trimmed, weight, italic);
}

std::optional<SystemFontMatch> locate_system_font_for_cluster(std::u32string_view cluster,
                                                              std::uint16_t weight, bool italic) {
  if (cluster.empty()) return std::nullopt;
  return platform_locate_system_font_for_cluster(cluster, weight, italic);
}

std::vector<std::string> scan_os_font_paths_ordered(char32_t hint_cp) {
  const std::vector<std::string>& all = cached_all_os_font_paths();
  const std::string_view hint = script_filename_hint(hint_cp);
  if (hint.empty()) {
    return all;
  }
  std::vector<std::string> prioritized;
  std::vector<std::string> rest;
  prioritized.reserve(all.size());
  rest.reserve(all.size());
  for (const std::string& p : all) {
    const std::string low = ascii_lower(p);
    bool match = (low.find(hint) != std::string::npos);
    if (!match && hint == "kr") {
      match = (low.find("korean") != std::string::npos ||
               low.find("gothic") != std::string::npos ||
               low.find("malgun") != std::string::npos);
    } else if (!match && hint == "cjk") {
      match = (low.find("sc") != std::string::npos || low.find("tc") != std::string::npos ||
               low.find("jp") != std::string::npos || low.find("han") != std::string::npos ||
               low.find("pingfang") != std::string::npos || low.find("msyh") != std::string::npos ||
               low.find("harmony") != std::string::npos ||
               low.find("droidsansfallback") != std::string::npos);
    }
    if (match) {
      prioritized.push_back(p);
    } else {
      rest.push_back(p);
    }
  }
  prioritized.insert(prioritized.end(), rest.begin(), rest.end());
  return prioritized;
}

}  // namespace yacut::text::detail
