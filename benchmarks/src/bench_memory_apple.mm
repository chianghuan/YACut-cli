// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "bench_memory.hpp"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

namespace yacut::bench {
namespace {

id<MTLDevice> bench_metal_device() noexcept {
  static id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
  return dev;
}

}  // namespace

double sample_apple_metal_gpu_alloc_mb() noexcept {
  @autoreleasepool {
    id<MTLDevice> dev = bench_metal_device();
    if (dev == nil) {
      return -1.0;
    }
    return static_cast<double>([dev currentAllocatedSize]) / (1024.0 * 1024.0);
  }
}

std::string detect_apple_metal_gpu_name() {
  @autoreleasepool {
    id<MTLDevice> dev = bench_metal_device();
    if (dev == nil || dev.name == nil) {
      return "Apple Metal GPU";
    }
    return std::string([dev.name UTF8String]);
  }
}

}  // namespace yacut::bench
