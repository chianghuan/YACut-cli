// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/android/android_backends.hpp"

#include <memory>
#include <string>

#include "yacut/config.hpp"
#include "yacut/hal/audio_output.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/hal/video_decoder.hpp"
#include "yacut/hal/video_encoder.hpp"

#if YACUT_HAS_VULKAN
#include "yacut/platform/vulkan/vulkan_renderer.hpp"
#endif

namespace yacut::platform::android {

core::Status register_android_backends(core::BackendRegistry& registry) {
  using core::BackendKind;
  using Result = core::Expected<std::unique_ptr<core::Backend>>;

  if (const core::Status s = registry.register_backend(
          BackendKind::audio_device, std::string(kAndroidAAudioOutputName), []() -> Result {
            return Result(std::make_unique<hal::AudioOutputBackend>(
                std::string(kAndroidAAudioOutputName), std::make_unique<AAudioOutput>()));
          });
      !s.ok()) {
    return s;
  }

  if (const core::Status s = registry.register_backend(
          BackendKind::decoder, std::string(kMediaCodecDecoderName), []() -> Result {
            return Result(std::make_unique<hal::VideoDecoderBackend>(
                std::string(kMediaCodecDecoderName), std::make_unique<MediaCodecVideoDecoder>()));
          });
      !s.ok()) {
    return s;
  }

  if (const core::Status s = registry.register_backend(
          BackendKind::encoder, std::string(kMediaCodecEncoderName), []() -> Result {
            return Result(std::make_unique<hal::VideoEncoderBackend>(
                std::string(kMediaCodecEncoderName), std::make_unique<MediaCodecVideoEncoder>()));
          });
      !s.ok()) {
    return s;
  }

#if YACUT_HAS_VULKAN
  if (const core::Status s = registry.register_backend(
          BackendKind::renderer, std::string(vulkan::kVulkanRendererName), []() -> Result {
            // 乐观协商 Android Surface / SwapChain 扩展；若宿主不支持 Vulkan，
            // 返回 backend_creation_failed 由编辑器自动平滑回落至 CpuRenderer。
            vulkan::VulkanContextOptions opts;
            opts.optional_instance_extensions = {
                "VK_KHR_surface", "VK_KHR_android_surface", "VK_EXT_swapchain_colorspace"};
            opts.enable_swapchain = true;
            auto renderer = std::make_shared<vulkan::VulkanRenderer>(std::move(opts));
            if (!renderer->valid()) {
              return core::ErrorCode::backend_creation_failed;
            }
            return Result(std::make_unique<hal::RendererBackend>(
                std::string(vulkan::kVulkanRendererName), std::move(renderer)));
          });
      !s.ok()) {
    return s;
  }
#endif

  return {};
}

}  // namespace yacut::platform::android
