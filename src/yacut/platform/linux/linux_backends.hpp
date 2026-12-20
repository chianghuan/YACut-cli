// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Linux 平台后端注册入口（桌面与嵌入式 Linux 共用）：
// 将硬件视频解码（NVDEC / VA-API / V4L2 M2M）、硬件视频编码（NVENC / VA-API / V4L2 M2M）
// 及 Vulkan 渲染后端注册到 core::BackendRegistry。

#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/error.hpp"
#include "yacut/export.hpp"
#include "yacut/platform/linux/alsa_audio_output.hpp"

namespace yacut::platform::linux_platform {

YACUT_API core::Status register_linux_backends(core::BackendRegistry& registry);

}  // namespace yacut::platform::linux_platform
