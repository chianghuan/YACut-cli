// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/windows/windows_backends.hpp"

#include <memory>
#include <string>

#include "yacut/hal/audio_decoder.hpp"
#include "yacut/hal/audio_encoder.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/hal/video_decoder.hpp"
#include "yacut/hal/video_encoder.hpp"
#if defined(YACUT_HAS_D3D11VA_DECODER)
#include "yacut/ffmpeg/d3d11va_video_decoder.hpp"
#include "yacut/ffmpeg/hw_video_encoder.hpp"
#endif
#if defined(YACUT_HAS_VULKAN)
#include "yacut/platform/vulkan/vulkan_renderer.hpp"
#endif
#include "yacut/platform/windows/mf_audio_decoder.hpp"
#include "yacut/platform/windows/mf_audio_encoder.hpp"
#include "yacut/platform/windows/wic_image_decoder.hpp"
#include "yacut/platform/windows/wic_image_encoder.hpp"

namespace yacut::platform::windows {

core::Status register_windows_backends(core::BackendRegistry& registry) {
  using core::BackendKind;
  using Result = core::Expected<std::unique_ptr<core::Backend>>;

  if (const core::Status s = registry.register_backend(
          BackendKind::image_decoder, std::string(kWicImageDecoderName),
          []() -> Result { return Result(std::make_unique<WicImageDecoder>()); });
      !s.ok()) {
    return s;
  }
  if (const core::Status s = registry.register_backend(
          BackendKind::image_encoder, std::string(kWicImageEncoderName),
          []() -> Result { return Result(std::make_unique<WicImageEncoder>()); });
      !s.ok()) {
    return s;
  }
  if (const core::Status s = registry.register_backend(
          BackendKind::audio_decoder, std::string(kWindowsMfAudioDecoderName), []() -> Result {
            return Result(std::make_unique<hal::AudioDecoderBackend>(
                std::string(kWindowsMfAudioDecoderName), std::make_unique<MfAudioDecoder>()));
          });
      !s.ok()) {
    return s;
  }
  if (const core::Status s = registry.register_backend(
          BackendKind::audio_encoder, std::string(kWindowsMfAudioEncoderName), []() -> Result {
            return Result(std::make_unique<hal::AudioEncoderBackend>(
                std::string(kWindowsMfAudioEncoderName), std::make_unique<MfAudioEncoder>()));
          });
      !s.ok()) {
    return s;
  }

#if defined(YACUT_HAS_D3D11VA_DECODER)
  if (ffmpeg::probe_d3d11va_capabilities().available) {
    if (const core::Status s = registry.register_backend(
            BackendKind::decoder, std::string(ffmpeg::kD3D11VAVideoDecoderName), []() -> Result {
              return Result(std::make_unique<hal::VideoDecoderBackend>(
                  std::string(ffmpeg::kD3D11VAVideoDecoderName),
                  std::make_unique<ffmpeg::FFmpegD3D11VAVideoDecoder>()));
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
            // 乐观协商 Win32 Surface / SwapChain 扩展：有显示服务时一次建好即支持后续热挂窗口；
            // 无头/无显示服务环境自动降级为纯离屏 Vulkan 计算与渲染设备。
            vulkan::VulkanContextOptions opts;
            opts.optional_instance_extensions = {
                "VK_KHR_surface", "VK_KHR_win32_surface", "VK_EXT_swapchain_colorspace"};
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

}  // namespace yacut::platform::windows
