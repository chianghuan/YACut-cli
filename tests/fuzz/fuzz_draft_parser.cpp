// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "yacut/draft/draft_loader.hpp"
#include "yacut/draft/draft_validator.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  if (data == nullptr || size > 128U * 1024U) {
    return 0;
  }
  const std::string_view input(reinterpret_cast<const char*>(data), size);

  yacut::draft::ValidationOptions opts{};
  opts.check_asset_files = false;
  static_cast<void>(yacut::draft::validate_draft_json(input, opts));

  auto parsed = yacut::draft::parse_draft(input);
  if (parsed) {
    const std::string roundtrip = yacut::draft::serialize_draft(parsed.value().document, -1);
    static_cast<void>(yacut::draft::parse_draft(roundtrip));
    if (parsed.value().document.topology != nullptr && parsed.value().document.params != nullptr) {
      yacut::draft::DraftParams params = *parsed.value().document.params;
      static_cast<void>(
          yacut::draft::apply_params_patch(params, *parsed.value().document.topology, input));
    }
  }
  return 0;
}
