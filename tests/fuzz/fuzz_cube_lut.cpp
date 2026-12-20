// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "yacut/core/cube_lut.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  if (data == nullptr || size > 256U * 1024U) {
    return 0;
  }
  const std::string_view text(reinterpret_cast<const char*>(data), size);
  auto parsed = yacut::core::parse_cube_lut_text(text);
  if (parsed && parsed.value().valid()) {
    parsed.value().compute_hash();
    static_cast<void>(parsed.value().evaluate(0.0F, 0.5F, 1.0F));
    static_cast<void>(parsed.value().evaluate(-0.2F, 1.5F, 0.25F));
  }
  return 0;
}
