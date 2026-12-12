// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/windows/windows_backends.hpp"

#include <memory>
#include <string>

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
  return registry.register_backend(
      BackendKind::image_encoder, std::string(kWicImageEncoderName),
      []() -> Result { return Result(std::make_unique<WicImageEncoder>()); });
}

}  // namespace yacut::platform::windows
