// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Apple 内部零拷贝载体：由 VideoToolboxVideoDecoder 产出、MetalGpuContext 消费。
// 仅限 src/yacut/platform/apple/ 内部包含。

#include <CoreVideo/CoreVideo.h>

namespace yacut::platform::apple {

struct CvPixelBufferBox {
  CVPixelBufferRef pixel_buffer = nullptr;
};

}  // namespace yacut::platform::apple
