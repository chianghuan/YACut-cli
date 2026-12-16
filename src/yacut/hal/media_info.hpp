// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 色彩描述、HDR 静态元数据与压缩包 side data 的公共类型。
//
// 约束（design: 色彩与 HDR 描述、side data 通道）：
// 1. 本层只描述与传递色彩信息，不定义转换公式；转换实现归 ColorConvertStage。
// 2. 能力由后端经能力查询上报，调用方不得按平台猜测是否支持 HDR。
// 3. side data 承载 HDR 静态元数据与 Dolby Vision RPU 等码流级元数据，
//    必须能跨 demux → decode → compose → encode → mux 全链路透传。
// 4. 本头文件不含任何平台 SDK 头文件。

#include <cstdint>
#include <span>
#include <vector>

#include "yacut/hal/encoded_packet.hpp"

namespace yacut::hal {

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

// Dolby Vision 流级配置摘要（提取自 AV_PKT_DATA_DOVI_CONF）。
struct DolbyVisionInfo {
  std::uint8_t profile = 0;
  std::uint8_t level = 0;
  std::uint8_t bl_signal_compatibility_id = 0;
  bool rpu_present = false;
  bool el_present = false;
  bool bl_present = false;

  // Profile 5 使用专有 IPTPQc2 色彩空间，无兼容 SDR/HLG/PQ 基底层，直接按常规 YUV 解码会紫绿花屏。
  bool is_proprietary_profile5() const noexcept { return profile == 5U; }

  friend bool operator==(const DolbyVisionInfo&, const DolbyVisionInfo&) noexcept = default;
};

// 流级持久 side data 条目（容器流头携带的 mdcv / clli / dovi_conf 原始字节）。
struct OwnedSideData {
  SideDataType type = SideDataType::hdr_static_metadata;
  std::vector<std::uint8_t> data;

  friend bool operator==(const OwnedSideData&, const OwnedSideData&) noexcept = default;
};

}  // namespace yacut::hal
