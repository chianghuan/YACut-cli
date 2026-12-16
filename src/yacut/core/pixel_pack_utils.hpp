// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 跨后端（FFmpeg 软/硬编、Apple VideoToolbox、Vulkan/Metal GPU）共享像素布局与 CPU RGB32->YUV 打包工具：
// - 消除 soft_video_encoder / hw_video_encoder / videotoolbox_encoder / vulkan / metal 之间的重复实现；
// - 全部基于 core::color_math::rgb_to_yuv_fixed_q8 单一事实源，零第三方库依赖。

#include <algorithm>
#include <cstddef>
#include <cstdint>

#include "yacut/core/color_math.hpp"
#include "yacut/hal/media_info.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/hal/video_encoder.hpp"

namespace yacut::core {

inline constexpr std::uint8_t clamp_u8(int value) noexcept {
  return static_cast<std::uint8_t>(std::clamp(value, 0, 255));
}

// ─── 平面 YUV 格式判定与色度维度（Metal / Vulkan 共用）───

inline constexpr bool is_10bit_yuv(hal::PixelFormat fmt) noexcept {
  return fmt == hal::PixelFormat::p010 || fmt == hal::PixelFormat::yuv420p10le ||
         fmt == hal::PixelFormat::yuv422p10le || fmt == hal::PixelFormat::yuv444p10le ||
         fmt == hal::PixelFormat::yuva420p10le || fmt == hal::PixelFormat::yuva422p10le ||
         fmt == hal::PixelFormat::yuva444p10le;
}

inline constexpr bool is_2plane_yuv(hal::PixelFormat fmt) noexcept {
  return fmt == hal::PixelFormat::nv12 || fmt == hal::PixelFormat::p010;
}

inline constexpr bool is_3plane_yuv(hal::PixelFormat fmt) noexcept {
  return fmt == hal::PixelFormat::yuv420p || fmt == hal::PixelFormat::yuv422p ||
         fmt == hal::PixelFormat::yuv444p || fmt == hal::PixelFormat::yuv420p10le ||
         fmt == hal::PixelFormat::yuv422p10le || fmt == hal::PixelFormat::yuv444p10le;
}

inline constexpr bool is_4plane_yuva(hal::PixelFormat fmt) noexcept {
  return fmt == hal::PixelFormat::yuva420p || fmt == hal::PixelFormat::yuva422p ||
         fmt == hal::PixelFormat::yuva444p || fmt == hal::PixelFormat::yuva420p10le ||
         fmt == hal::PixelFormat::yuva422p10le || fmt == hal::PixelFormat::yuva444p10le;
}

inline constexpr bool is_planar_yuv_format(hal::PixelFormat fmt) noexcept {
  return is_2plane_yuv(fmt) || is_3plane_yuv(fmt) || is_4plane_yuva(fmt);
}

inline void chroma_dimensions(hal::PixelFormat fmt, std::uint32_t width, std::uint32_t height,
                              std::uint32_t& cw, std::uint32_t& ch) noexcept {
  if (fmt == hal::PixelFormat::yuv444p || fmt == hal::PixelFormat::yuva444p ||
      fmt == hal::PixelFormat::yuv444p10le || fmt == hal::PixelFormat::yuva444p10le) {
    cw = width;
    ch = height;
  } else if (fmt == hal::PixelFormat::yuv422p || fmt == hal::PixelFormat::yuva422p ||
             fmt == hal::PixelFormat::yuv422p10le || fmt == hal::PixelFormat::yuva422p10le) {
    cw = (width + 1U) / 2U;
    ch = height;
  } else {
    cw = (width + 1U) / 2U;
    ch = (height + 1U) / 2U;
  }
}

// ─── 视频编码自动码率估算（Soft / HW / VideoToolbox 共用）───

inline std::uint64_t estimate_auto_video_bitrate(const hal::VideoEncoderConfig& config) noexcept {
  double bpp = 0.16;
  switch (config.quality_preset) {
    case hal::VideoQualityPreset::low:
      bpp = 0.05;
      break;
    case hal::VideoQualityPreset::standard:
      bpp = 0.10;
      break;
    case hal::VideoQualityPreset::high:
      bpp = 0.18;
      break;
    case hal::VideoQualityPreset::ultra:
      bpp = 0.32;
      break;
  }
  if (config.codec == hal::VideoCodec::hevc) {
    bpp *= 0.65;
  } else if (config.codec == hal::VideoCodec::av1 || config.codec == hal::VideoCodec::vp9) {
    bpp *= 0.55;
  }
  const double fps =
      static_cast<double>(config.fps_numerator) / static_cast<double>(config.fps_denominator);
  const double pixels_per_sec =
      static_cast<double>(config.width) * static_cast<double>(config.height) * fps;
  return std::max<std::uint64_t>(200'000ULL, static_cast<std::uint64_t>(pixels_per_sec * bpp));
}

// ─── CPU 定点 Q8 RGB32(BGRA8/RGBA8) → 各 YUV 平面格式转换（零 libswscale）───

inline void convert_rgb32_to_yuv420p(const std::uint8_t* src, std::uint32_t width,
                                     std::uint32_t height, bool is_rgba,
                                     const hal::ColorInfo& color, std::uint8_t* y_plane,
                                     std::size_t y_stride, std::uint8_t* u_plane,
                                     std::size_t u_stride, std::uint8_t* v_plane,
                                     std::size_t v_stride) noexcept {
  const color_math::RgbToYuvFixedQ8 c = color_math::rgb_to_yuv_fixed_q8(color.matrix, color.range);
  const int r_idx = is_rgba ? 0 : 2;
  const int g_idx = 1;
  const int b_idx = is_rgba ? 2 : 0;
  const std::size_t src_stride = static_cast<std::size_t>(width) * 4U;

  for (std::uint32_t y = 0; y < height; y += 2) {
    const std::uint8_t* src0 = src + static_cast<std::size_t>(y) * src_stride;
    const std::uint8_t* src1 = src0 + src_stride;
    std::uint8_t* y0 = y_plane + static_cast<std::size_t>(y) * y_stride;
    std::uint8_t* y1 = y0 + y_stride;
    std::uint8_t* u_row = u_plane + static_cast<std::size_t>(y / 2U) * u_stride;
    std::uint8_t* v_row = v_plane + static_cast<std::size_t>(y / 2U) * v_stride;

    for (std::uint32_t x = 0; x < width; x += 2) {
      const std::uint8_t* p00 = src0 + static_cast<std::size_t>(x) * 4U;
      const std::uint8_t* p01 = p00 + 4U;
      const std::uint8_t* p10 = src1 + static_cast<std::size_t>(x) * 4U;
      const std::uint8_t* p11 = p10 + 4U;

      const int r00 = p00[r_idx], g00 = p00[g_idx], b00 = p00[b_idx];
      const int r01 = p01[r_idx], g01 = p01[g_idx], b01 = p01[b_idx];
      const int r10 = p10[r_idx], g10 = p10[g_idx], b10 = p10[b_idx];
      const int r11 = p11[r_idx], g11 = p11[g_idx], b11 = p11[b_idx];

      y0[x] = clamp_u8(((c.yr * r00 + c.yg * g00 + c.yb * b00 + 128) >> 8) + c.y_offset);
      y0[x + 1] = clamp_u8(((c.yr * r01 + c.yg * g01 + c.yb * b01 + 128) >> 8) + c.y_offset);
      y1[x] = clamp_u8(((c.yr * r10 + c.yg * g10 + c.yb * b10 + 128) >> 8) + c.y_offset);
      y1[x + 1] = clamp_u8(((c.yr * r11 + c.yg * g11 + c.yb * b11 + 128) >> 8) + c.y_offset);

      const int r_avg = (r00 + r01 + r10 + r11 + 2) >> 2;
      const int g_avg = (g00 + g01 + g10 + g11 + 2) >> 2;
      const int b_avg = (b00 + b01 + b10 + b11 + 2) >> 2;

      u_row[x / 2U] = clamp_u8(((c.ur * r_avg + c.ug * g_avg + c.ub * b_avg + 128) >> 8) + 128);
      v_row[x / 2U] = clamp_u8(((c.vr * r_avg + c.vg * g_avg + c.vb * b_avg + 128) >> 8) + 128);
    }
  }
}

inline void convert_rgb32_to_nv12(const std::uint8_t* src, std::uint32_t width,
                                  std::uint32_t height, bool is_rgba, const hal::ColorInfo& color,
                                  std::uint8_t* y_plane, std::size_t y_stride,
                                  std::uint8_t* uv_plane, std::size_t uv_stride) noexcept {
  const color_math::RgbToYuvFixedQ8 c = color_math::rgb_to_yuv_fixed_q8(color.matrix, color.range);
  const int r_idx = is_rgba ? 0 : 2;
  const int g_idx = 1;
  const int b_idx = is_rgba ? 2 : 0;
  const std::size_t src_stride = static_cast<std::size_t>(width) * 4U;

  for (std::uint32_t y = 0; y < height; y += 2) {
    const std::uint8_t* src0 = src + static_cast<std::size_t>(y) * src_stride;
    const std::uint8_t* src1 = src0 + src_stride;
    std::uint8_t* y0 = y_plane + static_cast<std::size_t>(y) * y_stride;
    std::uint8_t* y1 = y0 + y_stride;
    std::uint8_t* uv_row = uv_plane + static_cast<std::size_t>(y / 2U) * uv_stride;

    for (std::uint32_t x = 0; x < width; x += 2) {
      const std::uint8_t* p00 = src0 + static_cast<std::size_t>(x) * 4U;
      const std::uint8_t* p01 = p00 + 4U;
      const std::uint8_t* p10 = src1 + static_cast<std::size_t>(x) * 4U;
      const std::uint8_t* p11 = p10 + 4U;

      const int r00 = p00[r_idx], g00 = p00[g_idx], b00 = p00[b_idx];
      const int r01 = p01[r_idx], g01 = p01[g_idx], b01 = p01[b_idx];
      const int r10 = p10[r_idx], g10 = p10[g_idx], b10 = p10[b_idx];
      const int r11 = p11[r_idx], g11 = p11[g_idx], b11 = p11[b_idx];

      y0[x] = clamp_u8(((c.yr * r00 + c.yg * g00 + c.yb * b00 + 128) >> 8) + c.y_offset);
      y0[x + 1] = clamp_u8(((c.yr * r01 + c.yg * g01 + c.yb * b01 + 128) >> 8) + c.y_offset);
      y1[x] = clamp_u8(((c.yr * r10 + c.yg * g10 + c.yb * b10 + 128) >> 8) + c.y_offset);
      y1[x + 1] = clamp_u8(((c.yr * r11 + c.yg * g11 + c.yb * b11 + 128) >> 8) + c.y_offset);

      const int r_avg = (r00 + r01 + r10 + r11 + 2) >> 2;
      const int g_avg = (g00 + g01 + g10 + g11 + 2) >> 2;
      const int b_avg = (b00 + b01 + b10 + b11 + 2) >> 2;

      uv_row[x] = clamp_u8(((c.ur * r_avg + c.ug * g_avg + c.ub * b_avg + 128) >> 8) + 128);
      uv_row[x + 1] = clamp_u8(((c.vr * r_avg + c.vg * g_avg + c.vb * b_avg + 128) >> 8) + 128);
    }
  }
}

inline void convert_rgb32_to_p010(const std::uint8_t* src, std::uint32_t width,
                                  std::uint32_t height, bool is_rgba, const hal::ColorInfo& color,
                                  std::uint8_t* y_plane, std::size_t y_stride,
                                  std::uint8_t* uv_plane, std::size_t uv_stride) noexcept {
  const color_math::RgbToYuvFixedQ8 c = color_math::rgb_to_yuv_fixed_q8(color.matrix, color.range);
  const int r_idx = is_rgba ? 0 : 2;
  const int g_idx = 1;
  const int b_idx = is_rgba ? 2 : 0;
  const std::size_t src_stride = static_cast<std::size_t>(width) * 4U;

  for (std::uint32_t y = 0; y < height; y += 2) {
    const std::uint8_t* src0 = src + static_cast<std::size_t>(y) * src_stride;
    const std::uint8_t* src1 = src0 + src_stride;
    auto* y0 = reinterpret_cast<std::uint16_t*>(y_plane + static_cast<std::size_t>(y) * y_stride);
    auto* y1 = reinterpret_cast<std::uint16_t*>(y_plane +
                                                static_cast<std::size_t>(y + 1U) * y_stride);
    auto* uv_row =
        reinterpret_cast<std::uint16_t*>(uv_plane + static_cast<std::size_t>(y / 2U) * uv_stride);

    for (std::uint32_t x = 0; x < width; x += 2) {
      const std::uint8_t* p00 = src0 + static_cast<std::size_t>(x) * 4U;
      const std::uint8_t* p01 = p00 + 4U;
      const std::uint8_t* p10 = src1 + static_cast<std::size_t>(x) * 4U;
      const std::uint8_t* p11 = p10 + 4U;

      const int r00 = p00[r_idx], g00 = p00[g_idx], b00 = p00[b_idx];
      const int r01 = p01[r_idx], g01 = p01[g_idx], b01 = p01[b_idx];
      const int r10 = p10[r_idx], g10 = p10[g_idx], b10 = p10[b_idx];
      const int r11 = p11[r_idx], g11 = p11[g_idx], b11 = p11[b_idx];

      y0[x] = static_cast<std::uint16_t>(
          clamp_u8(((c.yr * r00 + c.yg * g00 + c.yb * b00 + 128) >> 8) + c.y_offset) << 8);
      y0[x + 1] = static_cast<std::uint16_t>(
          clamp_u8(((c.yr * r01 + c.yg * g01 + c.yb * b01 + 128) >> 8) + c.y_offset) << 8);
      y1[x] = static_cast<std::uint16_t>(
          clamp_u8(((c.yr * r10 + c.yg * g10 + c.yb * b10 + 128) >> 8) + c.y_offset) << 8);
      y1[x + 1] = static_cast<std::uint16_t>(
          clamp_u8(((c.yr * r11 + c.yg * g11 + c.yb * b11 + 128) >> 8) + c.y_offset) << 8);

      const int r_avg = (r00 + r01 + r10 + r11 + 2) >> 2;
      const int g_avg = (g00 + g01 + g10 + g11 + 2) >> 2;
      const int b_avg = (b00 + b01 + b10 + b11 + 2) >> 2;

      uv_row[x] = static_cast<std::uint16_t>(
          clamp_u8(((c.ur * r_avg + c.ug * g_avg + c.ub * b_avg + 128) >> 8) + 128) << 8);
      uv_row[x + 1] = static_cast<std::uint16_t>(
          clamp_u8(((c.vr * r_avg + c.vg * g_avg + c.vb * b_avg + 128) >> 8) + 128) << 8);
    }
  }
}

inline void convert_rgb32_to_p210(const std::uint8_t* src, std::uint32_t width,
                                  std::uint32_t height, bool is_rgba, const hal::ColorInfo& color,
                                  std::uint8_t* y_plane, std::size_t y_stride,
                                  std::uint8_t* uv_plane, std::size_t uv_stride) noexcept {
  const color_math::RgbToYuvFixedQ8 c = color_math::rgb_to_yuv_fixed_q8(color.matrix, color.range);
  const int r_idx = is_rgba ? 0 : 2;
  const int g_idx = 1;
  const int b_idx = is_rgba ? 2 : 0;
  const std::size_t src_stride = static_cast<std::size_t>(width) * 4U;

  for (std::uint32_t y = 0; y < height; ++y) {
    const std::uint8_t* srow = src + static_cast<std::size_t>(y) * src_stride;
    auto* y_dst = reinterpret_cast<std::uint16_t*>(y_plane + static_cast<std::size_t>(y) * y_stride);
    auto* uv_dst =
        reinterpret_cast<std::uint16_t*>(uv_plane + static_cast<std::size_t>(y) * uv_stride);

    for (std::uint32_t x = 0; x < width; x += 2) {
      const std::uint8_t* p0 = srow + static_cast<std::size_t>(x) * 4U;
      const std::uint8_t* p1 = p0 + 4U;

      const int r0 = p0[r_idx], g0 = p0[g_idx], b0 = p0[b_idx];
      const int r1 = p1[r_idx], g1 = p1[g_idx], b1 = p1[b_idx];

      y_dst[x] = static_cast<std::uint16_t>(
          clamp_u8(((c.yr * r0 + c.yg * g0 + c.yb * b0 + 128) >> 8) + c.y_offset) << 8);
      y_dst[x + 1] = static_cast<std::uint16_t>(
          clamp_u8(((c.yr * r1 + c.yg * g1 + c.yb * b1 + 128) >> 8) + c.y_offset) << 8);

      const int r_avg = (r0 + r1 + 1) >> 1;
      const int g_avg = (g0 + g1 + 1) >> 1;
      const int b_avg = (b0 + b1 + 1) >> 1;

      uv_dst[x] = static_cast<std::uint16_t>(
          clamp_u8(((c.ur * r_avg + c.ug * g_avg + c.ub * b_avg + 128) >> 8) + 128) << 8);
      uv_dst[x + 1] = static_cast<std::uint16_t>(
          clamp_u8(((c.vr * r_avg + c.vg * g_avg + c.vb * b_avg + 128) >> 8) + 128) << 8);
    }
  }
}

inline void convert_rgb32_to_yuv420p10le(const std::uint8_t* src, std::uint32_t width,
                                        std::uint32_t height, bool is_rgba,
                                        const hal::ColorInfo& color, std::uint8_t* y_plane,
                                        std::size_t y_stride, std::uint8_t* u_plane,
                                        std::size_t u_stride, std::uint8_t* v_plane,
                                        std::size_t v_stride) noexcept {
  const color_math::RgbToYuvFixedQ8 c = color_math::rgb_to_yuv_fixed_q8(color.matrix, color.range);
  const int r_idx = is_rgba ? 0 : 2;
  const int g_idx = 1;
  const int b_idx = is_rgba ? 2 : 0;
  const std::size_t src_stride = static_cast<std::size_t>(width) * 4U;

  for (std::uint32_t y = 0; y < height; y += 2) {
    const std::uint8_t* src0 = src + static_cast<std::size_t>(y) * src_stride;
    const std::uint8_t* src1 = src0 + src_stride;
    auto* y0 = reinterpret_cast<std::uint16_t*>(y_plane + static_cast<std::size_t>(y) * y_stride);
    auto* y1 = reinterpret_cast<std::uint16_t*>(y_plane +
                                                static_cast<std::size_t>(y + 1U) * y_stride);
    auto* u_row =
        reinterpret_cast<std::uint16_t*>(u_plane + static_cast<std::size_t>(y / 2U) * u_stride);
    auto* v_row =
        reinterpret_cast<std::uint16_t*>(v_plane + static_cast<std::size_t>(y / 2U) * v_stride);

    for (std::uint32_t x = 0; x < width; x += 2) {
      const std::uint8_t* p00 = src0 + static_cast<std::size_t>(x) * 4U;
      const std::uint8_t* p01 = p00 + 4U;
      const std::uint8_t* p10 = src1 + static_cast<std::size_t>(x) * 4U;
      const std::uint8_t* p11 = p10 + 4U;

      const int r00 = p00[r_idx], g00 = p00[g_idx], b00 = p00[b_idx];
      const int r01 = p01[r_idx], g01 = p01[g_idx], b01 = p01[b_idx];
      const int r10 = p10[r_idx], g10 = p10[g_idx], b10 = p10[b_idx];
      const int r11 = p11[r_idx], g11 = p11[g_idx], b11 = p11[b_idx];

      y0[x] = static_cast<std::uint16_t>(
          clamp_u8(((c.yr * r00 + c.yg * g00 + c.yb * b00 + 128) >> 8) + c.y_offset) << 2);
      y0[x + 1] = static_cast<std::uint16_t>(
          clamp_u8(((c.yr * r01 + c.yg * g01 + c.yb * b01 + 128) >> 8) + c.y_offset) << 2);
      y1[x] = static_cast<std::uint16_t>(
          clamp_u8(((c.yr * r10 + c.yg * g10 + c.yb * b10 + 128) >> 8) + c.y_offset) << 2);
      y1[x + 1] = static_cast<std::uint16_t>(
          clamp_u8(((c.yr * r11 + c.yg * g11 + c.yb * b11 + 128) >> 8) + c.y_offset) << 2);

      const int r_avg = (r00 + r01 + r10 + r11 + 2) >> 2;
      const int g_avg = (g00 + g01 + g10 + g11 + 2) >> 2;
      const int b_avg = (b00 + b01 + b10 + b11 + 2) >> 2;

      u_row[x / 2U] = static_cast<std::uint16_t>(
          clamp_u8(((c.ur * r_avg + c.ug * g_avg + c.ub * b_avg + 128) >> 8) + 128) << 2);
      v_row[x / 2U] = static_cast<std::uint16_t>(
          clamp_u8(((c.vr * r_avg + c.vg * g_avg + c.vb * b_avg + 128) >> 8) + 128) << 2);
    }
  }
}

inline void convert_rgb32_to_yuv422p10le(const std::uint8_t* src, std::uint32_t width,
                                        std::uint32_t height, bool is_rgba,
                                        const hal::ColorInfo& color, std::uint8_t* y_plane,
                                        std::size_t y_stride, std::uint8_t* u_plane,
                                        std::size_t u_stride, std::uint8_t* v_plane,
                                        std::size_t v_stride) noexcept {
  const color_math::RgbToYuvFixedQ8 c = color_math::rgb_to_yuv_fixed_q8(color.matrix, color.range);
  const int r_idx = is_rgba ? 0 : 2;
  const int g_idx = 1;
  const int b_idx = is_rgba ? 2 : 0;
  const std::size_t src_stride = static_cast<std::size_t>(width) * 4U;

  for (std::uint32_t y = 0; y < height; ++y) {
    const std::uint8_t* srow = src + static_cast<std::size_t>(y) * src_stride;
    auto* y_dst = reinterpret_cast<std::uint16_t*>(y_plane + static_cast<std::size_t>(y) * y_stride);
    auto* u_dst = reinterpret_cast<std::uint16_t*>(u_plane + static_cast<std::size_t>(y) * u_stride);
    auto* v_dst = reinterpret_cast<std::uint16_t*>(v_plane + static_cast<std::size_t>(y) * v_stride);

    for (std::uint32_t x = 0; x < width; x += 2) {
      const std::uint8_t* p0 = srow + static_cast<std::size_t>(x) * 4U;
      const std::uint8_t* p1 = p0 + 4U;

      const int r0 = p0[r_idx], g0 = p0[g_idx], b0 = p0[b_idx];
      const int r1 = p1[r_idx], g1 = p1[g_idx], b1 = p1[b_idx];

      y_dst[x] = static_cast<std::uint16_t>(
          clamp_u8(((c.yr * r0 + c.yg * g0 + c.yb * b0 + 128) >> 8) + c.y_offset) << 2);
      y_dst[x + 1] = static_cast<std::uint16_t>(
          clamp_u8(((c.yr * r1 + c.yg * g1 + c.yb * b1 + 128) >> 8) + c.y_offset) << 2);

      const int r_avg = (r0 + r1 + 1) >> 1;
      const int g_avg = (g0 + g1 + 1) >> 1;
      const int b_avg = (b0 + b1 + 1) >> 1;

      u_dst[x / 2U] = static_cast<std::uint16_t>(
          clamp_u8(((c.ur * r_avg + c.ug * g_avg + c.ub * b_avg + 128) >> 8) + 128) << 2);
      v_dst[x / 2U] = static_cast<std::uint16_t>(
          clamp_u8(((c.vr * r_avg + c.vg * g_avg + c.vb * b_avg + 128) >> 8) + 128) << 2);
    }
  }
}

}  // namespace yacut::core
