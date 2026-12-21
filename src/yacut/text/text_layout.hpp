// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 纯 CPU 跨分辨率一致文本排版引擎（零 GPU / 零第三方头文件依赖）。
//
// 管线：UTF-8 -> normalize_and_decode_utf32() -> SheenBidi (UTF-32) +
// libunibreak (grapheme/word/line UTF-32) + HarfBuzz (hb_ot_font_set_funcs 无 Hinting 浮点度量)。
// 输出完全位于草稿逻辑像素坐标系，确保 720p / 1080p / 4K 断行位置与行数 100% 严格一致。

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/export.hpp"
#include "yacut/text/font_registry.hpp"
#include "yacut/text/subtitle_types.hpp"

namespace yacut::text {

enum class TextAlignMode : std::uint8_t {
  left = 0,
  center = 1,
  right = 2,
};

enum class TextWrapMode : std::uint8_t {
  auto_wrap = 0,
  no_wrap = 1,
};

enum class TextOverflowMode : std::uint8_t {
  visible = 0,
  clip = 1,
  shrink_to_fit = 2,
};

enum class TextDirectionMode : std::uint8_t {
  auto_detect = 0,
  ltr = 1,
  rtl = 2,
};

enum class TextBackgroundMode : std::uint8_t {
  block = 0,
  per_line = 1,
};

struct TextSpanOverride {
  std::uint32_t start = 0;  // 0-based UTF-32 codepoint start (inclusive)
  std::uint32_t end = 0;    // 0-based UTF-32 codepoint end (exclusive)

  std::optional<std::string> font_asset_id;
  std::optional<std::string> font_family;
  std::optional<std::uint16_t> font_weight;
  std::optional<bool> italic;
  std::optional<bool> underline;
  std::optional<bool> strikethrough;
  std::optional<float> font_size;
  std::optional<float> font_size_scale;
  std::optional<RgbaColor> color;
  std::optional<RgbaColor> stroke_color;
  std::optional<float> stroke_width;
  std::optional<RgbaColor> background_color;
  std::optional<float> baseline_offset;
  std::optional<std::uint8_t> effect_port;
};

struct TextLayoutStyle {
  std::string font_asset_id;
  std::string font_family;
  float font_size = 48.0F;
  std::uint16_t font_weight = 400;
  bool italic = false;
  bool underline = false;
  bool strikethrough = false;
  float line_height = 1.2F;
  float letter_spacing = 0.0F;
  TextAlignMode align = TextAlignMode::center;
  TextWrapMode wrap_mode = TextWrapMode::auto_wrap;
  std::uint32_t max_lines = 0;  // 0 = unlimited
  TextOverflowMode overflow = TextOverflowMode::visible;
  float min_font_size = 8.0F;
  TextDirectionMode direction = TextDirectionMode::auto_detect;

  RgbaColor color{255, 255, 255, 255};
  RgbaColor stroke_color{0, 0, 0, 255};
  float stroke_width = 0.0F;
  RgbaColor shadow_color{0, 0, 0, 128};
  float shadow_offset_x = 0.0F;
  float shadow_offset_y = 0.0F;
  float shadow_blur = 0.0F;
  RgbaColor background_color{0, 0, 0, 0};
  float background_radius = 0.0F;
  float background_padding_x = 0.0F;
  float background_padding_y = 0.0F;
  TextBackgroundMode background_mode = TextBackgroundMode::block;

  // 逻辑排版盒约束（0 表示无约束）。
  float max_width_px = 0.0F;
  float max_height_px = 0.0F;
  std::string language = "en";
};

struct VarAxisCoord {
  std::uint32_t tag = 0;
  float value = 0.0F;

  bool operator==(const VarAxisCoord&) const noexcept = default;
};

struct ShapedGlyph {
  FontFaceHandle face;
  std::uint32_t glyph_id = 0;
  std::uint32_t cluster = 0;        // 0-based UTF-32 codepoint index
  std::uint32_t grapheme_index = 0; // 所属 UAX #29 字素簇索引
  std::uint32_t line_index = 0;
  float x = 0.0F;                   // 逻辑 X（相对文本块左上角）
  float y = 0.0F;                   // 逻辑基线 Y（含 baseline_offset）
  float advance_x = 0.0F;
  float font_size = 48.0F;
  std::vector<VarAxisCoord> var_axes;
  std::uint64_t var_axes_hash = 0;
  bool synthetic_bold = false;
  bool synthetic_italic = false;
  bool is_rtl = false;

  RgbaColor color{255, 255, 255, 255};
  RgbaColor stroke_color{0, 0, 0, 255};
  float stroke_width = 0.0F;
  RgbaColor background_color{0, 0, 0, 0};
  bool underline = false;
  bool strikethrough = false;
  std::uint8_t effect_port = 0;
};

// 每行连续视觉段背景胶囊（BiDi 安全，绝不按逻辑起止 X 跨段拉通）。
struct TextBackgroundCapsule {
  std::uint32_t line_index = 0;
  float x = 0.0F;
  float y = 0.0F;
  float width = 0.0F;
  float height = 0.0F;
  RgbaColor color{0, 0, 0, 0};
};

struct GraphemeUnit {
  std::uint32_t cp_start = 0;
  std::uint32_t cp_end = 0;
  std::uint32_t line_index = 0;
  std::uint32_t word_index = 0;
  bool is_whitespace = false;
  bool is_rtl = false;
  float x = 0.0F;
  float y = 0.0F;       // 行顶 Y
  float width = 0.0F;
  float height = 0.0F;
  float pivot_x = 0.0F;
  float pivot_y = 0.0F;
  std::uint32_t glyph_begin = 0;
  std::uint32_t glyph_end = 0;
};

struct LayoutLine {
  std::uint32_t line_index = 0;
  std::uint32_t cp_start = 0;
  std::uint32_t cp_end = 0;
  float x = 0.0F;         // 对齐后的行起始逻辑 X
  float y = 0.0F;         // 行顶逻辑 Y
  float baseline_y = 0.0F;
  float width = 0.0F;
  float height = 0.0F;
  float ascent = 0.0F;
  float descent = 0.0F;
  bool is_empty = false;
  std::uint32_t glyph_begin = 0;
  std::uint32_t glyph_end = 0;
};

struct CachedTextLayout {
  std::u32string codepoints;
  bool base_is_rtl = false;
  float width = 0.0F;
  float height = 0.0F;
  float shrink_factor = 1.0F;
  bool missing_glyph = false;
  bool overflow_clipped = false;

  std::vector<LayoutLine> lines;
  std::vector<ShapedGlyph> glyphs;
  std::vector<GraphemeUnit> graphemes;
  std::vector<TextBackgroundCapsule> span_capsules;
};

// 执行纯逻辑像素文本排版（跨 720p/1080p/4K 分辨率断行完全不变）。
YACUT_API CachedTextLayout layout_text(std::string_view utf8_text,
                                       const TextLayoutStyle& style,
                                       const std::vector<TextSpanOverride>& spans,
                                       const FontRegistrySnapshot& fonts);

// 便捷包围盒度量（用于模板包围盒联动与 hit_test）。
struct TextBounds {
  float width = 0.0F;
  float height = 0.0F;
  std::uint32_t line_count = 0;
};

YACUT_API TextBounds measure_text_bounds(std::string_view utf8_text,
                                         const TextLayoutStyle& style,
                                         const std::vector<TextSpanOverride>& spans,
                                         const FontRegistrySnapshot& fonts);

}  // namespace yacut::text
