// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <cstdint>

namespace yacut::core {

enum class ExecStatus : std::uint8_t {
  ok,
  missing,
  no_material,
  failed,
  end_of_stream,
  end_of_file,
  skipped,
  cancelled,
};

enum class ExecError : std::uint8_t {
  none,
  invalid_state,
  execution_failed,
};

}  // namespace yacut::core
