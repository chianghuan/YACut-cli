// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "yacut/text/text_layout.hpp"

namespace yacut::text::detail {

struct ResolvedCharStyle {
  std::string font_asset_id;
  std::string font_family;
  std::uint16_t font_weight = 400;
  bool italic = false;
  bool underline = false;
  bool strikethrough = false;
  float font_size = 48.0F;
  RgbaColor color{255, 255, 255, 255};
  RgbaColor stroke_color{0, 0, 0, 255};
  float stroke_width = 0.0F;
  RgbaColor background_color{0, 0, 0, 0};
  float baseline_offset = 0.0F;
  std::uint8_t effect_port = 0;
};

struct GraphemeSpan {
  std::uint32_t start = 0;
  std::uint32_t end = 0;
  std::uint32_t word_index = 0;
  bool is_whitespace = false;
};

std::vector<ResolvedCharStyle> build_char_styles(std::size_t cp_count,
                                                 const TextLayoutStyle& base,
                                                 const std::vector<TextSpanOverride>& spans,
                                                 float shrink_factor);

void segment_graphemes_and_words(const std::u32string& cps, const std::string& lang,
                                 std::vector<GraphemeSpan>& graphemes,
                                 std::vector<std::uint32_t>& cp_to_grapheme,
                                 std::vector<char>& line_breaks);

void shape_visual_run(const std::u32string& cps, std::uint32_t run_start, std::uint32_t run_end,
                      bool is_rtl, const std::vector<ResolvedCharStyle>& char_styles,
                      const std::vector<FontFaceHandle>& cp_faces,
                      const std::vector<std::uint32_t>& cp_to_grapheme,
                      const TextLayoutStyle& style, float letter_spacing,
                      std::vector<ShapedGlyph>& out_glyphs, float& out_ascent, float& out_descent);

}  // namespace yacut::text::detail
