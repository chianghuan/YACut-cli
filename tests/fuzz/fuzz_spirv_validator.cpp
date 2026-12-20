// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

#include "yacut/effect/spirv_validator.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  if (data == nullptr || size > 256U * 1024U) {
    return 0;
  }
  const auto bytes = std::as_bytes(std::span<const std::uint8_t>(data, size));
  std::string detail;
  static_cast<void>(yacut::effect::validate_spirv_binary(bytes, 64U, 2U, &detail));
  return 0;
}
