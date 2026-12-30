// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 纯 POD 字形簇输入描述（供上层 yacut_effect 将 yacut::text::CachedTextLayout 零偏差桥接至
// VectorSceneBuilder::draw_glyph_run / SkTextBlob，公开头零 <Sk*.h> 且严禁反向依赖 yacut_text）。

#include <cstdint>
#include <span>

#include "yacut/export.hpp"
#include "yacut/vector/colr_glyph.hpp"

namespace yacut::vector {

struct VectorGlyphPos {
  std::uint16_t glyph_id = 0;
  float x = 0.0F;
  float y = 0.0F;
};

struct VectorGlyphRun {
  std::uint64_t face_cache_id = 0;
  std::span<const std::uint8_t> font_bytes{};
  std::uint32_t face_index = 0;
  std::span<const ColrVarAxis> var_axes{};
  float font_size = 32.0F;
  bool synthetic_bold = false;
  bool synthetic_italic = false;
  bool has_color_table = false;
  std::span<const VectorGlyphPos> glyphs{};
};

}  // namespace yacut::vector
