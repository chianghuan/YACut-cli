// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 平台无关的视频像素格式、色彩描述、HDR 静态元数据与混合模式基础值类型。
//
// 约束：
// 1. 属于 core 最底层纯值类型，零 HAL / FFmpeg / 平台 SDK 依赖；
// 2. hal 层通过 using 别名对外透出同一类型，保证 core -> hal 单向依赖且兼容所有既有调用方。

#include <cstdint>

namespace yacut::core {

// 像素格式。具体字节布局与色彩空间由色彩转换阶段决定，本层只做标识。
// 位深扩展见 BitDepth：rgb10a2 / rgba16f / p210 / p410 用于 HDR 合成与输出。
enum class PixelFormat : std::uint8_t {
  unknown = 0,
  rgba8,
  bgra8,
  nv12,
  yuv420p,
  yuv422p,
  yuv444p,
  yuva420p,
  yuva422p,
  yuva444p,
  p010,          // 10-bit 4:2:0 半平面（MSB 对齐）
  yuv420p10le,   // 10-bit 4:2:0 平面（LSB 对齐）
  yuv422p10le,   // 10-bit 4:2:2 平面（LSB 对齐）
  yuv444p10le,   // 10-bit 4:4:4 平面（LSB 对齐）
  yuva420p10le,  // 10-bit 4:2:0 + Alpha 平面（LSB 对齐）
  yuva422p10le,  // 10-bit 4:2:2 + Alpha 平面（LSB 对齐）
  yuva444p10le,  // 10-bit 4:4:4 + Alpha 平面（LSB 对齐）
  rgb10a2,       // 10bit RGB，A2 为填充位
  rgba16f,       // 半精度浮点 RGBA（线性工作空间）
  p210,          // 10bit 4:2:2 半平面
  p410,          // 10bit 4:4:4 半平面
};

enum class BlendMode : std::uint8_t {
  source_over = 0,
  add,
  multiply,
  screen,
  overlay,
  soft_light,
};

// 色度坐标的参考原色。
enum class ColorPrimaries : std::uint8_t {
  unspecified = 0,
  bt709,
  bt601,
  display_p3,
  bt2020,
  aces_ap0,           // ACES 2065-1（SMPTE ST 2065-1，D60 白点）
  aces_ap1,           // ACEScg / ACEScc / ACEScct（S-2014-004，D60 白点）
  s_gamut3_cine,      // Sony S-Gamut3.Cine（D65）
  arri_wide_gamut3,   // ARRI LogC3 Wide Gamut 3（D65）
  arri_wide_gamut4,   // ARRI LogC4 Wide Gamut 4（D65）
  red_wide_gamut_rgb, // REDWideGamutRGB（D65）
  dji_d_gamut,        // DJI D-Gamut（D65）
};

// 光电传输函数。pq / hlg 为 HDR 传递函数；其余 Log 曲线用于电影机/ACES 管线。
enum class TransferFunction : std::uint8_t {
  unspecified = 0,
  sdr,      // 传统 SDR（BT.1886）
  srgb,
  linear,
  pq,       // SMPTE ST 2084（HDR10 / Dolby Vision 基础层）
  hlg,      // ARIB STD-B67
  aces_cc,
  aces_cct,
  apple_log,
  s_log3,
  arri_logc3,
  arri_logc4,
  canon_log2,
  v_log,
  d_log,
};

// YUV 与 RGB 之间的矩阵系数。
enum class MatrixCoefficients : std::uint8_t {
  identity = 0,  // RGB 直通
  bt709,
  bt601,
  bt2020_ncl,
  smpte2085,
  unspecified,
};

// 量化范围。
enum class ColorRange : std::uint8_t {
  unspecified = 0,
  limited,
  full,
};

// 采样位深；float16 表示浮点纹理。
enum class BitDepth : std::uint8_t {
  unknown = 0,
  bit8 = 8,
  bit10 = 10,
  bit12 = 12,
  float16 = 16,
};

// Alpha 通道编码约定：内部工作空间统一为 premultiplied，外部素材默认 straight。
enum class AlphaMode : std::uint8_t {
  straight = 0,
  premultiplied,
};

// 一帧/一个表面的色彩描述。逐跳携带，使色彩判定不依赖约定。
struct ColorInfo {
  ColorPrimaries primaries = ColorPrimaries::unspecified;
  TransferFunction transfer = TransferFunction::unspecified;
  MatrixCoefficients matrix = MatrixCoefficients::identity;
  ColorRange range = ColorRange::unspecified;
  BitDepth bit_depth = BitDepth::unknown;
  AlphaMode alpha = AlphaMode::straight;

  // HDR 仅由传递函数判定；色域与位深单独表达。
  bool hdr() const noexcept {
    return transfer == TransferFunction::pq || transfer == TransferFunction::hlg;
  }

  friend bool operator==(const ColorInfo&, const ColorInfo&) noexcept = default;
};

// HDR 静态元数据（容器/码流携带的 MaxCLL、MaxFALL、母版亮度）。
struct HdrStaticMetadata {
  float max_content_light_level = 0.0F;        // MaxCLL，单位 nits
  float max_frame_average_light_level = 0.0F;  // MaxFALL，单位 nits
  float mastering_max_luminance = 0.0F;        // 母版最大亮度，单位 nits
  float mastering_min_luminance = 0.0F;        // 母版最小亮度，单位 nits

  bool valid() const noexcept {
    return max_content_light_level > 0.0F || max_frame_average_light_level > 0.0F ||
           mastering_max_luminance > 0.0F || mastering_min_luminance > 0.0F;
  }

  friend bool operator==(const HdrStaticMetadata&, const HdrStaticMetadata&) noexcept = default;
};

}  // namespace yacut::core
