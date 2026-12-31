// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "yacut/core/color_analysis.hpp"
#include "yacut/core/color_math.hpp"

namespace yacut::core::detail {

inline const std::array<float, 256>& srgb_u8_to_linear_lut() noexcept {
  static const std::array<float, 256> kLut = []() {
    std::array<float, 256> table{};
    for (std::size_t i = 0; i < 256U; ++i) {
      table[i] = color_math::srgb_to_linear(static_cast<float>(i) / 255.0F);
    }
    return table;
  }();
  return kLut;
}

inline bool is_valid_frame(const ColorFrameView& f) noexcept {
  return f.bgra != nullptr && f.width > 0U && f.height > 0U && f.stride >= f.width * 4U;
}

inline std::uint32_t compute_sample_step(std::uint32_t width, std::uint32_t height) noexcept {
  const std::uint64_t pixels = static_cast<std::uint64_t>(width) * height;
  if (pixels <= 160000ULL) {
    return 1U;
  }
  if (pixels <= 640000ULL) {
    return 2U;
  }
  if (pixels <= 2500000ULL) {
    return 3U;
  }
  return 4U;
}

}  // namespace yacut::core::detail
