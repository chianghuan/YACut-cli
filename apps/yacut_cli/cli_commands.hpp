// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <string>
#include <vector>

namespace yacut::cli {

enum class ExitCode : int {
  ok = 0,
  runtime_error = 1,
  usage_error = 2,
  validation_error = 3,
};

// Top-level CLI dispatcher. `args` contains argv[1..argc-1] in UTF-8.
ExitCode run_cli(const std::vector<std::string>& args);

}  // namespace yacut::cli
