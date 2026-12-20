// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/effect/effect_manifest.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  if (data == nullptr || size > 128U * 1024U) {
    return 0;
  }
  const std::string_view text(reinterpret_cast<const char*>(data), size);
  std::vector<std::string> warnings;
  static_cast<void>(yacut::effect::parse_effect_manifest(text, &warnings));
  return 0;
}
