// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// Anchor translation unit for the aggregated `YACut::yacut` library.

#include "yacut/sdk.hpp"

#include "yacut/config.hpp"
#include "yacut/core/version.hpp"
#include "yacut/export.hpp"

namespace yacut {

YACUT_API const char* sdk_abi_anchor() noexcept { return core::version().data(); }

}  // namespace yacut
