// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 有理数帧率与精确帧时刻计算。
//
// 精度约定：
// 1. 帧时刻按「帧独立」计算：t(n) = floor(n * den * 1e9 / num)，绝不用截断后的
//    帧间隔累加。30fps 若按 33'333'333ns 累加，10s 处会短 100ns，边界处选到上一帧。
// 2. int64 纳秒的表示范围约 ±292 年，远超任何时间线；计算用商余分解，
//    避免 index * 1e9 这类会提前溢出的中间值。

#include <cassert>
#include <chrono>
#include <cstdint>

namespace yacut::core {

// 有理数帧率：精确表达 30/1、60/1 及 24000/1001 (23.976)、30000/1001 (29.97)、60000/1001 (59.94)。
struct RationalFps {
  std::uint32_t num = 30;
  std::uint32_t den = 1;

  constexpr RationalFps() noexcept = default;
  constexpr RationalFps(std::uint32_t numerator, std::uint32_t denominator = 1) noexcept
      : num(numerator), den(denominator) {}

  constexpr bool valid() const noexcept { return num > 0 && den > 0; }
  friend constexpr bool operator==(const RationalFps&, const RationalFps&) noexcept = default;

  // 第 frame_index 个 token 对应的时间线时刻：floor(frame_index * den * 1e9 / num)。
  // 先取整秒部分，再处理余数，避免中间乘积溢出。
  constexpr std::chrono::nanoseconds timestamp(std::uint64_t frame_index) const noexcept {
    assert(valid());
    const std::uint64_t scaled = frame_index * den;
    const std::uint64_t whole = scaled / num;
    const std::uint64_t remainder = scaled % num;
    const std::uint64_t ns =
        whole * 1'000'000'000ULL + (remainder * 1'000'000'000ULL) / num;
    return std::chrono::nanoseconds{static_cast<std::chrono::nanoseconds::rep>(ns)};
  }

  // 名义帧间隔：用于 deadline 预算、warmup 步进与播放节拍。
  constexpr std::chrono::nanoseconds frame_interval() const noexcept { return timestamp(1); }

  static constexpr RationalFps fps_24() noexcept { return {24, 1}; }
  static constexpr RationalFps fps_25() noexcept { return {25, 1}; }
  static constexpr RationalFps fps_30() noexcept { return {30, 1}; }
  static constexpr RationalFps fps_50() noexcept { return {50, 1}; }
  static constexpr RationalFps fps_60() noexcept { return {60, 1}; }
  static constexpr RationalFps ntsc_23_976() noexcept { return {24000, 1001}; }
  static constexpr RationalFps ntsc_29_97() noexcept { return {30000, 1001}; }
  static constexpr RationalFps ntsc_59_94() noexcept { return {60000, 1001}; }
};

}  // namespace yacut::core
