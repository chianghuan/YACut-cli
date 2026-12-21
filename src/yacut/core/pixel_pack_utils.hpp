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
#include "yacut/core/video_types.hpp"

namespace yacut::core {

inline constexpr std::uint8_t clamp_u8(int value) noexcept {
  return static_cast<std::uint8_t>(std::clamp(value, 0, 255));
}

// ─── 平面 YUV 格式判定与色度维度（Metal / Vulkan 共用）───

inline constexpr bool is_10bit_yuv(PixelFormat fmt) noexcept {
  return fmt == PixelFormat::p010 || fmt == PixelFormat::yuv420p10le ||
         fmt == PixelFormat::yuv422p10le || fmt == PixelFormat::yuv444p10le ||
         fmt == PixelFormat::yuva420p10le || fmt == PixelFormat::yuva422p10le ||
         fmt == PixelFormat::yuva444p10le;
}

inline constexpr bool is_2plane_yuv(PixelFormat fmt) noexcept {
  return fmt == PixelFormat::nv12 || fmt == PixelFormat::p010;
}

inline constexpr bool is_3plane_yuv(PixelFormat fmt) noexcept {
  return fmt == PixelFormat::yuv420p || fmt == PixelFormat::yuv422p ||
         fmt == PixelFormat::yuv444p || fmt == PixelFormat::yuv420p10le ||
         fmt == PixelFormat::yuv422p10le || fmt == PixelFormat::yuv444p10le;
}

inline constexpr bool is_4plane_yuva(PixelFormat fmt) noexcept {
  return fmt == PixelFormat::yuva420p || fmt == PixelFormat::yuva422p ||
         fmt == PixelFormat::yuva444p || fmt == PixelFormat::yuva420p10le ||
         fmt == PixelFormat::yuva422p10le || fmt == PixelFormat::yuva444p10le;
}

inline constexpr bool is_planar_yuv_format(PixelFormat fmt) noexcept {
  return is_2plane_yuv(fmt) || is_3plane_yuv(fmt) || is_4plane_yuva(fmt);
}

inline void chroma_dimensions(PixelFormat fmt, std::uint32_t width, std::uint32_t height,
                              std::uint32_t& cw, std::uint32_t& ch) noexcept {
  if (fmt == PixelFormat::yuv444p || fmt == PixelFormat::yuva444p ||
      fmt == PixelFormat::yuv444p10le || fmt == PixelFormat::yuva444p10le) {
    cw = width;
    ch = height;
  } else if (fmt == PixelFormat::yuv422p || fmt == PixelFormat::yuva422p ||
             fmt == PixelFormat::yuv422p10le || fmt == PixelFormat::yuva422p10le) {
    cw = (width + 1U) / 2U;
    ch = height;
  } else {
    cw = (width + 1U) / 2U;
    ch = (height + 1U) / 2U;
  }
}

// ─── CPU 定点 Q8 RGB32(BGRA8/RGBA8) → 各 YUV 平面格式转换（零 libswscale）───

inline void unpremultiply_rgb8(int& r, int& g, int& b, int a, bool is_premultiplied) noexcept {
  if (!is_premultiplied || a >= 255) {
    return;
  }
  if (a <= 0) {
    r = 0;
    g = 0;
    b = 0;
    return;
  }
  const int half = a / 2;
  r = std::min(255, (r * 255 + half) / a);
  g = std::min(255, (g * 255 + half) / a);
  b = std::min(255, (b * 255 + half) / a);
}

namespace detail {

inline constexpr int floor_div_256(int v) noexcept {
  return v >= 0 ? (v / 256) : -((-v + 255) / 256);
}

inline constexpr std::uint8_t rgb_to_y8(const color_math::RgbToYuvFixedQ8& c, int r, int g,
                                        int b) noexcept {
  return clamp_u8(floor_div_256(c.yr * r + c.yg * g + c.yb * b + 128) + c.y_offset);
}

inline constexpr std::uint8_t rgb_to_u8(const color_math::RgbToYuvFixedQ8& c, int r, int g,
                                        int b) noexcept {
  return clamp_u8(floor_div_256(c.ur * r + c.ug * g + c.ub * b + 128) + 128);
}

inline constexpr std::uint8_t rgb_to_v8(const color_math::RgbToYuvFixedQ8& c, int r, int g,
                                        int b) noexcept {
  return clamp_u8(floor_div_256(c.vr * r + c.vg * g + c.vb * b + 128) + 128);
}

template <typename SampleT, unsigned Shift>
inline constexpr SampleT pack_yuv_sample(std::uint8_t v) noexcept {
  return static_cast<SampleT>(static_cast<unsigned>(v) << Shift);
}

template <typename SampleT, unsigned Shift, bool SemiPlanar, bool WithAlpha>
inline void convert_rgb32_420(const std::uint8_t* src, std::uint32_t width, std::uint32_t height,
                              bool is_rgba, bool is_premultiplied, const ColorInfo& color,
                              std::uint8_t* y_plane, std::size_t y_stride, std::uint8_t* uv_or_u,
                              std::size_t uv_or_u_stride, std::uint8_t* v_plane,
                              std::size_t v_stride, std::uint8_t* ay_plane = nullptr,
                              std::size_t ay_stride = 0, std::uint8_t* au_plane = nullptr,
                              std::size_t au_stride = 0, std::uint8_t* av_plane = nullptr,
                              std::size_t av_stride = 0) noexcept {
  const color_math::RgbToYuvFixedQ8 c = color_math::rgb_to_yuv_fixed_q8(color.matrix, color.range);
  const int r_idx = is_rgba ? 0 : 2;
  const int g_idx = 1;
  const int b_idx = is_rgba ? 2 : 0;
  const std::size_t src_stride = static_cast<std::size_t>(width) * 4U;

  for (std::uint32_t y = 0; y < height; y += 2) {
    const std::uint8_t* src0 = src + static_cast<std::size_t>(y) * src_stride;
    const std::uint8_t* src1 = src0 + src_stride;
    auto* y0 = reinterpret_cast<SampleT*>(y_plane + static_cast<std::size_t>(y) * y_stride);
    auto* y1 = reinterpret_cast<SampleT*>(y_plane + static_cast<std::size_t>(y + 1U) * y_stride);
    auto* uv_u =
        reinterpret_cast<SampleT*>(uv_or_u + static_cast<std::size_t>(y / 2U) * uv_or_u_stride);
    SampleT* v_row = nullptr;
    if constexpr (!SemiPlanar) {
      v_row = reinterpret_cast<SampleT*>(v_plane + static_cast<std::size_t>(y / 2U) * v_stride);
    }
    std::uint8_t* ay0 = nullptr;
    std::uint8_t* ay1 = nullptr;
    std::uint8_t* au_row = nullptr;
    std::uint8_t* av_row = nullptr;
    if constexpr (WithAlpha) {
      ay0 = ay_plane + static_cast<std::size_t>(y) * ay_stride;
      ay1 = ay0 + ay_stride;
      au_row = au_plane + static_cast<std::size_t>(y / 2U) * au_stride;
      av_row = av_plane + static_cast<std::size_t>(y / 2U) * av_stride;
    }

    for (std::uint32_t x = 0; x < width; x += 2) {
      const std::uint8_t* p00 = src0 + static_cast<std::size_t>(x) * 4U;
      const std::uint8_t* p01 = p00 + 4U;
      const std::uint8_t* p10 = src1 + static_cast<std::size_t>(x) * 4U;
      const std::uint8_t* p11 = p10 + 4U;

      int r00 = p00[r_idx], g00 = p00[g_idx], b00 = p00[b_idx];
      int r01 = p01[r_idx], g01 = p01[g_idx], b01 = p01[b_idx];
      int r10 = p10[r_idx], g10 = p10[g_idx], b10 = p10[b_idx];
      int r11 = p11[r_idx], g11 = p11[g_idx], b11 = p11[b_idx];

      if constexpr (WithAlpha) {
        const int a00 = p00[3], a01 = p01[3], a10 = p10[3], a11 = p11[3];
        unpremultiply_rgb8(r00, g00, b00, a00, is_premultiplied);
        unpremultiply_rgb8(r01, g01, b01, a01, is_premultiplied);
        unpremultiply_rgb8(r10, g10, b10, a10, is_premultiplied);
        unpremultiply_rgb8(r11, g11, b11, a11, is_premultiplied);
        ay0[x] = static_cast<std::uint8_t>(a00);
        ay0[x + 1] = static_cast<std::uint8_t>(a01);
        ay1[x] = static_cast<std::uint8_t>(a10);
        ay1[x + 1] = static_cast<std::uint8_t>(a11);
        au_row[x / 2U] = 128U;
        av_row[x / 2U] = 128U;
      }

      y0[x] = pack_yuv_sample<SampleT, Shift>(rgb_to_y8(c, r00, g00, b00));
      y0[x + 1] = pack_yuv_sample<SampleT, Shift>(rgb_to_y8(c, r01, g01, b01));
      y1[x] = pack_yuv_sample<SampleT, Shift>(rgb_to_y8(c, r10, g10, b10));
      y1[x + 1] = pack_yuv_sample<SampleT, Shift>(rgb_to_y8(c, r11, g11, b11));

      const int r_avg = (r00 + r01 + r10 + r11 + 2) / 4;
      const int g_avg = (g00 + g01 + g10 + g11 + 2) / 4;
      const int b_avg = (b00 + b01 + b10 + b11 + 2) / 4;

      const SampleT u_val = pack_yuv_sample<SampleT, Shift>(rgb_to_u8(c, r_avg, g_avg, b_avg));
      const SampleT v_val = pack_yuv_sample<SampleT, Shift>(rgb_to_v8(c, r_avg, g_avg, b_avg));
      if constexpr (SemiPlanar) {
        uv_u[x] = u_val;
        uv_u[x + 1] = v_val;
      } else {
        uv_u[x / 2U] = u_val;
        v_row[x / 2U] = v_val;
      }
    }
  }
}

template <typename SampleT, unsigned Shift, bool SemiPlanar>
inline void convert_rgb32_422(const std::uint8_t* src, std::uint32_t width, std::uint32_t height,
                              bool is_rgba, const ColorInfo& color, std::uint8_t* y_plane,
                              std::size_t y_stride, std::uint8_t* uv_or_u,
                              std::size_t uv_or_u_stride, std::uint8_t* v_plane,
                              std::size_t v_stride) noexcept {
  const color_math::RgbToYuvFixedQ8 c = color_math::rgb_to_yuv_fixed_q8(color.matrix, color.range);
  const int r_idx = is_rgba ? 0 : 2;
  const int g_idx = 1;
  const int b_idx = is_rgba ? 2 : 0;
  const std::size_t src_stride = static_cast<std::size_t>(width) * 4U;

  for (std::uint32_t y = 0; y < height; ++y) {
    const std::uint8_t* srow = src + static_cast<std::size_t>(y) * src_stride;
    auto* y_dst = reinterpret_cast<SampleT*>(y_plane + static_cast<std::size_t>(y) * y_stride);
    auto* uv_u = reinterpret_cast<SampleT*>(uv_or_u + static_cast<std::size_t>(y) * uv_or_u_stride);
    SampleT* v_dst = nullptr;
    if constexpr (!SemiPlanar) {
      v_dst = reinterpret_cast<SampleT*>(v_plane + static_cast<std::size_t>(y) * v_stride);
    }

    for (std::uint32_t x = 0; x < width; x += 2) {
      const std::uint8_t* p0 = srow + static_cast<std::size_t>(x) * 4U;
      const std::uint8_t* p1 = p0 + 4U;

      const int r0 = p0[r_idx], g0 = p0[g_idx], b0 = p0[b_idx];
      const int r1 = p1[r_idx], g1 = p1[g_idx], b1 = p1[b_idx];

      y_dst[x] = pack_yuv_sample<SampleT, Shift>(rgb_to_y8(c, r0, g0, b0));
      y_dst[x + 1] = pack_yuv_sample<SampleT, Shift>(rgb_to_y8(c, r1, g1, b1));

      const int r_avg = (r0 + r1 + 1) / 2;
      const int g_avg = (g0 + g1 + 1) / 2;
      const int b_avg = (b0 + b1 + 1) / 2;

      const SampleT u_val = pack_yuv_sample<SampleT, Shift>(rgb_to_u8(c, r_avg, g_avg, b_avg));
      const SampleT v_val = pack_yuv_sample<SampleT, Shift>(rgb_to_v8(c, r_avg, g_avg, b_avg));
      if constexpr (SemiPlanar) {
        uv_u[x] = u_val;
        uv_u[x + 1] = v_val;
      } else {
        uv_u[x / 2U] = u_val;
        v_dst[x / 2U] = v_val;
      }
    }
  }
}

}  // namespace detail

inline void convert_rgb32_to_yuv420p(const std::uint8_t* src, std::uint32_t width,
                                     std::uint32_t height, bool is_rgba,
                                     const ColorInfo& color, std::uint8_t* y_plane,
                                     std::size_t y_stride, std::uint8_t* u_plane,
                                     std::size_t u_stride, std::uint8_t* v_plane,
                                     std::size_t v_stride) noexcept {
  detail::convert_rgb32_420<std::uint8_t, 0, false, false>(
      src, width, height, is_rgba, false, color, y_plane, y_stride, u_plane, u_stride, v_plane,
      v_stride);
}

inline void convert_rgb32_to_nv12(const std::uint8_t* src, std::uint32_t width,
                                  std::uint32_t height, bool is_rgba, const ColorInfo& color,
                                  std::uint8_t* y_plane, std::size_t y_stride,
                                  std::uint8_t* uv_plane, std::size_t uv_stride) noexcept {
  detail::convert_rgb32_420<std::uint8_t, 0, true, false>(
      src, width, height, is_rgba, false, color, y_plane, y_stride, uv_plane, uv_stride, nullptr,
      0);
}

inline void convert_rgb32_to_p010(const std::uint8_t* src, std::uint32_t width,
                                  std::uint32_t height, bool is_rgba, const ColorInfo& color,
                                  std::uint8_t* y_plane, std::size_t y_stride,
                                  std::uint8_t* uv_plane, std::size_t uv_stride) noexcept {
  detail::convert_rgb32_420<std::uint16_t, 8, true, false>(
      src, width, height, is_rgba, false, color, y_plane, y_stride, uv_plane, uv_stride, nullptr,
      0);
}

inline void convert_rgb32_to_p210(const std::uint8_t* src, std::uint32_t width,
                                  std::uint32_t height, bool is_rgba, const ColorInfo& color,
                                  std::uint8_t* y_plane, std::size_t y_stride,
                                  std::uint8_t* uv_plane, std::size_t uv_stride) noexcept {
  detail::convert_rgb32_422<std::uint16_t, 8, true>(
      src, width, height, is_rgba, color, y_plane, y_stride, uv_plane, uv_stride, nullptr, 0);
}

inline void convert_rgb32_to_yuv420p10le(const std::uint8_t* src, std::uint32_t width,
                                        std::uint32_t height, bool is_rgba,
                                        const ColorInfo& color, std::uint8_t* y_plane,
                                        std::size_t y_stride, std::uint8_t* u_plane,
                                        std::size_t u_stride, std::uint8_t* v_plane,
                                        std::size_t v_stride) noexcept {
  detail::convert_rgb32_420<std::uint16_t, 2, false, false>(
      src, width, height, is_rgba, false, color, y_plane, y_stride, u_plane, u_stride, v_plane,
      v_stride);
}

inline void convert_rgb32_to_yuv422p10le(const std::uint8_t* src, std::uint32_t width,
                                        std::uint32_t height, bool is_rgba,
                                        const ColorInfo& color, std::uint8_t* y_plane,
                                        std::size_t y_stride, std::uint8_t* u_plane,
                                        std::size_t u_stride, std::uint8_t* v_plane,
                                        std::size_t v_stride) noexcept {
  detail::convert_rgb32_422<std::uint16_t, 2, false>(
      src, width, height, is_rgba, color, y_plane, y_stride, u_plane, u_stride, v_plane, v_stride);
}

// BGRA8/RGBA8 -> 10-bit 4:4:4:4 YUVA444P10LE（ProRes 4444 / 4444 XQ 专用，零色度抽样，全范围 10-bit Alpha）。
inline void convert_rgb32_to_yuva444p10le(const std::uint8_t* src, std::uint32_t width,
                                          std::uint32_t height, bool is_rgba,
                                          bool is_premultiplied, const ColorInfo& color,
                                          std::uint8_t* y_plane, std::size_t y_stride,
                                          std::uint8_t* u_plane, std::size_t u_stride,
                                          std::uint8_t* v_plane, std::size_t v_stride,
                                          std::uint8_t* a_plane, std::size_t a_stride) noexcept {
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
    auto* a_dst = reinterpret_cast<std::uint16_t*>(a_plane + static_cast<std::size_t>(y) * a_stride);

    for (std::uint32_t x = 0; x < width; ++x) {
      const std::uint8_t* p = srow + static_cast<std::size_t>(x) * 4U;
      int r = p[r_idx];
      int g = p[g_idx];
      int b = p[b_idx];
      const int a = p[3];
      unpremultiply_rgb8(r, g, b, a, is_premultiplied);

      y_dst[x] = detail::pack_yuv_sample<std::uint16_t, 2>(detail::rgb_to_y8(c, r, g, b));
      u_dst[x] = detail::pack_yuv_sample<std::uint16_t, 2>(detail::rgb_to_u8(c, r, g, b));
      v_dst[x] = detail::pack_yuv_sample<std::uint16_t, 2>(detail::rgb_to_v8(c, r, g, b));
      // Alpha 平面采用 10-bit 全范围 [0, 1023]，确保 255 精确映射至 1023。
      a_dst[x] = static_cast<std::uint16_t>((static_cast<std::uint32_t>(a) * 1023U + 127U) / 255U);
    }
  }
}

// BGRA8/RGBA8 -> 主 YUV420P（直通 RGB）+ 辅灰度 YUV420P（Y=直通 Alpha [0..255], U=V=128），供 WebM VP9 Alpha 双流编码。
inline void convert_rgb32_to_yuv420p_with_alpha(
    const std::uint8_t* src, std::uint32_t width, std::uint32_t height, bool is_rgba,
    bool is_premultiplied, const ColorInfo& color, std::uint8_t* y_plane,
    std::size_t y_stride, std::uint8_t* u_plane, std::size_t u_stride, std::uint8_t* v_plane,
    std::size_t v_stride, std::uint8_t* ay_plane, std::size_t ay_stride, std::uint8_t* au_plane,
    std::size_t au_stride, std::uint8_t* av_plane, std::size_t av_stride) noexcept {
  detail::convert_rgb32_420<std::uint8_t, 0, false, true>(
      src, width, height, is_rgba, is_premultiplied, color, y_plane, y_stride, u_plane, u_stride,
      v_plane, v_stride, ay_plane, ay_stride, au_plane, au_stride, av_plane, av_stride);
}

}  // namespace yacut::core
