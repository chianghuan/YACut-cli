// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// MetalTextureStorage 内部共享定义（仅供 src/yacut/platform/apple/*.mm 使用，
// 含 CoreVideo / Metal Objective-C 类型，纯 C++ 编译单元不可包含）。
//
// 公有继承 hal::GpuTexture，池中统一存 hal::to_texture_payload(storage)，确保
// FrameRef::as<hal::GpuTexture>()、MetalGpuContext::plane_texture() 与
// MetalGpuContext::readback() 在所有 Metal 渲染子模块间严格同型、零 UB。

#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "yacut/core/runtime/frame_ref.hpp"
#include "yacut/hal/renderer.hpp"

namespace yacut::platform::apple {

struct MetalTextureStorage : hal::GpuTexture {
  std::size_t plane_count = 0;
  std::array<id<MTLTexture>, 4> planes{nil, nil, nil, nil};
  // 零拷贝 CVPixelBuffer 导入时持有 CVMetalTextureRef，复位/归还池时显式 CFRelease。
  std::array<CVMetalTextureRef, 2> cv_textures{nullptr, nullptr};
  // 仅 cpu_buffer 形态（导出/抓帧/单测）使用；native_texture 形态下为空。
  std::vector<std::uint8_t> cpu_pixels;
  core::FrameRef owner;

  void release_cv_textures() noexcept {
    for (CVMetalTextureRef& ref : cv_textures) {
      if (ref != nullptr) {
        CFRelease(ref);
        ref = nullptr;
      }
    }
  }

  ~MetalTextureStorage() {
    release_cv_textures();
    for (std::size_t i = 0; i < planes.size(); ++i) {
      planes[i] = nil;
    }
  }
};

}  // namespace yacut::platform::apple
