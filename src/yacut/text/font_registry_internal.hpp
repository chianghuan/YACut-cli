// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/core/error.hpp"
#include "yacut/text/font_registry.hpp"

namespace yacut::text::detail {

std::string ascii_lower(std::string_view s);
bool has_woff2_extension(std::string_view path);
bool has_woff2_magic(const FontBuffer& bytes) noexcept;
bool is_supported_font_extension(std::string_view ext_lower) noexcept;
bool is_cjk_codepoint(char32_t cp) noexcept;
bool is_emoji_like_codepoint(char32_t cp) noexcept;

core::Expected<FontBuffer> read_font_file_disk(std::string_view path_utf8);
core::Expected<std::vector<FontFaceHandle>> build_faces_from_buffer(
    const std::string& font_id, const std::shared_ptr<const FontBuffer>& buffer);

}  // namespace yacut::text::detail
