// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <string>
#include <vector>

namespace yacut::preview_server {

// Entry point for `yacut preview-server [options...]`.
// `args` contains the arguments AFTER "preview-server".
int run(const std::vector<std::string>& args);

}  // namespace yacut::preview_server
