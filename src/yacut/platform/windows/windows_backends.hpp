// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Windows 平台后端注册入口：
// 将 Windows 原生能力（WIC 静态图片编解码、Media Foundation 音频编解码等）注册到
// core::BackendRegistry，上层经能力工厂选用。

#include <string_view>

#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/error.hpp"
#include "yacut/platform/windows/mf_audio_decoder.hpp"
#include "yacut/platform/windows/mf_audio_encoder.hpp"

namespace yacut::platform::windows {

inline constexpr std::string_view kWicImageDecoderName = "wic";
inline constexpr std::string_view kWicImageEncoderName = "wic";

// 向 registry 注册 Windows 平台能力（WIC 静态图片编解码 + Media Foundation 音频编解码）。
core::Status register_windows_backends(core::BackendRegistry& registry);

}  // namespace yacut::platform::windows
