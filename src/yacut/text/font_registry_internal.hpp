// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/core/error.hpp"
#include "yacut/text/font_registry.hpp"

namespace yacut::text::detail {

struct SystemFontMatch {
  std::string file_path;
  std::uint32_t face_index = 0;
  std::string postscript_name;
  std::string family_name;
};

std::string ascii_lower(std::string_view s);
bool has_woff2_extension(std::string_view path);
bool has_woff2_magic(const FontBuffer& bytes) noexcept;
bool is_supported_font_extension(std::string_view ext_lower) noexcept;
bool is_cjk_codepoint(char32_t cp) noexcept;
bool is_emoji_like_codepoint(char32_t cp) noexcept;
bool is_ignored_fallback_font(std::string_view path_utf8, std::string_view family = {},
                              std::string_view postscript = {});
std::vector<std::uint16_t> utf32_to_utf16_no_vs(std::u32string_view cps);

std::filesystem::path discover_bundled_fonts_dir(std::string_view explicit_dir = {});
std::optional<SystemFontMatch> locate_system_font_for_family(std::string_view family,
                                                             std::uint16_t weight, bool italic);
std::optional<SystemFontMatch> locate_system_font_for_cluster(std::u32string_view cluster,
                                                              std::uint16_t weight, bool italic);
std::vector<std::string> scan_os_font_paths_ordered(char32_t hint_cp);

// 由 text/platform/system_font_*.cpp 按构建目标单文件实现的 OS 原语钩子（公共层零 #ifdef）：
std::vector<std::filesystem::path> platform_module_anchor_dirs();
std::vector<std::filesystem::path> platform_os_font_root_dirs();
std::optional<SystemFontMatch> platform_locate_system_font_for_family(std::string_view family,
                                                                      std::uint16_t weight,
                                                                      bool italic);
std::optional<SystemFontMatch> platform_locate_system_font_for_cluster(std::u32string_view cluster,
                                                                       std::uint16_t weight,
                                                                       bool italic);

core::Expected<FontBuffer> read_font_file_disk(std::string_view path_utf8);
core::Expected<std::vector<FontFaceHandle>> build_faces_from_buffer(
    const std::string& font_id, const std::shared_ptr<const FontBuffer>& buffer);

}  // namespace yacut::text::detail
