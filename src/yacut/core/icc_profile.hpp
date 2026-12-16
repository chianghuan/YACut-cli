// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 无外部依赖的 ICC v2/v4 RGB Matrix-Shaper 色彩配置文件解析与 BGRA8 转换：
// - 支持标准 RGB / PCS XYZ 配置文件（rXYZ / gXYZ / bXYZ + rTRC / gTRC / bTRC）；
// - 支持 curv（恒等 / 单值 u8Fixed8 gamma / 16-bit 线性插值 LUT）与 para（Type 0–4）；
// - 通过 Bradford 色度适应矩阵（D50 → D65）与 XYZ_D65 → Linear sRGB 合成单次 3×3 线性矩阵；
// - 供无系统 ICC 引擎的跨平台软解码（Linux / Windows / Android / Headless）准确还原 Display P3 / AdobeRGB 图片。

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace yacut::core::icc {

struct IccRgbProfile {
  // 预计算各通道 8-bit 码值 [0..255] → ICC 线性光 [0, 1] 的 TRC 查找表。
  std::array<float, 256> r_lut{};
  std::array<float, 256> g_lut{};
  std::array<float, 256> b_lut{};

  // 合成 3×3 矩阵：ICC 线性 RGB → PCS XYZ (D50) → Bradford (D50→D65) → Linear sRGB / BT.709。
  // 行主序：out[row] = sum_col(rgb_to_linear_srgb[row][col] * in[col])。
  float rgb_to_linear_srgb[3][3] = {
      {1.0F, 0.0F, 0.0F},
      {0.0F, 1.0F, 0.0F},
      {0.0F, 0.0F, 1.0F},
  };

  bool valid = false;
};

// 解析 ICC v2/v4 RGB Matrix-Shaper 配置文件；畸形、截断或非 RGB/XYZ 配置文件返回 std::nullopt。
std::optional<IccRgbProfile> parse_rgb_icc_profile(std::span<const std::uint8_t> data) noexcept;

// 判定配置文件是否等效于标准 sRGB（允许跳过像素转换走快速直通路径）。
bool is_effectively_srgb(const IccRgbProfile& profile) noexcept;

// 将 BGRA8 像素缓冲原地从指定 ICC 色彩空间转换至标准 sRGB / BT.709。
// preserve_straight_alpha 为 true 时保持直通 Alpha 原样不动；为 false 时按预乘 Alpha 拆乘/回乘。
void apply_icc_to_bgra8(std::uint8_t* bgra, std::size_t pixel_count, const IccRgbProfile& profile,
                        bool preserve_straight_alpha = true) noexcept;

}  // namespace yacut::core::icc
