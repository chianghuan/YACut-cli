// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/linux/linux_backends.hpp"

#include <memory>
#include <string>

#include "yacut/hal/audio_output.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/hal/video_decoder.hpp"
#include "yacut/hal/video_encoder.hpp"
#include "yacut/platform/linux/alsa_audio_output.hpp"
  if (const core::Status s = registry.register_backend(
          BackendKind::audio_device, std::string(kLinuxAlsaAudioOutputName), []() -> Result {
            return Result(std::make_unique<hal::AudioOutputBackend>(
                std::string(kLinuxAlsaAudioOutputName),
                std::make_unique<LinuxAlsaAudioOutput>()));
          });
      !s.ok()) {
    return s;
  }

#if defined(YACUT_HAS_LINUX_HW_CODEC)
#include "yacut/ffmpeg/hw_video_encoder.hpp"
#include "yacut/ffmpeg/linux_hw_video_decoder.hpp"
#endif
#if defined(YACUT_HAS_VULKAN)
#include "yacut/platform/vulkan/vulkan_renderer.hpp"
#endif

namespace yacut::platform::linux_platform {

core::Status register_linux_backends(core::BackendRegistry& registry) {
  using core::BackendKind;
  using Result = core::Expected<std::unique_ptr<core::Backend>>;

  if (const core::Status s = registry.register_backend(
          BackendKind::audio_device, std::string(kLinuxAlsaAudioOutputName), []() -> Result {
            return Result(std::make_unique<hal::AudioOutputBackend>(
                std::string(kLinuxAlsaAudioOutputName),
                std::make_unique<LinuxAlsaAudioOutput>()));
          });
      !s.ok()) {
    return s;
  }

#if defined(YACUT_HAS_LINUX_HW_CODEC)
  if (ffmpeg::probe_linux_hw_decoder_capabilities().available) {
    if (const core::Status s = registry.register_backend(
            BackendKind::decoder, std::string(ffmpeg::kLinuxHwVideoDecoderName), []() -> Result {
              return Result(std::make_unique<hal::VideoDecoderBackend>(
                  std::string(ffmpeg::kLinuxHwVideoDecoderName),
                  std::make_unique<ffmpeg::FFmpegLinuxHwVideoDecoder>()));
            });
        !s.ok()) {
      return s;
    }
  }
  if (const core::Status s = registry.register_backend(
          BackendKind::encoder, std::string(ffmpeg::kFFmpegHwVideoEncoderName), []() -> Result {
            return Result(std::make_unique<hal::VideoEncoderBackend>(
                std::string(ffmpeg::kFFmpegHwVideoEncoderName),
                std::make_unique<ffmpeg::FFmpegHwVideoEncoder>()));
          });
      !s.ok()) {
    return s;
  }
#endif

#if defined(YACUT_HAS_VULKAN)
  if (const core::Status s = registry.register_backend(
          BackendKind::renderer, std::string(vulkan::kVulkanRendererName), []() -> Result {
            vulkan::VulkanContextOptions opts;
            opts.enable_swapchain = false;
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

  (void)registry;
  return {};
}

}  // namespace yacut::platform::linux_platform
