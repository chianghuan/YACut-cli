// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/apple/apple_backends.hpp"

#include <memory>
#include <string>

#include "yacut/hal/audio_decoder.hpp"
#include "yacut/hal/audio_encoder.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/hal/video_decoder.hpp"
#include "yacut/hal/video_encoder.hpp"
#include "yacut/platform/apple/audiotoolbox_audio_decoder.hpp"
#include "yacut/platform/apple/audiotoolbox_audio_encoder.hpp"
#include "yacut/platform/apple/imageio_image_decoder.hpp"
#include "yacut/platform/apple/imageio_image_encoder.hpp"
#include "yacut/platform/apple/metal_renderer.hpp"
#include "yacut/platform/apple/videotoolbox_decoder.hpp"
#include "yacut/platform/apple/videotoolbox_encoder.hpp"

namespace yacut::platform::apple {

core::Status register_apple_backends(core::BackendRegistry& registry) {
  using core::BackendKind;
  using Result = core::Expected<std::unique_ptr<core::Backend>>;

  if (const core::Status s = registry.register_backend(
          BackendKind::decoder, std::string(kVideoToolboxDecoderName), []() -> Result {
            return Result(std::make_unique<hal::VideoDecoderBackend>(
                std::string(kVideoToolboxDecoderName),
                std::make_unique<VideoToolboxVideoDecoder>()));
          });
      !s.ok()) {
    return s;
  }

  if (const core::Status s = registry.register_backend(
          BackendKind::encoder, std::string(kVideoToolboxEncoderName), []() -> Result {
            return Result(std::make_unique<hal::VideoEncoderBackend>(
                std::string(kVideoToolboxEncoderName),
                std::make_unique<VideoToolboxVideoEncoder>()));
          });
      !s.ok()) {
    return s;
  }

  if (const core::Status s = registry.register_backend(
          BackendKind::image_decoder, std::string(kImageIOImageDecoderName),
          []() -> Result { return Result(std::make_unique<ImageIOImageDecoder>()); });
      !s.ok()) {
    return s;
  }

  if (const core::Status s = registry.register_backend(
          BackendKind::image_encoder, std::string(kImageIOImageEncoderName),
          []() -> Result { return Result(std::make_unique<ImageIOImageEncoder>()); });
      !s.ok()) {
    return s;
  }

  if (const core::Status s = registry.register_backend(
          BackendKind::audio_decoder, std::string(kAudioToolboxAudioDecoderName), []() -> Result {
            return Result(std::make_unique<hal::AudioDecoderBackend>(
                std::string(kAudioToolboxAudioDecoderName),
                std::make_unique<AudioToolboxAudioDecoder>()));
          });
      !s.ok()) {
    return s;
  }

  if (const core::Status s = registry.register_backend(
          BackendKind::audio_encoder, std::string(kAudioToolboxAudioEncoderName), []() -> Result {
            return Result(std::make_unique<hal::AudioEncoderBackend>(
                std::string(kAudioToolboxAudioEncoderName),
                std::make_unique<AudioToolboxAudioEncoder>()));
          });
      !s.ok()) {
    return s;
  }

  return registry.register_backend(
      BackendKind::renderer, std::string(kAppleMetalRendererName), []() -> Result {
        auto renderer = std::make_shared<MetalRenderer>();
        if (!renderer->valid()) {
          return core::ErrorCode::backend_creation_failed;
        }
        return Result(std::make_unique<hal::RendererBackend>(
            std::string(kAppleMetalRendererName), std::move(renderer)));
      });
}

}  // namespace yacut::platform::apple
