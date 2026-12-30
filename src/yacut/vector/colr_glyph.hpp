// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Pimpl / 纯值结构隔离的彩色字体字形光栅化接口（零 Skia / FreeType 头文件暴露）：
// - 完整覆盖 OpenType COLRv0 分层调色板与 COLRv1 完整有向无环图（Linear / Radial / Sweep 渐变、
//   仿射变换 / 平移 / 缩放 / 旋转 / 倾斜、28 种 Porter-Duff + 可分离混合模式与可变字体轴）；
// - 同时兼容平台原生彩色位图/矢量字形（如 Apple sbix）回退，按 Face ID 线程安全缓存 SkTypeface；
// - 输出 4bpp Premultiplied sRGB RGBA8 及精确像素轴承 (bearing_x, bearing_y)，直接对接 GlyphBitmap。

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "yacut/export.hpp"

namespace yacut::vector {

struct ColrVarAxis {
  std::uint32_t tag = 0;
  float value = 0.0F;
};

struct ColrGlyphRequest {
  std::uint64_t face_cache_id = 0;
  std::span<const std::uint8_t> font_bytes{};
  std::uint32_t face_index = 0;
  std::uint32_t glyph_id = 0;
  std::uint16_t px_size = 0;
  std::uint16_t palette_index = 0;
  std::uint8_t fg_r = 255;
  std::uint8_t fg_g = 255;
  std::uint8_t fg_b = 255;
  std::uint8_t fg_a = 255;
  float subpixel_offset_x = 0.0F;
  std::span<const ColrVarAxis> var_axes{};
};

struct ColrGlyphBitmap {
  std::int32_t width = 0;
  std::int32_t height = 0;
  std::int32_t bearing_x = 0;
  std::int32_t bearing_y = 0;
  std::vector<std::uint8_t> premul_rgba8;
};

YACUT_API std::optional<ColrGlyphBitmap> rasterize_colr_glyph(const ColrGlyphRequest& request);

YACUT_API void clear_colr_typeface_cache() noexcept;

}  // namespace yacut::vector
