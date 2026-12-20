// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "yacut/core/icc_profile.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  if (data == nullptr || size > 256U * 1024U) {
    return 0;
  }
  const auto profile =
      yacut::core::icc::parse_rgb_icc_profile(std::span<const std::uint8_t>(data, size));
  if (profile.has_value() && profile->valid) {
    static_cast<void>(yacut::core::icc::is_effectively_srgb(*profile));
    std::array<std::uint8_t, 16> pixels = {
        0, 64, 128, 255, 255, 128, 64, 255, 10, 20, 30, 128, 255, 255, 255, 0,
    };
    yacut::core::icc::apply_icc_to_bgra8(pixels.data(), 4U, *profile, true);
    yacut::core::icc::apply_icc_to_bgra8(pixels.data(), 4U, *profile, false);
  }
  return 0;
}
