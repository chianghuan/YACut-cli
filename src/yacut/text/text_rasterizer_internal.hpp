// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <cstdint>
#include <memory>

#include "yacut/text/text_layout.hpp"
#include "yacut/text/text_rasterizer.hpp"

namespace yacut::text::detail {

std::shared_ptr<const GlyphBitmap> rasterize_single_glyph(const ShapedGlyph& g,
                                                          std::uint16_t px_size,
                                                          std::uint16_t stroke_q4,
                                                          std::uint8_t subpixel_bin_x,
                                                          bool add_border_1px);

}  // namespace yacut::text::detail
