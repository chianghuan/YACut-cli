// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 运行平台的内存档位（编译期判定）。
//
// 用途：给「与单帧字节成正比」的内存预算一个按平台区分的默认值。
// 桌面端（Windows / macOS / Linux）可用内存充裕，可以给倒放窗口多留一些；
// 移动端（iOS / Android）内存受限，保持保守档位。
//
// 这里刻意只做编译期判定：同一份代码在不同目标上构建即得到不同档位，
// 不引入平台运行时依赖，也不影响单测（测试默认跑在桌面档位）。

#include <cstdint>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace yacut::core {

enum class MemoryProfile : std::uint8_t {
  desktop = 0,
  mobile = 1,
};

constexpr MemoryProfile memory_profile() noexcept {
#if defined(__ANDROID__) || defined(__OHOS__) || (defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE)
  return MemoryProfile::mobile;
#else
  return MemoryProfile::desktop;
#endif
}

}  // namespace yacut::core
