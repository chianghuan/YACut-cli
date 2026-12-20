// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <chrono>
#include <cstdlib>

namespace yacut::core {

// 诊断开关：打印 token 请求时刻、解码产出时刻与上屏时刻，供拖动/播放对账。
inline bool trace_pts_enabled() noexcept {
  static const bool enabled = [] {
    const char* env = std::getenv("YACUT_TRACE_PTS");
    return env != nullptr && env[0] != '\0' && env[0] != '0';
  }();
  return enabled;
}

// 诊断开关：打印 scrub 拖动解码模式、重定位与落点信息。
inline bool trace_scrub_enabled() noexcept {
  static const bool enabled = [] {
    const char* env = std::getenv("YACUT_TRACE_SCRUB");
    return env != nullptr && env[0] != '\0' && env[0] != '0';
  }();
  return enabled;
}

// 跨 TU 共享时基的墙钟毫秒，用于把同一 token 的各阶段诊断日志串到同一时间轴上。
inline double trace_elapsed_ms() noexcept {
  static const auto origin = std::chrono::steady_clock::now();
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - origin)
      .count();
}

}  // namespace yacut::core
