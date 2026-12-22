// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Android 平台后端注册入口：
// 将 AAudio 音频输出、MediaCodec 硬件视频编解码与 Vulkan GPU 渲染后端注册到 core::BackendRegistry。

#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/error.hpp"
#include "yacut/export.hpp"
#include "yacut/platform/android/aaudio_audio_output.hpp"
#include "yacut/platform/android/mediacodec_video_decoder.hpp"
#include "yacut/platform/android/mediacodec_video_encoder.hpp"

namespace yacut::platform::android {

// 向 registry 注册 Android 平台能力：
// - audio_device: AAudioOutput
// - decoder:      MediaCodecVideoDecoder（失败或不支持时自动回落纯 LGPL FFmpeg 软解）
// - encoder:      MediaCodecVideoEncoder（H.264 / HEVC 硬编；其他格式回落纯 LGPL 软编）
// - renderer:     VulkanRenderer（开启 VK_KHR_android_surface；不支持时自动回落 CpuRenderer）
YACUT_API core::Status register_android_backends(core::BackendRegistry& registry);

}  // namespace yacut::platform::android
