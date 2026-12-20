// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Apple 平台共享后端注册入口（macOS / iOS 共用）：
// 将 VideoToolbox 硬件视频解码器注册到 core::BackendRegistry，上层经能力工厂选用。

#include <string_view>

#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/error.hpp"
#include "yacut/export.hpp"

namespace yacut::platform::apple {

inline constexpr std::string_view kVideoToolboxDecoderName = "videotoolbox";
inline constexpr std::string_view kVideoToolboxEncoderName = "videotoolbox";
inline constexpr std::string_view kImageIOImageDecoderName = "imageio";
inline constexpr std::string_view kImageIOImageEncoderName = "imageio";
inline constexpr std::string_view kAudioToolboxAudioDecoderName =
    "apple_audiotoolbox_audio_decoder";
inline constexpr std::string_view kAudioToolboxAudioEncoderName =
    "apple_audiotoolbox_audio_encoder";

// 向 registry 注册 Apple 平台能力（VideoToolbox 视频硬解、ImageIO 静态图编解码、
// AudioToolbox 音频编解码与 Metal GPU 渲染）。
YACUT_API core::Status register_apple_backends(core::BackendRegistry& registry);

}  // namespace yacut::platform::apple
