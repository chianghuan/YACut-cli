// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 跨后端（Metal / Vulkan / CPU）色彩数学单一事实源（SSOT）：
// - YUV ↔ RGB 浮点（8-bit / 10-bit LSB / P010 MSB）与 Q13 定点矩阵（BT.601 / BT.709 / BT.2020 NCL × Limited / Full）；
// - D65 CIE xy 原色 3×3 线性色域转换矩阵（BT.601 / BT.709 / Display P3 / BT.2020）与亮度保持软色域裁剪；
// - 精确区分 Linear / BT.709 / sRGB / PQ (ST 2084) / HLG (ARIB STD-B67 + BT.2100 OOTF) 传递函数；
// - ITU-R BT.2390 EETF HDR → SDR 色调映射（以 ITU-R BT.2408 203 nits 为 SDR 漫反射白基准）。

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "yacut/core/simd/pixel_kernels.hpp"
#include "yacut/core/video_types.hpp"

namespace yacut::core::color_math {

// 与 GPU Shader 共享的传递函数编码值（3-bit，范围 0..7）。
inline constexpr std::uint32_t kTransferLinear = 0U;
inline constexpr std::uint32_t kTransferBt709 = 1U;
inline constexpr std::uint32_t kTransferSrgb = 2U;
inline constexpr std::uint32_t kTransferPq = 3U;
inline constexpr std::uint32_t kTransferHlg = 4U;

inline constexpr bool is_hdr_transfer_code(std::uint32_t code) noexcept {
  return code == kTransferPq || code == kTransferHlg;
}

inline constexpr std::uint32_t transfer_code(TransferFunction tf) noexcept {
  switch (tf) {
    case TransferFunction::linear:
      return kTransferLinear;
    case TransferFunction::srgb:
      return kTransferSrgb;
    case TransferFunction::pq:
      return kTransferPq;
    case TransferFunction::hlg:
      return kTransferHlg;
    case TransferFunction::sdr:
    case TransferFunction::unspecified:
    default:
      return kTransferBt709;
  }
}

// ITU-R BT.2408 SDR 漫反射白基准亮度（nits）。
inline constexpr float kSdrReferenceWhiteNits = 203.0F;
inline constexpr float kPqMaxNits = 10000.0F;
inline constexpr float kHlgNominalPeakNits = 1000.0F;

inline float effective_hdr_peak_nits(TransferFunction tf,
                                     const std::optional<HdrStaticMetadata>& meta) noexcept {
  if (tf == TransferFunction::hlg) {
    return kHlgNominalPeakNits;
  }
  if (meta.has_value()) {
    if (meta->max_content_light_level > kSdrReferenceWhiteNits &&
        meta->max_content_light_level <= kPqMaxNits) {
      return meta->max_content_light_level;
    }
    if (meta->mastering_max_luminance > kSdrReferenceWhiteNits &&
        meta->mastering_max_luminance <= kPqMaxNits) {
      return meta->mastering_max_luminance;
    }
  }
  return 1000.0F;
}

// ─── 精确 EOTF / OETF（SDR + PQ + HLG）───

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

// SMPTE ST 2084 (PQ) EOTF：非线性的 PQ 码值 [0, 1] → 物理显示亮度 [0, 10000] nits。
inline float pq_to_nits(float v) noexcept {
  constexpr float kM1 = 2610.0F / 16384.0F;
  constexpr float kM2 = 2523.0F / 4096.0F * 128.0F;
  constexpr float kC1 = 3424.0F / 4096.0F;
  constexpr float kC2 = 2413.0F / 4096.0F * 32.0F;
  constexpr float kC3 = 2392.0F / 4096.0F * 32.0F;
  const float c = std::clamp(v, 0.0F, 1.0F);
  if (c <= 0.0F) {
    return 0.0F;
  }
  const float p = std::pow(c, 1.0F / kM2);
  const float num = std::max(p - kC1, 0.0F);
  const float den = std::max(kC2 - kC3 * p, 1e-6F);
  return kPqMaxNits * std::pow(num / den, 1.0F / kM1);
}

// SMPTE ST 2084 (PQ) 逆 EOTF：物理显示亮度 [0, 10000] nits → PQ 码值 [0, 1]。
inline float nits_to_pq(float nits) noexcept {
  constexpr float kM1 = 2610.0F / 16384.0F;
  constexpr float kM2 = 2523.0F / 4096.0F * 128.0F;
  constexpr float kC1 = 3424.0F / 4096.0F;
  constexpr float kC2 = 2413.0F / 4096.0F * 32.0F;
  constexpr float kC3 = 2392.0F / 4096.0F * 32.0F;
  const float y = std::clamp(nits / kPqMaxNits, 0.0F, 1.0F);
  if (y <= 0.0F) {
    return 0.0F;
  }
  const float ym1 = std::pow(y, kM1);
  return std::pow((kC1 + kC2 * ym1) / (1.0F + kC3 * ym1), kM2);
}

// ARIB STD-B67 / ITU-R BT.2100 HLG 逆 OETF：[0, 1] → 场景线性光 [0, 1]。
inline float hlg_oetf_inverse(float v) noexcept {
  constexpr float kA = 0.17883277F;
  constexpr float kB = 0.28466892F;
  constexpr float kC = 0.55991073F;
  const float c = std::clamp(v, 0.0F, 1.0F);
  if (c <= 0.5F) {
    return (c * c) / 3.0F;
  }
  return (std::exp((c - kC) / kA) + kB) / 12.0F;
}

// HLG RGB [0, 1] → 显示线性亮度（nits），含 BT.2100 OOTF（名义 1000 nits，系统 gamma = 1.2）。
// 75% HLG 信号对应 203 nits（符合 ITU-R BT.2408 漫反射白基准）。
inline std::array<float, 3> hlg_rgb_to_nits(float r, float g, float b) noexcept {
  const float sr = hlg_oetf_inverse(r);
  const float sg = hlg_oetf_inverse(g);
  const float sb = hlg_oetf_inverse(b);
  const float ys = 0.2627F * sr + 0.6780F * sg + 0.0593F * sb;
  const float ootf = (ys > 1e-7F) ? (kHlgNominalPeakNits * std::pow(ys, 0.2F)) : 0.0F;
  return {sr * ootf, sg * ootf, sb * ootf};
}

// ITU-R BT.2390 EETF（PQ 感知域 Hermite 软膝映射）：将 [0, src_peak_nits] 映射至 [0, 203] nits。
inline float bt2390_tonemap_nits(float nits, float src_peak_nits) noexcept {
  if (nits <= 0.0F) {
    return 0.0F;
  }
  const float clamped_peak = std::clamp(src_peak_nits, kSdrReferenceWhiteNits, kPqMaxNits);
  if (clamped_peak <= kSdrReferenceWhiteNits + 1.0F) {
    return std::min(nits, kSdrReferenceWhiteNits);
  }
  const float e_src_max = nits_to_pq(clamped_peak);
  const float e_dst_max = nits_to_pq(kSdrReferenceWhiteNits);
  const float e1 = nits_to_pq(nits);
  const float e2 = std::min(e1 / std::max(e_src_max, 1e-6F), 1.0F);
  const float max_lum = e_dst_max / std::max(e_src_max, 1e-6F);
  const float ks = std::max(0.0F, 1.5F * max_lum - 0.5F);
  float e3 = e2;
  if (e2 > ks && ks < 1.0F) {
    const float span = 1.0F - ks;
    const float t = std::clamp((e2 - ks) / span, 0.0F, 1.0F);
    const float t2 = t * t;
    const float t3 = t2 * t;
    e3 = (2.0F * t3 - 3.0F * t2 + 1.0F) * ks + (t3 - 2.0F * t2 + t) * span +
         (-2.0F * t3 + 3.0F * t2) * max_lum;
  }
  const float e4 = std::min(e3 * e_src_max, e_dst_max);
  return std::clamp(pq_to_nits(e4), 0.0F, kSdrReferenceWhiteNits);
}

// HLG 场景线性光 [0, 1] → HLG 信号 [0, 1]（ITU-R BT.2100 OETF）。
inline float hlg_oetf(float e) noexcept {
  constexpr float kA = 0.17883277F;
  constexpr float kB = 0.28466892F;
  constexpr float kC = 0.55991073F;
  e = std::clamp(e, 0.0F, 1.0F);
  if (e <= (1.0F / 12.0F)) {
    return std::sqrt(3.0F * e);
  }
  return kA * std::log(12.0F * e - kB) + kC;
}

// 绝对显示亮度（nits，基准 1000 nits 峰值）→ HLG 信号 RGB [0, 1]（BT.2100 逆 OOTF + OETF）。
inline std::array<float, 3> nits_to_hlg_rgb(float r_nits, float g_nits, float b_nits) noexcept {
  const float dr = std::max(r_nits, 0.0F) / 1000.0F;
  const float dg = std::max(g_nits, 0.0F) / 1000.0F;
  const float db = std::max(b_nits, 0.0F) / 1000.0F;
  const float yd = 0.2627F * dr + 0.6780F * dg + 0.0593F * db;
  if (yd <= 1e-7F) {
    return {0.0F, 0.0F, 0.0F};
  }
  // Forward OOTF: d = ys^(gamma - 1) * s, gamma = 1.2 => yd = ys^1.2 => ys^(-0.2) = yd^(-1/6).
  const float inv_ootf = std::pow(yd, -1.0F / 6.0F);
  return {hlg_oetf(dr * inv_ootf), hlg_oetf(dg * inv_ootf), hlg_oetf(db * inv_ootf)};
}

// HDR（PQ / HLG）→ 线性 HDR 工作空间（以 SDR 参考白 203 nits 为 1.0，保留 >1.0 高光不做 BT.2390 压缩）。
inline std::array<float, 3> hdr_to_hdr_linear_rgb(float r, float g, float b,
                                                  std::uint32_t src_tf) noexcept {
  std::array<float, 3> nits{};
  if (src_tf == kTransferPq) {
    nits = {pq_to_nits(r), pq_to_nits(g), pq_to_nits(b)};
  } else {
    nits = hlg_rgb_to_nits(r, g, b);
  }
  constexpr float kInvWhite = 1.0F / kSdrReferenceWhiteNits;
  return {std::max(nits[0] * kInvWhite, 0.0F), std::max(nits[1] * kInvWhite, 0.0F),
          std::max(nits[2] * kInvWhite, 0.0F)};
}

// HDR（PQ / HLG）→ SDR 线性光 [0, 1]（MaxRGB BT.2390，保色相且避免通道硬截断偏色）。
inline std::array<float, 3> hdr_to_sdr_linear_rgb(float r, float g, float b, std::uint32_t src_tf,
                                                  float src_peak_nits) noexcept {
  std::array<float, 3> nits{};
  if (src_tf == kTransferPq) {
    nits = {pq_to_nits(r), pq_to_nits(g), pq_to_nits(b)};
  } else {
    nits = hlg_rgb_to_nits(r, g, b);
  }
  const float peak_ch = std::max({nits[0], nits[1], nits[2]});
  if (peak_ch <= 1e-6F) {
    return {0.0F, 0.0F, 0.0F};
  }
  const float mapped_nits = bt2390_tonemap_nits(peak_ch, src_peak_nits);
  const float scale = (mapped_nits / peak_ch) / kSdrReferenceWhiteNits;
  return {std::clamp(nits[0] * scale, 0.0F, 1.0F), std::clamp(nits[1] * scale, 0.0F, 1.0F),
          std::clamp(nits[2] * scale, 0.0F, 1.0F)};
}

// 亮度保持的色域软裁剪（避免 BT.2020 → BT.709 矩阵产生负通道硬截断导致的色相/亮度突变）。
inline std::array<float, 3> gamut_clip_preserve_luma_bt709(float r, float g, float b) noexcept {
  const float min_c = std::min({r, g, b});
  if (min_c < 0.0F) {
    const float luma = std::max(0.2126F * r + 0.7152F * g + 0.0722F * b, 0.0F);
    if (luma <= 1e-6F) {
      return {0.0F, 0.0F, 0.0F};
    }
    const float t = luma / (luma - min_c);
    r = luma + (r - luma) * t;
    g = luma + (g - luma) * t;
    b = luma + (b - luma) * t;
  }
  return {std::clamp(r, 0.0F, 1.0F), std::clamp(g, 0.0F, 1.0F), std::clamp(b, 0.0F, 1.0F)};
}

inline float to_linear(float v, std::uint32_t code) noexcept {
  if (code == kTransferLinear) return v;
  if (code == kTransferSrgb) return srgb_to_linear(v);
  if (code == kTransferPq) return pq_to_nits(v) / kSdrReferenceWhiteNits;
  if (code == kTransferHlg) return hlg_oetf_inverse(v);
  return bt709_to_linear(v);
}

inline float from_linear(float v, std::uint32_t code) noexcept {
  if (code == kTransferLinear) return v;
  if (code == kTransferSrgb) return linear_to_srgb(v);
  return linear_to_bt709(v);
}

// 线性光（1.0 == 203 nits）→ 目标传递函数信号 RGB [0, 1]：
// - PQ：乘以 203 nits 后应用 ST.2084 逆 EOTF；
// - HLG：乘以 203 nits 后应用 BT.2100 逆 OOTF + HLG OETF；
// - SDR / sRGB：若存在 >1.0 的 HDR 高光则自动经 MaxRGB BT.2390 软滚降，[0,1] SDR 像素无损直通。
inline std::array<float, 3> linear_to_encoded_rgb(float r, float g, float b,
                                                  std::uint32_t dst_tf,
                                                  float hdr_peak_nits = 1000.0F) noexcept {
  r = std::max(r, 0.0F);
  g = std::max(g, 0.0F);
  b = std::max(b, 0.0F);
  if (dst_tf == kTransferLinear) {
    return {r, g, b};
  }
  if (dst_tf == kTransferPq) {
    return {nits_to_pq(r * kSdrReferenceWhiteNits), nits_to_pq(g * kSdrReferenceWhiteNits),
            nits_to_pq(b * kSdrReferenceWhiteNits)};
  }
  if (dst_tf == kTransferHlg) {
    return nits_to_hlg_rgb(r * kSdrReferenceWhiteNits, g * kSdrReferenceWhiteNits,
                           b * kSdrReferenceWhiteNits);
  }
  const float peak = std::max({r, g, b});
  if (peak > 1.0F) {
    const float peak_nits = peak * kSdrReferenceWhiteNits;
    const float eff_peak = std::max(hdr_peak_nits, peak_nits);
    const float mapped = bt2390_tonemap_nits(peak_nits, eff_peak);
    const float scale = (mapped / peak_nits);
    r = std::clamp(r * scale, 0.0F, 1.0F);
    g = std::clamp(g * scale, 0.0F, 1.0F);
    b = std::clamp(b * scale, 0.0F, 1.0F);
  }
  return {from_linear(r, dst_tf), from_linear(g, dst_tf), from_linear(b, dst_tf)};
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
    return static_cast<std::uint8_t>(std::lround(c * 255.0F));
  }
  const auto idx = static_cast<std::size_t>(std::lround(c * 4095.0F));
  const TransferLuts& luts = transfer_luts();
  return (code == kTransferSrgb) ? luts.linear_to_u8_srgb[idx] : luts.linear_to_u8_bt709[idx];
}

// ─── YUV ↔ RGB 系数（BT.601 / BT.709 / BT.2020 NCL × Limited / Full）───

struct LumaWeights {
  float kr = 0.2126F;
  float kg = 0.7152F;
  float kb = 0.0722F;
};

inline constexpr LumaWeights luma_weights_for_matrix(MatrixCoefficients matrix) noexcept {
  if (matrix == MatrixCoefficients::bt601) {
    return {0.2990F, 0.5870F, 0.1140F};
  }
  if (matrix == MatrixCoefficients::bt2020_ncl) {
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
  float chroma_zero = 128.0F / 255.0F;
  // GPU 归一化采样乘子：8-bit=1.0，P010(MSB)=65535/65472，10-bit 平面(LSB)=65535/1023。
  float sample_scale = 1.0F;
};

inline constexpr YuvToRgbCoeffs yuv_to_rgb_coeffs(MatrixCoefficients matrix,
                                                  ColorRange range,
                                                  bool is_10bit = false,
                                                  bool is_msb_aligned = false) noexcept {
  YuvToRgbCoeffs c{};
  const bool full_range = (range == ColorRange::full);
  if (is_10bit) {
    c.sample_scale = is_msb_aligned ? (65535.0F / 65472.0F) : (65535.0F / 1023.0F);
    c.chroma_zero = 512.0F / 1023.0F;
    c.y_offset = full_range ? 0.0F : (64.0F / 1023.0F);
    c.y_scale = full_range ? 1.0F : (1023.0F / 876.0F);
    c.chroma_scale = full_range ? 1.0F : (1023.0F / 896.0F);
  } else {
    c.sample_scale = 1.0F;
    c.chroma_zero = 128.0F / 255.0F;
    c.y_offset = full_range ? 0.0F : (16.0F / 255.0F);
    c.y_scale = full_range ? 1.0F : (255.0F / 219.0F);
    c.chroma_scale = full_range ? 1.0F : (255.0F / 224.0F);
  }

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

inline constexpr RgbToYuvCoeffs rgb_to_yuv_coeffs(MatrixCoefficients matrix,
                                                  ColorRange range,
                                                  bool is_10bit = false) noexcept {
  RgbToYuvCoeffs c{};
  const bool full_range = (range == ColorRange::full);
  if (is_10bit) {
    c.y_offset = full_range ? 0.0F : (64.0F / 1023.0F);
    c.y_scale = full_range ? 1.0F : (876.0F / 1023.0F);
    c.uv_offset = 512.0F / 1023.0F;
    c.uv_scale = full_range ? 1.0F : (896.0F / 1023.0F);
  } else {
    c.y_offset = full_range ? 0.0F : (16.0F / 255.0F);
    c.y_scale = full_range ? 1.0F : (219.0F / 255.0F);
    c.uv_offset = 128.0F / 255.0F;
    c.uv_scale = full_range ? 1.0F : (224.0F / 255.0F);
  }
  const LumaWeights w = luma_weights_for_matrix(matrix);
  c.kr = w.kr;
  c.kg = w.kg;
  c.kb = w.kb;
  return c;
}

// 8-bit 整数定点（Q8，×256）RGB→YUV 系数（BT.601 / BT.709 / BT.2020 NCL × Limited / Full），
// 供软编/硬编 RGB→YUV 兜底路径共用单一事实源。
struct RgbToYuvFixedQ8 {
  int yr, yg, yb, y_offset;
  int ur, ug, ub;
  int vr, vg, vb;
};

inline constexpr RgbToYuvFixedQ8 rgb_to_yuv_fixed_q8(MatrixCoefficients matrix,
                                                     ColorRange range) noexcept {
  const bool full = (range == ColorRange::full);
  if (matrix == MatrixCoefficients::bt601) {
    if (full) {
      return {77, 150, 29, 0, -43, -85, 128, 128, -107, -21};
    }
    return {66, 129, 25, 16, -38, -74, 112, 112, -94, -18};
  }
  if (matrix == MatrixCoefficients::bt2020_ncl ||
      matrix == MatrixCoefficients::smpte2085) {
    if (full) {
      return {67, 174, 15, 0, -36, -92, 128, 128, -118, -10};
    }
    return {58, 149, 13, 16, -31, -81, 112, 112, -103, -9};
  }
  // 默认 BT.709。
  if (full) {
    return {54, 183, 18, 0, -29, -99, 128, 128, -116, -12};
  }
  return {47, 157, 16, 16, -26, -87, 112, 112, -102, -10};
}

inline simd::IntMatrixQ13 yuv_to_rgb_q13(MatrixCoefficients matrix,
                                         ColorRange range) noexcept {
  const bool full_range = (range == ColorRange::full);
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

// ─── ACEScct（ACES S-2016-001）对数整形曲线（跨 CPU / Vulkan / Metal 3D LUT 共享 Log Shaper）───
// 将场景线性光 [-0.00692, 222.86]（覆盖 ~18 档动态范围）平滑映射至 [0, 1] 供 65³ 3D LUT 高精度采样。
inline constexpr float kAcesCctLinCut = 0.0078125F;          // 2^-7
inline constexpr float kAcesCctA = 10.5402377416545F;
inline constexpr float kAcesCctB = 0.0729055341958355F;
inline constexpr float kAcesCctLogCut = 0.155251141552511F;  // kA * kLinCut + kB

inline float acescct_encode(float lin) noexcept {
  if (lin <= kAcesCctLinCut) {
    return kAcesCctA * lin + kAcesCctB;
  }
  return (std::log2(lin) + 9.72F) / 17.52F;
}

inline float acescct_decode(float log_v) noexcept {
  if (log_v <= kAcesCctLogCut) {
    return (log_v - kAcesCctB) / kAcesCctA;
  }
  return std::exp2(log_v * 17.52F - 9.72F);
}

// ─── CIE xy 原色 + Bradford CAT（D65 ↔ D60）3×3 线性色域矩阵 ───

struct Mat3 {
  float m[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
};

struct PrimaryXy {
  double rx, ry, gx, gy, bx, by;
  double wx = 0.3127;  // 默认 D65 白点；ACES AP0/AP1 使用 D60 (0.32168, 0.33767)
  double wy = 0.3290;
};

inline constexpr PrimaryXy primary_xy(ColorPrimaries p) noexcept {
  constexpr double kD65x = 0.3127;
  constexpr double kD65y = 0.3290;
  constexpr double kD60x = 0.32168;
  constexpr double kD60y = 0.33767;
  switch (p) {
    case ColorPrimaries::bt601:
      return {0.630, 0.340, 0.310, 0.595, 0.155, 0.070, kD65x, kD65y};
    case ColorPrimaries::display_p3:
      return {0.680, 0.320, 0.265, 0.690, 0.150, 0.060, kD65x, kD65y};
    case ColorPrimaries::bt2020:
      return {0.708, 0.292, 0.170, 0.797, 0.131, 0.046, kD65x, kD65y};
    case ColorPrimaries::aces_ap0:
      return {0.7347, 0.2653, 0.0000, 1.0000, 0.0001, -0.0770, kD60x, kD60y};
    case ColorPrimaries::aces_ap1:
      return {0.713, 0.293, 0.165, 0.830, 0.128, 0.044, kD60x, kD60y};
    case ColorPrimaries::s_gamut3_cine:
      return {0.766, 0.275, 0.225, 0.800, 0.089, -0.087, kD65x, kD65y};
    case ColorPrimaries::arri_wide_gamut3:
      return {0.6840, 0.3130, 0.2210, 0.8480, 0.0861, -0.1020, kD65x, kD65y};
    case ColorPrimaries::arri_wide_gamut4:
      return {0.7347, 0.2653, 0.1424, 0.8576, 0.0991, -0.0308, kD65x, kD65y};
    case ColorPrimaries::red_wide_gamut_rgb:
      return {0.780308, 0.304253, 0.121595, 1.493994, 0.095612, -0.084589, kD65x, kD65y};
    case ColorPrimaries::dji_d_gamut:
      return {0.71, 0.31, 0.21, 0.88, 0.09, -0.08, kD65x, kD65y};
    case ColorPrimaries::bt709:
    case ColorPrimaries::unspecified:
    default:
      return {0.640, 0.330, 0.300, 0.600, 0.150, 0.060, kD65x, kD65y};
  }
}

inline constexpr double abs_double(double v) noexcept { return v < 0.0 ? -v : v; }

inline constexpr void invert_3x3(const double a[3][3], double inv[3][3]) noexcept {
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

inline constexpr void mul_3x3(const double a[3][3], const double b[3][3], double out[3][3]) noexcept {
  for (int r = 0; r < 3; ++r) {
    for (int c = 0; c < 3; ++c) {
      out[r][c] = a[r][0] * b[0][c] + a[r][1] * b[1][c] + a[r][2] * b[2][c];
    }
  }
}

inline constexpr void rgb_to_xyz_native(const PrimaryXy& p, double out[3][3]) noexcept {
  const double white[3] = {p.wx / p.wy, 1.0, (1.0 - p.wx - p.wy) / p.wy};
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

inline constexpr void rgb_to_xyz_d65(const PrimaryXy& p, double out[3][3]) noexcept {
  rgb_to_xyz_native(p, out);
}

// Bradford 色度适应矩阵（XYZ_src -> XYZ_dst）；源/目标白点相同时返回精确单位阵。
inline constexpr void bradford_cat_matrix(double src_wx, double src_wy, double dst_wx,
                                          double dst_wy, double out[3][3]) noexcept {
  if (abs_double(src_wx - dst_wx) < 1e-7 && abs_double(src_wy - dst_wy) < 1e-7) {
    out[0][0] = 1.0; out[0][1] = 0.0; out[0][2] = 0.0;
    out[1][0] = 0.0; out[1][1] = 1.0; out[1][2] = 0.0;
    out[2][0] = 0.0; out[2][1] = 0.0; out[2][2] = 1.0;
    return;
  }
  constexpr double kBradford[3][3] = {
      {0.8951, 0.2664, -0.1614},
      {-0.7502, 1.7135, 0.0367},
      {0.0389, -0.0685, 1.0296},
  };
  double inv_bradford[3][3]{};
  invert_3x3(kBradford, inv_bradford);

  const double ws[3] = {src_wx / src_wy, 1.0, (1.0 - src_wx - src_wy) / src_wy};
  const double wd[3] = {dst_wx / dst_wy, 1.0, (1.0 - dst_wx - dst_wy) / dst_wy};
  double cs[3]{};
  double cd[3]{};
  for (int i = 0; i < 3; ++i) {
    cs[i] = kBradford[i][0] * ws[0] + kBradford[i][1] * ws[1] + kBradford[i][2] * ws[2];
    cd[i] = kBradford[i][0] * wd[0] + kBradford[i][1] * wd[1] + kBradford[i][2] * wd[2];
  }
  double scale_m[3][3]{};
  for (int r = 0; r < 3; ++r) {
    const double ratio = (abs_double(cs[r]) > 1e-12) ? (cd[r] / cs[r]) : 1.0;
    for (int c = 0; c < 3; ++c) {
      scale_m[r][c] = ratio * kBradford[r][c];
    }
  }
  mul_3x3(inv_bradford, scale_m, out);
}

inline constexpr ColorPrimaries effective_primaries(ColorPrimaries p) noexcept {
  return (p == ColorPrimaries::unspecified) ? ColorPrimaries::bt709 : p;
}

inline constexpr Mat3 compute_gamut_matrix(ColorPrimaries sp, ColorPrimaries dp) noexcept {
  if (sp == dp) {
    return {};
  }
  const PrimaryXy sxy = primary_xy(sp);
  const PrimaryXy dxy = primary_xy(dp);
  double s2x[3][3]{};
  double d2x[3][3]{};
  double x2d[3][3]{};
  double final_m[3][3]{};
  rgb_to_xyz_native(sxy, s2x);
  rgb_to_xyz_native(dxy, d2x);
  invert_3x3(d2x, x2d);
  if (abs_double(sxy.wx - dxy.wx) < 1e-7 && abs_double(sxy.wy - dxy.wy) < 1e-7) {
    mul_3x3(x2d, s2x, final_m);
  } else {
    double cat[3][3]{};
    double adapted[3][3]{};
    bradford_cat_matrix(sxy.wx, sxy.wy, dxy.wx, dxy.wy, cat);
    mul_3x3(cat, s2x, adapted);
    mul_3x3(x2d, adapted, final_m);
  }
  Mat3 res{};
  for (int r = 0; r < 3; ++r) {
    for (int c = 0; c < 3; ++c) {
      res.m[r][c] = static_cast<float>(final_m[r][c]);
    }
  }
  return res;
}

inline constexpr std::size_t kGamutPrimaryCount =
    static_cast<std::size_t>(ColorPrimaries::dji_d_gamut) + 1U;

inline constexpr std::array<std::array<Mat3, kGamutPrimaryCount>, kGamutPrimaryCount>
build_gamut_matrix_table() noexcept {
  std::array<std::array<Mat3, kGamutPrimaryCount>, kGamutPrimaryCount> table{};
  for (std::size_t s = 0; s < kGamutPrimaryCount; ++s) {
    const auto sp = effective_primaries(static_cast<ColorPrimaries>(s));
    for (std::size_t d = 0; d < kGamutPrimaryCount; ++d) {
      const auto dp = effective_primaries(static_cast<ColorPrimaries>(d));
      table[s][d] = compute_gamut_matrix(sp, dp);
    }
  }
  return table;
}

inline constexpr auto kGamutMatrixTable = build_gamut_matrix_table();

inline constexpr Mat3 gamut_matrix(ColorPrimaries src, ColorPrimaries dst) noexcept {
  const auto si = static_cast<std::size_t>(src);
  const auto di = static_cast<std::size_t>(dst);
  if (si < kGamutPrimaryCount && di < kGamutPrimaryCount) {
    return kGamutMatrixTable[si][di];
  }
  return compute_gamut_matrix(effective_primaries(src), effective_primaries(dst));
}

// ─── Post-ODT 字幕显示光（Display-Light）线性混合与 Straight-Alpha Porter-Duff（§7.2）───

inline constexpr std::array<float, 3> mul_mat3_vec3(const Mat3& m,
                                                    const std::array<float, 3>& v) noexcept {
  return {
      m.m[0][0] * v[0] + m.m[0][1] * v[1] + m.m[0][2] * v[2],
      m.m[1][0] * v[0] + m.m[1][1] * v[1] + m.m[1][2] * v[2],
      m.m[2][0] * v[0] + m.m[2][1] * v[1] + m.m[2][2] * v[2],
  };
}

inline std::array<float, 3> srgb_to_linear_rgb(const std::array<float, 3>& srgb) noexcept {
  return {srgb_to_linear(srgb[0]), srgb_to_linear(srgb[1]), srgb_to_linear(srgb[2])};
}

// 将 Straight-Alpha 字幕的 sRGB8 颜色解码为线性光并转换到目标原色空间（非负裁剪）。
inline std::array<float, 3> subtitle_srgb_to_dst_linear(
    const std::array<float, 3>& sub_srgb, ColorPrimaries dst_primaries) noexcept {
  const auto lin709 = srgb_to_linear_rgb(sub_srgb);
  const auto dst = mul_mat3_vec3(gamut_matrix(ColorPrimaries::bt709, dst_primaries), lin709);
  return {std::max(dst[0], 0.0F), std::max(dst[1], 0.0F), std::max(dst[2], 0.0F)};
}

// 线性显示光下的 Straight-Alpha Porter-Duff source_over 混合：
//   Out_a   = S_a + V_a * (1 - S_a)
//   Out_rgb = (Out_a > 1e-5) ? (S_lin * S_a + V_lin * V_a * (1 - S_a)) / Out_a : (0, 0, 0)
// 当 preserve_alpha == false 时视为不透明视频底图（V_a = 1, Out_a = 1）。
inline constexpr std::array<float, 4> blend_display_light_over(
    const std::array<float, 3>& src_lin, float src_a, const std::array<float, 3>& dst_lin,
    float dst_a, bool preserve_alpha) noexcept {
  const float sa = std::clamp(src_a, 0.0F, 1.0F);
  const float inv_sa = 1.0F - sa;
  if (!preserve_alpha) {
    return {
        src_lin[0] * sa + dst_lin[0] * inv_sa,
        src_lin[1] * sa + dst_lin[1] * inv_sa,
        src_lin[2] * sa + dst_lin[2] * inv_sa,
        1.0F,
    };
  }
  const float va = std::clamp(dst_a, 0.0F, 1.0F);
  const float out_a = sa + va * inv_sa;
  if (out_a <= 1e-5F) {
    return {0.0F, 0.0F, 0.0F, 0.0F};
  }
  const float dst_w = va * inv_sa;
  const float inv_out_a = 1.0F / out_a;
  return {
      (src_lin[0] * sa + dst_lin[0] * dst_w) * inv_out_a,
      (src_lin[1] * sa + dst_lin[1] * dst_w) * inv_out_a,
      (src_lin[2] * sa + dst_lin[2] * dst_w) * inv_out_a,
      out_a,
  };
}

// PQ (ST.2084) Post-ODT 显示光线性混合：消除 PQ 码值域直接混合导致的 ~11.7x 暗边光晕。
inline std::array<float, 4> composite_subtitle_post_odt_pq(
    const std::array<float, 3>& video_pq, float video_a, const std::array<float, 3>& sub_srgb,
    float sub_a, float ref_white_nits = kSdrReferenceWhiteNits,
    bool preserve_alpha = false) noexcept {
  const float sa = std::clamp(sub_a, 0.0F, 1.0F);
  if (sa <= 1e-6F) {
    return {video_pq[0], video_pq[1], video_pq[2], preserve_alpha ? std::clamp(video_a, 0.0F, 1.0F) : 1.0F};
  }
  const std::array<float, 3> v_nits = {pq_to_nits(video_pq[0]), pq_to_nits(video_pq[1]),
                                       pq_to_nits(video_pq[2])};
  const float white = std::max(ref_white_nits, 0.0F);
  const auto s_2020 = subtitle_srgb_to_dst_linear(sub_srgb, ColorPrimaries::bt2020);
  const std::array<float, 3> s_nits = {s_2020[0] * white, s_2020[1] * white, s_2020[2] * white};
  const auto blended = blend_display_light_over(s_nits, sa, v_nits, video_a, preserve_alpha);
  return {nits_to_pq(blended[0]), nits_to_pq(blended[1]), nits_to_pq(blended[2]), blended[3]};
}

// HLG (BT.2100) Post-ODT 显示光线性混合（标称峰值 1000 nits，系统 gamma = 1.2）。
inline std::array<float, 4> composite_subtitle_post_odt_hlg(
    const std::array<float, 3>& video_hlg, float video_a, const std::array<float, 3>& sub_srgb,
    float sub_a, float ref_white_nits = kSdrReferenceWhiteNits,
    bool preserve_alpha = false) noexcept {
  const float sa = std::clamp(sub_a, 0.0F, 1.0F);
  if (sa <= 1e-6F) {
    return {video_hlg[0], video_hlg[1], video_hlg[2],
            preserve_alpha ? std::clamp(video_a, 0.0F, 1.0F) : 1.0F};
  }
  const auto v_nits = hlg_rgb_to_nits(video_hlg[0], video_hlg[1], video_hlg[2]);
  const float white = std::clamp(ref_white_nits, 0.0F, kHlgNominalPeakNits);
  const auto s_2020 = subtitle_srgb_to_dst_linear(sub_srgb, ColorPrimaries::bt2020);
  const std::array<float, 3> s_nits = {s_2020[0] * white, s_2020[1] * white, s_2020[2] * white};
  const auto blended = blend_display_light_over(s_nits, sa, v_nits, video_a, preserve_alpha);
  const auto hlg = nits_to_hlg_rgb(blended[0], blended[1], blended[2]);
  return {hlg[0], hlg[1], hlg[2], blended[3]};
}

// Vulkan scRGB (RGBA16F, 1.0 == 80 nits, BT.709 原色) Post-ODT 显示光线性混合。
inline std::array<float, 4> composite_subtitle_post_odt_scrgb(
    const std::array<float, 3>& video_scrgb, float video_a, const std::array<float, 3>& sub_srgb,
    float sub_a, float ref_white_nits = kSdrReferenceWhiteNits,
    bool preserve_alpha = false) noexcept {
  const float sa = std::clamp(sub_a, 0.0F, 1.0F);
  if (sa <= 1e-6F) {
    return {video_scrgb[0], video_scrgb[1], video_scrgb[2],
            preserve_alpha ? std::clamp(video_a, 0.0F, 1.0F) : 1.0F};
  }
  const float scale = std::max(ref_white_nits, 0.0F) / 80.0F;
  const auto lin709 = srgb_to_linear_rgb(sub_srgb);
  const std::array<float, 3> s_scrgb = {lin709[0] * scale, lin709[1] * scale, lin709[2] * scale};
  return blend_display_light_over(s_scrgb, sa, video_scrgb, video_a, preserve_alpha);
}

// macOS Metal EDR (RGBA16F, 1.0 == 203 nits, 目标层原色) Post-ODT 显示光线性混合。
inline std::array<float, 4> composite_subtitle_post_odt_edr(
    const std::array<float, 3>& video_edr, float video_a, const std::array<float, 3>& sub_srgb,
    float sub_a, ColorPrimaries layer_primaries = ColorPrimaries::bt709,
    float ref_white_nits = kSdrReferenceWhiteNits, bool preserve_alpha = false) noexcept {
  const float sa = std::clamp(sub_a, 0.0F, 1.0F);
  if (sa <= 1e-6F) {
    return {video_edr[0], video_edr[1], video_edr[2],
            preserve_alpha ? std::clamp(video_a, 0.0F, 1.0F) : 1.0F};
  }
  const float scale = std::max(ref_white_nits, 0.0F) / kSdrReferenceWhiteNits;
  const auto s_prim = subtitle_srgb_to_dst_linear(sub_srgb, layer_primaries);
  const std::array<float, 3> s_edr = {s_prim[0] * scale, s_prim[1] * scale, s_prim[2] * scale};
  return blend_display_light_over(s_edr, sa, video_edr, video_a, preserve_alpha);
}

// SDR (Linear / sRGB / BT.709) Post-ODT 显示光线性混合。
inline std::array<float, 4> composite_subtitle_post_odt_sdr(
    const std::array<float, 3>& video_odt, float video_a, const std::array<float, 3>& sub_srgb,
    float sub_a, std::uint32_t dst_tf = kTransferSrgb,
    ColorPrimaries dst_primaries = ColorPrimaries::bt709, bool preserve_alpha = false) noexcept {
  const float sa = std::clamp(sub_a, 0.0F, 1.0F);
  if (sa <= 1e-6F) {
    return {video_odt[0], video_odt[1], video_odt[2],
            preserve_alpha ? std::clamp(video_a, 0.0F, 1.0F) : 1.0F};
  }
  const std::array<float, 3> v_lin = {to_linear(video_odt[0], dst_tf),
                                      to_linear(video_odt[1], dst_tf),
                                      to_linear(video_odt[2], dst_tf)};
  const auto s_lin = subtitle_srgb_to_dst_linear(sub_srgb, dst_primaries);
  const auto blended = blend_display_light_over(s_lin, sa, v_lin, video_a, preserve_alpha);
  return {from_linear(std::clamp(blended[0], 0.0F, 1.0F), dst_tf),
          from_linear(std::clamp(blended[1], 0.0F, 1.0F), dst_tf),
          from_linear(std::clamp(blended[2], 0.0F, 1.0F), dst_tf), blended[3]};
}

// 统一 Post-ODT 字幕叠加分发（供 CPU 回读路径与单元测试与 GPU Shader 对拍）。
inline std::array<float, 4> composite_subtitle_post_odt(
    const std::array<float, 3>& video_odt, float video_a, const std::array<float, 3>& sub_srgb,
    float sub_a, std::uint32_t dst_tf, ColorPrimaries dst_primaries = ColorPrimaries::bt709,
    float ref_white_nits = kSdrReferenceWhiteNits, bool preserve_alpha = false) noexcept {
  if (dst_tf == kTransferPq) {
    return composite_subtitle_post_odt_pq(video_odt, video_a, sub_srgb, sub_a, ref_white_nits,
                                          preserve_alpha);
  }
  if (dst_tf == kTransferHlg) {
    return composite_subtitle_post_odt_hlg(video_odt, video_a, sub_srgb, sub_a, ref_white_nits,
                                           preserve_alpha);
  }
  return composite_subtitle_post_odt_sdr(video_odt, video_a, sub_srgb, sub_a, dst_tf, dst_primaries,
                                         preserve_alpha);
}

}  // namespace yacut::core::color_math
