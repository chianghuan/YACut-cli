// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 桌面端 OpenColorIO v2（BSD-3）色彩管理后端内部工厂（仅在 YACUT_HAS_OCIO=1 时编译）。

#include <memory>

#include "yacut/core/color_management.hpp"

namespace yacut::core {

Expected<std::unique_ptr<IColorManagementBackend>> create_ocio_color_backend(
    const ColorManagementConfig& config,
    std::shared_ptr<const BakedColorLut3D> creative_lut);

}  // namespace yacut::core
