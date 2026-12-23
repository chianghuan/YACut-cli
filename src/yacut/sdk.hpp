// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// YACut C++20 SDK 统一入口：
// 屏蔽平台后端注册差异，外部消费者无需在应用层手写 #ifdef 调用
// register_windows_backends / register_apple_backends / register_android_backends / register_ohos_backends / register_linux_backends。

#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/error.hpp"
#include "yacut/export.hpp"

namespace yacut {

// 向 registry 注册当前平台编译期可用的全部默认硬件/原生后端（WIC/MF、Apple/Metal、Linux 等）。
YACUT_API core::Status register_default_backends(core::BackendRegistry& registry);

}  // namespace yacut
