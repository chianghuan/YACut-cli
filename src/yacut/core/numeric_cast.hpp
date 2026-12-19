// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 无 UB 数值窄化辅助：避免不可信 JSON / Lua 脚本的 double 超出 FLT_MAX 时触发
// UBSan (-fsanitize=float-cast-overflow)。

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>

namespace yacut::core {

inline std::optional<float> try_double_to_float(double v) noexcept {
  constexpr double kMaxFloat = static_cast<double>(std::numeric_limits<float>::max());
  if (!std::isfinite(v) || std::fabs(v) > kMaxFloat) {
    return std::nullopt;
  }
  return static_cast<float>(v);
}

inline float clamp_double_to_float(double v) noexcept {
  if (!std::isfinite(v)) {
    return 0.0F;
  }
  constexpr double kMaxFloat = static_cast<double>(std::numeric_limits<float>::max());
  return static_cast<float>(std::clamp(v, -kMaxFloat, kMaxFloat));
}

}  // namespace yacut::core
