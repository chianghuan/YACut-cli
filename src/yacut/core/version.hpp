// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <string_view>

#include "yacut/export.hpp"

namespace yacut::core {

// 引擎核心版本号，形如 "0.1.0"。
YACUT_API std::string_view version() noexcept;

}  // namespace yacut::core
