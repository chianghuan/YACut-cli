// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 跨后端（Metal / Vulkan / CPU）色彩数学单一事实源（SSOT）：
// - YUV ↔ RGB 浮点与 Q13 定点矩阵（BT.601 / BT.709 / BT.2020 NCL × Limited / Full）；
// - D65 CIE xy 原色 3×3 线性色域转换矩阵（BT.601 / BT.709 / Display P3 / BT.2020）；
// - 精确区分 sRGB 与 BT.709 的 EOTF / OETF 曲线（及 CPU 侧 1D LUT 加速）。

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#include "yacut/core/simd/pixel_kernels.hpp"
#include "yacut/hal/media_info.hpp"

namespace yacut::core::color_math {

// 与 GPU Shader 共享的传递函数编码值。
enum TransferCode : std::uint32_t {
  kTransferLinear = 0U,
  kTransferBt709 = 1U,
  kTransferSrgb = 2U,
};

inline constexpr std::uint32_t transfer_code(hal::TransferFunction tf) noexcept {
  switch (tf) {
    case hal::TransferFunction::linear:
      return kTransferLinear;
    case hal::TransferFunction::srgb:
      return kTransferSrgb;
    case hal::TransferFunction::sdr:
    case hal::TransferFunction::unspecified:
    case hal::TransferFunction::pq:
    case hal::TransferFunction::hlg:
      return kTransferBt709;
  }
  return kTransferBt709;
}

// ─── 精确 EOTF / OETF ───

inline float srgb_to_linear(float v) noexcept {
  const float c = std::clamp(v, 0.0F, 1.0F);
  return (c <= 0.04045F) ? (c / 12.92F) : std::pow((c + 0.055F) / 1.055F, 2.4F);
}

inline float linear_to_srgb(float v) noexcept {
  const float c = std::clamp(v, 0.0F, 1.0F);
  return (c <= 0.0031308F) ? (c * 12.92F) : (1.055F * std::pow(c, 1.0F / 2.4F) - 0.055F);
}

// Rec. ITU-R BT.709-6 精确分段传递函数（与 sRGB 的 0.04045 / 2.4 区分）。
inline float bt709_to_linear(float v) noexcept {
  const float c = std::clamp(v, 0.0F, 1.0F);
  return (c < 0.081F) ? (c / 4.5F) : std::pow((c + 0.099F) / 1.099F, 1.0F / 0.45F);
}

inline float linear_to_bt709(float v) noexcept {
  const float c = std::clamp(v, 0.0F, 1.0F);
  return (c < 0.018F) ? (c * 4.5F) : (1.099F * std::pow(c, 0.45F) - 0.099F);
}

inline float to_linear(float v, std::uint32_t code) noexcept {
  if (code == kTransferLinear) return v;
  if (code == kTransferSrgb) return srgb_to_linear(v);
  return bt709_to_linear(v);
}

inline float from_linear(float v, std::uint32_t code) noexcept {
  if (code == kTransferLinear) return v;
  if (code == kTransferSrgb) return linear_to_srgb(v);
  return linear_to_bt709(v);
}

// ─── CPU 1D LUT 加速表（懒初始化，线程安全）───

struct TransferLuts {
  std::array<float, 256> u8_to_linear_srgb{};
  std::array<float, 256> u8_to_linear_bt709{};
  std::array<std::uint8_t, 4096> linear_to_u8_srgb{};
  std::array<std::uint8_t, 4096> linear_to_u8_bt709{};
};

inline const TransferLuts& transfer_luts() noexcept {
  static const TransferLuts kLuts = [] {
    TransferLuts luts;
    for (std::size_t i = 0; i < 256; ++i) {
      const float v = static_cast<float>(i) / 255.0F;
      luts.u8_to_linear_srgb[i] = srgb_to_linear(v);
      luts.u8_to_linear_bt709[i] = bt709_to_linear(v);
    }
    for (std::size_t i = 0; i < 4096; ++i) {
      const float v = static_cast<float>(i) / 4095.0F;
      luts.linear_to_u8_srgb[i] =
          static_cast<std::uint8_t>(std::clamp(std::lround(linear_to_srgb(v) * 255.0F), 0L, 255L));
      luts.linear_to_u8_bt709[i] =
          static_cast<std::uint8_t>(std::clamp(std::lround(linear_to_bt709(v) * 255.0F), 0L, 255L));
    }
    return luts;
  }();
  return kLuts;
}

inline float u8_to_linear_fast(std::uint8_t v, std::uint32_t code) noexcept {
  if (code == kTransferLinear) return static_cast<float>(v) / 255.0F;
  const TransferLuts& luts = transfer_luts();
  return (code == kTransferSrgb) ? luts.u8_to_linear_srgb[v] : luts.u8_to_linear_bt709[v];
}

inline std::uint8_t linear_to_u8_fast(float v, std::uint32_t code) noexcept {
  const float c = std::clamp(v, 0.0F, 1.0F);
  if (code == kTransferLinear) {
    return static_cast<std::uint8_t>(c * 255.0F + 0.5F);
  }
  const auto idx = static_cast<std::size_t>(c * 4095.0F + 0.5F);
  const TransferLuts& luts = transfer_luts();
  return (code == kTransferSrgb) ? luts.linear_to_u8_srgb[idx] : luts.linear_to_u8_bt709[idx];
}

// ─── YUV ↔ RGB 系数（BT.601 / BT.709 / BT.2020 NCL × Limited / Full）───

struct LumaWeights {
  float kr = 0.2126F;
  float kg = 0.7152F;
  float kb = 0.0722F;
};

inline constexpr LumaWeights luma_weights_for_matrix(hal::MatrixCoefficients matrix) noexcept {
  if (matrix == hal::MatrixCoefficients::bt601) {
    return {0.2990F, 0.5870F, 0.1140F};
  }
  if (matrix == hal::MatrixCoefficients::bt2020_ncl) {
    return {0.2627F, 0.6780F, 0.0593F};
  }
  return {0.2126F, 0.7152F, 0.0722F};
}

struct YuvToRgbCoeffs {
  float y_offset = 16.0F / 255.0F;
  float y_scale = 255.0F / 219.0F;
  float r_v = 1.5748F;
  float g_u = -0.187324F;
  float g_v = -0.468124F;
  float b_u = 1.8556F;
  float chroma_scale = 255.0F / 224.0F;
};

inline constexpr YuvToRgbCoeffs yuv_to_rgb_coeffs(hal::MatrixCoefficients matrix,
                                                  hal::ColorRange range) noexcept {
  YuvToRgbCoeffs c{};
  const bool full_range = (range == hal::ColorRange::full);
  c.y_offset = full_range ? 0.0F : (16.0F / 255.0F);
  c.y_scale = full_range ? 1.0F : (255.0F / 219.0F);
  c.chroma_scale = full_range ? 1.0F : (255.0F / 224.0F);

  const LumaWeights w = luma_weights_for_matrix(matrix);
  c.r_v = 2.0F * (1.0F - w.kr);
  c.b_u = 2.0F * (1.0F - w.kb);
  c.g_u = -2.0F * w.kb * (1.0F - w.kb) / w.kg;
  c.g_v = -2.0F * w.kr * (1.0F - w.kr) / w.kg;
  return c;
}

struct RgbToYuvCoeffs {
  float y_offset = 16.0F / 255.0F;
  float y_scale = 219.0F / 255.0F;
  float uv_offset = 128.0F / 255.0F;
  float uv_scale = 224.0F / 255.0F;
  float kr = 0.2126F;
  float kg = 0.7152F;
  float kb = 0.0722F;
};

inline constexpr RgbToYuvCoeffs rgb_to_yuv_coeffs(hal::MatrixCoefficients matrix,
                                                  hal::ColorRange range) noexcept {
  RgbToYuvCoeffs c{};
  const bool full_range = (range == hal::ColorRange::full);
  c.y_offset = full_range ? 0.0F : (16.0F / 255.0F);
  c.y_scale = full_range ? 1.0F : (219.0F / 255.0F);
  c.uv_offset = 128.0F / 255.0F;
  c.uv_scale = full_range ? 1.0F : (224.0F / 255.0F);
  const LumaWeights w = luma_weights_for_matrix(matrix);
  c.kr = w.kr;
  c.kg = w.kg;
  c.kb = w.kb;
  return c;
}

inline simd::IntMatrixQ13 yuv_to_rgb_q13(hal::MatrixCoefficients matrix,
                                         hal::ColorRange range) noexcept {
  const bool full_range = (range == hal::ColorRange::full);
  const YuvToRgbCoeffs f = yuv_to_rgb_coeffs(matrix, range);
  constexpr float kQ13 = 8192.0F;
  simd::IntMatrixQ13 m{};
  m.y_offset = full_range ? 0 : 16;
  m.y_scale = static_cast<std::int16_t>(std::lround(f.y_scale * kQ13));
  m.r_v = static_cast<std::int16_t>(std::lround(f.r_v * f.chroma_scale * kQ13));
  m.g_u = static_cast<std::int16_t>(std::lround(f.g_u * f.chroma_scale * kQ13));
  m.g_v = static_cast<std::int16_t>(std::lround(f.g_v * f.chroma_scale * kQ13));
  m.b_u = static_cast<std::int16_t>(std::lround(f.b_u * f.chroma_scale * kQ13));
  return m;
}

// ─── D65 CIE xy 原色 3×3 线性色域矩阵 ───

struct Mat3 {
  float m[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
};

struct PrimaryXy {
  double rx, ry, gx, gy, bx, by;
};

inline constexpr PrimaryXy primary_xy(hal::ColorPrimaries p) noexcept {
  switch (p) {
    case hal::ColorPrimaries::bt601:
      return {0.630, 0.340, 0.310, 0.595, 0.155, 0.070};
    case hal::ColorPrimaries::display_p3:
      return {0.680, 0.320, 0.265, 0.690, 0.150, 0.060};
    case hal::ColorPrimaries::bt2020:
      return {0.708, 0.292, 0.170, 0.797, 0.131, 0.046};
    case hal::ColorPrimaries::bt709:
    case hal::ColorPrimaries::unspecified:
      return {0.640, 0.330, 0.300, 0.600, 0.150, 0.060};
  }
  return {0.640, 0.330, 0.300, 0.600, 0.150, 0.060};
}

inline void invert_3x3(const double a[3][3], double inv[3][3]) noexcept {
  const double c00 = a[1][1] * a[2][2] - a[1][2] * a[2][1];
  const double c01 = -(a[1][0] * a[2][2] - a[1][2] * a[2][0]);
  const double c02 = a[1][0] * a[2][1] - a[1][1] * a[2][0];
  const double c10 = -(a[0][1] * a[2][2] - a[0][2] * a[2][1]);
  const double c11 = a[0][0] * a[2][2] - a[0][2] * a[2][0];
  const double c12 = -(a[0][0] * a[2][1] - a[0][1] * a[2][0]);
  const double c20 = a[0][1] * a[1][2] - a[0][2] * a[1][1];
  const double c21 = -(a[0][0] * a[1][2] - a[0][2] * a[1][0]);
  const double c22 = a[0][0] * a[1][1] - a[0][1] * a[1][0];
  const double det = a[0][0] * c00 + a[0][1] * c01 + a[0][2] * c02;
  const double id = (det != 0.0) ? (1.0 / det) : 1.0;
  inv[0][0] = c00 * id;
  inv[0][1] = c10 * id;
  inv[0][2] = c20 * id;
  inv[1][0] = c01 * id;
  inv[1][1] = c11 * id;
  inv[1][2] = c21 * id;
  inv[2][0] = c02 * id;
  inv[2][1] = c12 * id;
  inv[2][2] = c22 * id;
}

inline void rgb_to_xyz_d65(const PrimaryXy& p, double out[3][3]) noexcept {
  constexpr double kWx = 0.3127;
  constexpr double kWy = 0.3290;
  const double white[3] = {kWx / kWy, 1.0, (1.0 - kWx - kWy) / kWy};
  const double base[3][3] = {
      {p.rx / p.ry, p.gx / p.gy, p.bx / p.by},
      {1.0, 1.0, 1.0},
      {(1.0 - p.rx - p.ry) / p.ry, (1.0 - p.gx - p.gy) / p.gy, (1.0 - p.bx - p.by) / p.by},
  };
  double inv[3][3]{};
  invert_3x3(base, inv);
  double s[3]{};
  for (int i = 0; i < 3; ++i) {
    s[i] = inv[i][0] * white[0] + inv[i][1] * white[1] + inv[i][2] * white[2];
  }
  for (int r = 0; r < 3; ++r) {
    for (int c = 0; c < 3; ++c) {
      out[r][c] = base[r][c] * s[c];
    }
  }
}

inline hal::ColorPrimaries effective_primaries(hal::ColorPrimaries p) noexcept {
  return (p == hal::ColorPrimaries::unspecified) ? hal::ColorPrimaries::bt709 : p;
}

inline Mat3 gamut_matrix(hal::ColorPrimaries src, hal::ColorPrimaries dst) noexcept {
  const hal::ColorPrimaries sp = effective_primaries(src);
  const hal::ColorPrimaries dp = effective_primaries(dst);
  if (sp == dp) {
    return {};
  }
  double s2x[3][3]{};
  double d2x[3][3]{};
  double x2d[3][3]{};
  rgb_to_xyz_d65(primary_xy(sp), s2x);
  rgb_to_xyz_d65(primary_xy(dp), d2x);
  invert_3x3(d2x, x2d);
  Mat3 res{};
  for (int r = 0; r < 3; ++r) {
    for (int c = 0; c < 3; ++c) {
      res.m[r][c] = static_cast<float>(x2d[r][0] * s2x[0][c] + x2d[r][1] * s2x[1][c] +
                                       x2d[r][2] * s2x[2][c]);
    }
  }
  return res;
}

}  // namespace yacut::core::color_math
