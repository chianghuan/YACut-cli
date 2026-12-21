// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

#include "yacut/core/color_math.hpp"
#include "yacut/editor/ops/ops.hpp"

namespace yacut::editor {
namespace {

std::uint8_t clamp_u8_i32(std::int32_t v) noexcept {
  if (v < 0) return 0;
  if (v > 255) return 255;
  return static_cast<std::uint8_t>(v);
}

void convert_planar_yuv_to_bgra_scalar(const std::uint8_t* src, std::uint32_t width,
                                       std::uint32_t height, hal::PixelFormat layout,
                                       const core::simd::IntMatrixQ13& m,
                                       std::uint8_t* dst) noexcept {
  const std::size_t y_size = static_cast<std::size_t>(width) * height;
  const bool full_x = (layout == hal::PixelFormat::yuv444p ||
                       layout == hal::PixelFormat::yuva444p);
  const bool half_y = (layout == hal::PixelFormat::yuv420p ||
                       layout == hal::PixelFormat::yuva420p);
  const bool has_alpha = pipeline::is_yuva_layout(layout);
  const std::uint32_t cw = full_x ? width : (width + 1U) / 2U;
  const std::uint32_t ch = half_y ? (height + 1U) / 2U : height;
  const std::size_t c_size = static_cast<std::size_t>(cw) * ch;
  const std::uint8_t* y_plane = src;
  const std::uint8_t* u_plane = src + y_size;
  const std::uint8_t* v_plane = u_plane + c_size;
  const std::uint8_t* a_plane = has_alpha ? (v_plane + c_size) : nullptr;
  const bool half_x = !full_x;

  for (std::uint32_t y = 0; y < height; ++y) {
    const std::uint32_t cy = half_y ? (y >> 1U) : y;
    const std::uint8_t* y_row = y_plane + static_cast<std::size_t>(y) * width;
    const std::uint8_t* u_row = u_plane + static_cast<std::size_t>(cy) * cw;
    const std::uint8_t* v_row = v_plane + static_cast<std::size_t>(cy) * cw;
    const std::uint8_t* a_row =
        a_plane != nullptr ? (a_plane + static_cast<std::size_t>(y) * width) : nullptr;
    std::uint8_t* out_row = dst + static_cast<std::size_t>(y) * width * 4U;
    for (std::uint32_t x = 0; x < width; ++x) {
      const std::uint32_t cx = half_x ? (x >> 1U) : x;
      const std::int32_t yd = static_cast<std::int32_t>(y_row[x]) - m.y_offset;
      const std::int32_t ud = static_cast<std::int32_t>(u_row[cx]) - 128;
      const std::int32_t vd = static_cast<std::int32_t>(v_row[cx]) - 128;
      const std::int32_t r = (yd * m.y_scale + vd * m.r_v + 4096) >> 13;
      const std::int32_t g = (yd * m.y_scale + ud * m.g_u + vd * m.g_v + 4096) >> 13;
      const std::int32_t b = (yd * m.y_scale + ud * m.b_u + 4096) >> 13;
      out_row[x * 4U + 0] = clamp_u8_i32(b);
      out_row[x * 4U + 1] = clamp_u8_i32(g);
      out_row[x * 4U + 2] = clamp_u8_i32(r);
      out_row[x * 4U + 3] = a_row != nullptr ? a_row[x] : 255U;
    }
  }
}

// 10-bit 紧凑平面 / 半平面（P010 MSB / YUV*10LE / YUVA*10LE LSB）CPU 高精度直出 BGRA8：
// 复用 core::color_math 单一事实源，完整执行 YUV→RGB、PQ/HLG EOTF + BT.2390 色调映射、
// 线性色域 3×3 + 亮度保持色域裁剪、目标 OETF 与 Premultiplied Alpha，与 GPU 渲染器语义一致。
void convert_10bit_yuv_to_bgra_cpu(const std::uint8_t* src, std::uint32_t width,
                                   std::uint32_t height, hal::PixelFormat layout,
                                   const hal::ColorInfo& src_color,
                                   const std::optional<hal::HdrStaticMetadata>& hdr_meta,
                                   const hal::ColorInfo& dst_color, std::uint8_t* dst) noexcept {
  const bool is_p010 = (layout == hal::PixelFormat::p010);
  const bool full_x = (layout == hal::PixelFormat::yuv444p10le ||
                       layout == hal::PixelFormat::yuva444p10le);
  const bool half_y = (is_p010 || layout == hal::PixelFormat::yuv420p10le ||
                       layout == hal::PixelFormat::yuva420p10le);
  const bool has_alpha = pipeline::is_yuva_layout(layout);
  const std::uint32_t cw = full_x ? width : (width + 1U) / 2U;
  const std::uint32_t ch = half_y ? (height + 1U) / 2U : height;
  const std::size_t y_samples = static_cast<std::size_t>(width) * height;
  const std::size_t c_samples = static_cast<std::size_t>(cw) * ch;

  const auto* y_plane = reinterpret_cast<const std::uint16_t*>(src);
  const auto* uv_plane = is_p010 ? (y_plane + y_samples) : nullptr;
  const auto* u_plane = is_p010 ? nullptr : (y_plane + y_samples);
  const auto* v_plane = is_p010 ? nullptr : (u_plane + c_samples);
  const auto* a_plane = has_alpha ? (v_plane + c_samples) : nullptr;

  const core::color_math::YuvToRgbCoeffs yuv =
      core::color_math::yuv_to_rgb_coeffs(src_color.matrix, src_color.range, true, is_p010);
  const float norm_scale = is_p010 ? (1.0F / 65472.0F) : (1.0F / 1023.0F);

  const hal::ColorPrimaries sp = core::color_math::effective_primaries(src_color.primaries);
  const hal::ColorPrimaries dp = core::color_math::effective_primaries(dst_color.primaries);
  const bool need_gamut = (sp != dp);
  const core::color_math::Mat3 gm =
      need_gamut ? core::color_math::gamut_matrix(sp, dp) : core::color_math::Mat3{};
  const std::uint32_t src_tf = core::color_math::transfer_code(src_color.transfer);
  const std::uint32_t dst_tf = core::color_math::transfer_code(dst_color.transfer);
  const bool is_hdr = core::color_math::is_hdr_transfer_code(src_tf);
  const bool need_color = is_hdr || need_gamut || (src_tf != dst_tf);
  const float peak_nits = core::color_math::effective_hdr_peak_nits(src_color.transfer, hdr_meta);
  const bool dst_premult = (dst_color.alpha == hal::AlphaMode::premultiplied);
  const bool half_x = !full_x;

  for (std::uint32_t row = 0; row < height; ++row) {
    const std::uint32_t cy = half_y ? (row >> 1U) : row;
    const std::uint16_t* y_row = y_plane + static_cast<std::size_t>(row) * width;
    const std::uint16_t* uv_row =
        is_p010 ? (uv_plane + static_cast<std::size_t>(cy) * cw * 2U) : nullptr;
    const std::uint16_t* u_row = is_p010 ? nullptr : (u_plane + static_cast<std::size_t>(cy) * cw);
    const std::uint16_t* v_row = is_p010 ? nullptr : (v_plane + static_cast<std::size_t>(cy) * cw);
    const std::uint16_t* a_row =
        has_alpha ? (a_plane + static_cast<std::size_t>(row) * width) : nullptr;
    std::uint8_t* out_row = dst + static_cast<std::size_t>(row) * width * 4U;

    for (std::uint32_t x = 0; x < width; ++x) {
      const std::uint32_t cx = half_x ? (x >> 1U) : x;
      const float y_norm = static_cast<float>(y_row[x]) * norm_scale;
      const float u_norm =
          static_cast<float>(is_p010 ? uv_row[cx * 2U + 0U] : u_row[cx]) * norm_scale;
      const float v_norm =
          static_cast<float>(is_p010 ? uv_row[cx * 2U + 1U] : v_row[cx]) * norm_scale;

      const float y_val = (y_norm - yuv.y_offset) * yuv.y_scale;
      const float cb = (u_norm - yuv.chroma_zero) * yuv.chroma_scale;
      const float cr = (v_norm - yuv.chroma_zero) * yuv.chroma_scale;
      float r = std::clamp(y_val + yuv.r_v * cr, 0.0F, 1.0F);
      float g = std::clamp(y_val + yuv.g_u * cb + yuv.g_v * cr, 0.0F, 1.0F);
      float b = std::clamp(y_val + yuv.b_u * cb, 0.0F, 1.0F);

      if (need_color) {
        if (is_hdr) {
          const auto lin = core::color_math::hdr_to_sdr_linear_rgb(r, g, b, src_tf, peak_nits);
          r = lin[0];
          g = lin[1];
          b = lin[2];
        } else {
          r = core::color_math::to_linear(r, src_tf);
          g = core::color_math::to_linear(g, src_tf);
          b = core::color_math::to_linear(b, src_tf);
        }
        if (need_gamut) {
          const float nr = gm.m[0][0] * r + gm.m[0][1] * g + gm.m[0][2] * b;
          const float ng = gm.m[1][0] * r + gm.m[1][1] * g + gm.m[1][2] * b;
          const float nb = gm.m[2][0] * r + gm.m[2][1] * g + gm.m[2][2] * b;
          if (is_hdr) {
            const auto clipped = core::color_math::gamut_clip_preserve_luma_bt709(nr, ng, nb);
            r = clipped[0];
            g = clipped[1];
            b = clipped[2];
          } else {
            r = std::clamp(nr, 0.0F, 1.0F);
            g = std::clamp(ng, 0.0F, 1.0F);
            b = std::clamp(nb, 0.0F, 1.0F);
          }
        }
        r = core::color_math::from_linear(std::clamp(r, 0.0F, 1.0F), dst_tf);
        g = core::color_math::from_linear(std::clamp(g, 0.0F, 1.0F), dst_tf);
        b = core::color_math::from_linear(std::clamp(b, 0.0F, 1.0F), dst_tf);
      }

      const float a = has_alpha ? std::clamp(static_cast<float>(a_row[x]) * norm_scale, 0.0F, 1.0F)
                                : 1.0F;
      if (dst_premult && has_alpha) {
        r *= a;
        g *= a;
        b *= a;
      }
      out_row[x * 4U + 0U] =
          static_cast<std::uint8_t>(std::lround(std::clamp(b, 0.0F, 1.0F) * 255.0F));
      out_row[x * 4U + 1U] =
          static_cast<std::uint8_t>(std::lround(std::clamp(g, 0.0F, 1.0F) * 255.0F));
      out_row[x * 4U + 2U] =
          static_cast<std::uint8_t>(std::lround(std::clamp(r, 0.0F, 1.0F) * 255.0F));
      out_row[x * 4U + 3U] = static_cast<std::uint8_t>(std::lround(a * 255.0F));
    }
  }
}

core::simd::IntMatrixQ13 select_yuv_matrix(const hal::ColorInfo& color) noexcept {
  return core::color_math::yuv_to_rgb_q13(color.matrix, color.range);
}

// CPU 兜底色彩归一化：精确区分 sRGB / BT.709 / PQ / HLG + BT.2390 HDR→SDR + Primaries 3×3 + Premultiplied Alpha。
void apply_color_and_premult_bgra_cpu(std::uint8_t* bgra, std::size_t pixel_count,
                                      const hal::ColorInfo& src,
                                      const std::optional<hal::HdrStaticMetadata>& hdr_meta,
                                      const hal::ColorInfo& dst, bool source_has_alpha,
                                      float luminance_scale = 1.0F) noexcept {
  const hal::ColorPrimaries sp = core::color_math::effective_primaries(src.primaries);
  const hal::ColorPrimaries dp = core::color_math::effective_primaries(dst.primaries);
  const bool need_gamut = (sp != dp);
  const std::uint32_t src_tf = core::color_math::transfer_code(src.transfer);
  const std::uint32_t dst_tf = core::color_math::transfer_code(dst.transfer);
  const bool is_hdr = core::color_math::is_hdr_transfer_code(src_tf);
  const bool need_luma_scale = std::abs(luminance_scale - 1.0F) > 1e-4F;
  const bool need_transfer = is_hdr || (src_tf != dst_tf) || need_luma_scale;
  const bool need_color = need_gamut || need_transfer;
  const bool src_premult = !source_has_alpha || (src.alpha == hal::AlphaMode::premultiplied);
  const bool dst_premult = (dst.alpha == hal::AlphaMode::premultiplied);

  if (!need_color && src_premult == dst_premult) {
    return;
  }

  const float peak_nits = core::color_math::effective_hdr_peak_nits(src.transfer, hdr_meta);
  const core::color_math::Mat3 gm = need_gamut ? core::color_math::gamut_matrix(sp, dp)
                                               : core::color_math::Mat3{};
  const core::color_math::TransferLuts& luts = core::color_math::transfer_luts();
  const float* to_lin = (src_tf == core::color_math::kTransferSrgb)
                            ? luts.u8_to_linear_srgb.data()
                            : luts.u8_to_linear_bt709.data();
  const std::uint8_t* from_lin = (dst_tf == core::color_math::kTransferSrgb)
                                     ? luts.linear_to_u8_srgb.data()
                                     : luts.linear_to_u8_bt709.data();
  const bool src_is_linear = (src_tf == core::color_math::kTransferLinear);
  const bool dst_is_linear = (dst_tf == core::color_math::kTransferLinear);

  auto* bgra32 = reinterpret_cast<std::uint32_t*>(bgra);
  for (std::size_t i = 0; i < pixel_count; ++i) {
    const std::uint32_t word = bgra32[i];
    const std::uint8_t a_u8 = static_cast<std::uint8_t>(word >> 24U);
    std::uint8_t b_u8 = static_cast<std::uint8_t>(word & 0xFFU);
    std::uint8_t g_u8 = static_cast<std::uint8_t>((word >> 8U) & 0xFFU);
    std::uint8_t r_u8 = static_cast<std::uint8_t>((word >> 16U) & 0xFFU);
    if (!need_color) {
      if (dst_premult && !src_premult && a_u8 < 255U) {
        b_u8 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(b_u8) * a_u8 + 127U) / 255U);
        g_u8 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(g_u8) * a_u8 + 127U) / 255U);
        r_u8 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(r_u8) * a_u8 + 127U) / 255U);
        bgra32[i] = (static_cast<std::uint32_t>(a_u8) << 24U) |
                    (static_cast<std::uint32_t>(r_u8) << 16U) |
                    (static_cast<std::uint32_t>(g_u8) << 8U) | b_u8;
      }
      continue;
    }

    if (src_premult && a_u8 > 0U && a_u8 < 255U) {
      b_u8 = static_cast<std::uint8_t>(std::min<std::uint32_t>(255U, (b_u8 * 255U + a_u8 / 2U) / a_u8));
      g_u8 = static_cast<std::uint8_t>(std::min<std::uint32_t>(255U, (g_u8 * 255U + a_u8 / 2U) / a_u8));
      r_u8 = static_cast<std::uint8_t>(std::min<std::uint32_t>(255U, (r_u8 * 255U + a_u8 / 2U) / a_u8));
    }
    float r = 0.0F;
    float g = 0.0F;
    float b = 0.0F;
    if (is_hdr) {
      const auto lin = core::color_math::hdr_to_sdr_linear_rgb(
          static_cast<float>(r_u8) * (1.0F / 255.0F), static_cast<float>(g_u8) * (1.0F / 255.0F),
          static_cast<float>(b_u8) * (1.0F / 255.0F), src_tf, peak_nits);
      r = lin[0];
      g = lin[1];
      b = lin[2];
    } else {
      r = src_is_linear ? (static_cast<float>(r_u8) * (1.0F / 255.0F)) : to_lin[r_u8];
      g = src_is_linear ? (static_cast<float>(g_u8) * (1.0F / 255.0F)) : to_lin[g_u8];
      b = src_is_linear ? (static_cast<float>(b_u8) * (1.0F / 255.0F)) : to_lin[b_u8];
    }
    if (need_gamut) {
      const float nr = gm.m[0][0] * r + gm.m[0][1] * g + gm.m[0][2] * b;
      const float ng = gm.m[1][0] * r + gm.m[1][1] * g + gm.m[1][2] * b;
      const float nb = gm.m[2][0] * r + gm.m[2][1] * g + gm.m[2][2] * b;
      if (is_hdr) {
        const auto clipped = core::color_math::gamut_clip_preserve_luma_bt709(nr, ng, nb);
        r = clipped[0];
        g = clipped[1];
        b = clipped[2];
      } else {
        r = nr;
        g = ng;
        b = nb;
      }
    }
    if (need_luma_scale) {
      r *= luminance_scale;
      g *= luminance_scale;
      b *= luminance_scale;
    }
    const float cr = std::clamp(r, 0.0F, 1.0F);
    const float cg = std::clamp(g, 0.0F, 1.0F);
    const float cb = std::clamp(b, 0.0F, 1.0F);
    if (dst_is_linear) {
      r_u8 = static_cast<std::uint8_t>(std::lround(cr * 255.0F));
      g_u8 = static_cast<std::uint8_t>(std::lround(cg * 255.0F));
      b_u8 = static_cast<std::uint8_t>(std::lround(cb * 255.0F));
    } else {
      r_u8 = from_lin[static_cast<std::size_t>(std::lround(cr * 4095.0F))];
      g_u8 = from_lin[static_cast<std::size_t>(std::lround(cg * 4095.0F))];
      b_u8 = from_lin[static_cast<std::size_t>(std::lround(cb * 4095.0F))];
    }
    if (dst_premult && a_u8 < 255U) {
      b_u8 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(b_u8) * a_u8 + 127U) / 255U);
      g_u8 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(g_u8) * a_u8 + 127U) / 255U);
      r_u8 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(r_u8) * a_u8 + 127U) / 255U);
    }
    bgra32[i] = (static_cast<std::uint32_t>(a_u8) << 24U) |
                (static_cast<std::uint32_t>(r_u8) << 16U) |
                (static_cast<std::uint32_t>(g_u8) << 8U) | b_u8;
  }
}

}  // namespace

NormalizedDimensions compute_normalized_dimensions(const DynamicDecodedPacket& pkt) noexcept {
  if (pkt.width == 0 || pkt.height == 0) {
    return {};
  }
  const auto mid_w = static_cast<std::uint32_t>(
      std::max<long long>(1, static_cast<long long>(std::llround(pkt.width * pkt.sar_scale_x))));
  const auto mid_h = static_cast<std::uint32_t>(
      std::max<long long>(1, static_cast<long long>(std::llround(pkt.height * pkt.sar_scale_y))));
  const bool swap_wh = (pkt.rotation_cw == 90 || pkt.rotation_cw == 270);
  NormalizedDimensions dims;
  dims.width = swap_wh ? mid_h : mid_w;
  dims.height = swap_wh ? mid_w : mid_h;
  dims.needs_transform = pkt.rotation_cw != 0 || pkt.flip_horizontal ||
                         std::abs(pkt.sar_scale_x - 1.0) > 1e-4 ||
                         std::abs(pkt.sar_scale_y - 1.0) > 1e-4;
  return dims;
}

void transform_bgra_cpu(const std::uint8_t* src, std::uint32_t src_w, std::uint32_t src_h,
                        double scale_x, double scale_y, bool flip_h, int rotation_cw,
                        std::uint8_t* dst, std::uint32_t dst_w, std::uint32_t dst_h) noexcept {
  const double mid_w =
      std::max<double>(1.0, static_cast<double>(std::llround(src_w * scale_x)));
  const double mid_h =
      std::max<double>(1.0, static_cast<double>(std::llround(src_h * scale_y)));
  const auto sw_max = static_cast<std::int32_t>(src_w - 1U);
  const auto sh_max = static_cast<std::int32_t>(src_h - 1U);
  for (std::uint32_t dy = 0; dy < dst_h; ++dy) {
    std::uint8_t* dst_row = dst + static_cast<std::size_t>(dy) * dst_w * 4U;
    for (std::uint32_t dx = 0; dx < dst_w; ++dx) {
      double mx = static_cast<double>(dx) + 0.5;
      double my = static_cast<double>(dy) + 0.5;
      switch (rotation_cw) {
        case 90: {
          const double ox = my;
          const double oy = mid_h - mx;
          mx = ox;
          my = oy;
          break;
        }
        case 180:
          mx = mid_w - mx;
          my = mid_h - my;
          break;
        case 270: {
          const double ox = mid_w - my;
          const double oy = mx;
          mx = ox;
          my = oy;
          break;
        }
        default:
          break;
      }
      if (flip_h) {
        mx = mid_w - mx;
      }
      const double u = std::clamp(mx / scale_x - 0.5, 0.0, static_cast<double>(sw_max));
      const double v = std::clamp(my / scale_y - 0.5, 0.0, static_cast<double>(sh_max));
      const auto x0 = static_cast<std::int32_t>(std::floor(u));
      const auto y0 = static_cast<std::int32_t>(std::floor(v));
      const std::int32_t x1 = std::min(x0 + 1, sw_max);
      const std::int32_t y1 = std::min(y0 + 1, sh_max);
      const float fx = static_cast<float>(u - static_cast<double>(x0));
      const float fy = static_cast<float>(v - static_cast<double>(y0));
      const float w00 = (1.0F - fx) * (1.0F - fy);
      const float w10 = fx * (1.0F - fy);
      const float w01 = (1.0F - fx) * fy;
      const float w11 = fx * fy;

      const std::uint8_t* p00 =
          src + (static_cast<std::size_t>(y0) * src_w + static_cast<std::size_t>(x0)) * 4U;
      const std::uint8_t* p10 =
          src + (static_cast<std::size_t>(y0) * src_w + static_cast<std::size_t>(x1)) * 4U;
      const std::uint8_t* p01 =
          src + (static_cast<std::size_t>(y1) * src_w + static_cast<std::size_t>(x0)) * 4U;
      const std::uint8_t* p11 =
          src + (static_cast<std::size_t>(y1) * src_w + static_cast<std::size_t>(x1)) * 4U;
      for (int ch = 0; ch < 4; ++ch) {
        const float val = static_cast<float>(p00[ch]) * w00 + static_cast<float>(p10[ch]) * w10 +
                          static_cast<float>(p01[ch]) * w01 + static_cast<float>(p11[ch]) * w11;
        dst_row[static_cast<std::size_t>(dx) * 4U + static_cast<std::size_t>(ch)] =
            clamp_u8_i32(static_cast<std::int32_t>(std::lround(val)));
      }
    }
  }
}

void apply_idt_lut_bgra_cpu(std::uint8_t* bgra, std::size_t pixel_count,
                            const core::BakedColorLut3D& lut, const hal::ColorInfo& src_color,
                            const hal::ColorInfo& dst_color, bool source_has_alpha) noexcept {
  const std::uint32_t dst_tf = core::color_math::transfer_code(dst_color.transfer);
  const bool src_premult = source_has_alpha && (src_color.alpha == hal::AlphaMode::premultiplied);
  const bool dst_premult = source_has_alpha && (dst_color.alpha == hal::AlphaMode::premultiplied);
  for (std::size_t i = 0; i < pixel_count; ++i) {
    std::uint8_t* px = bgra + i * 4U;
    float b = static_cast<float>(px[0]) / 255.0F;
    float g = static_cast<float>(px[1]) / 255.0F;
    float r = static_cast<float>(px[2]) / 255.0F;
    const float a = source_has_alpha ? (static_cast<float>(px[3]) / 255.0F) : 1.0F;
    if (src_premult) {
      if (a > 1e-5F) {
        const float inv_a = 1.0F / a;
        r *= inv_a;
        g *= inv_a;
        b *= inv_a;
      } else {
        r = g = b = 0.0F;
      }
    }
    const auto lin = lut.evaluate(r, g, b);
    auto enc = core::color_math::linear_to_encoded_rgb(lin[0], lin[1], lin[2], dst_tf);
    if (dst_premult) {
      enc[0] *= a;
      enc[1] *= a;
      enc[2] *= a;
    }
    px[0] = static_cast<std::uint8_t>(std::clamp(std::lround(enc[2] * 255.0F), 0L, 255L));
    px[1] = static_cast<std::uint8_t>(std::clamp(std::lround(enc[1] * 255.0F), 0L, 255L));
    px[2] = static_cast<std::uint8_t>(std::clamp(std::lround(enc[0] * 255.0F), 0L, 255L));
    px[3] = source_has_alpha ? px[3] : 255U;
  }
}

core::Status convert_cpu_packet_to_bgra(const DynamicDecodedPacket& pkt,
                                        const hal::ColorInfo& target_color, std::uint8_t* dst_bgra,
                                        const hal::ColorInfo* src_color_override,
                                        const core::BakedColorLut3D* active_lut) noexcept {
  if (!pkt.raw_frame.valid() || pkt.width == 0 || pkt.height == 0 || dst_bgra == nullptr ||
      pkt.kind != hal::TextureKind::cpu_buffer) {
    return core::ErrorCode::invalid_argument;
  }
  const auto* src_bytes = static_cast<const std::uint8_t*>(pkt.raw_frame.payload());
  if (src_bytes == nullptr) {
    return core::ErrorCode::invalid_argument;
  }
  const hal::ColorInfo& effective_src =
      src_color_override != nullptr ? *src_color_override : pkt.color;

  if (pipeline::is_10bit_layout(pkt.layout)) {
    convert_10bit_yuv_to_bgra_cpu(src_bytes, pkt.width, pkt.height, pkt.layout, effective_src,
                                  pkt.hdr_metadata, target_color, dst_bgra);
    if (active_lut != nullptr && active_lut->valid()) {
      apply_idt_lut_bgra_cpu(dst_bgra, static_cast<std::size_t>(pkt.width) * pkt.height,
                             *active_lut, target_color, target_color,
                             pipeline::has_alpha_layout(pkt.layout));
    }
    return {};
  }

  if (pkt.layout == hal::PixelFormat::yuv420p || pkt.layout == hal::PixelFormat::nv12) {
    const std::size_t y_size = static_cast<std::size_t>(pkt.width) * pkt.height;
    const std::size_t cw = (pkt.width + 1U) / 2U;
    const std::size_t ch = (pkt.height + 1U) / 2U;
    core::simd::YuvToRgbParams p{};
    p.y_plane = src_bytes;
    p.y_stride = pkt.width;
    p.nv12 = (pkt.layout == hal::PixelFormat::nv12);
    if (p.nv12) {
      p.u_plane = src_bytes + y_size;
      p.u_stride = cw * 2U;
    } else {
      p.u_plane = src_bytes + y_size;
      p.u_stride = cw;
      p.v_plane = src_bytes + y_size + cw * ch;
      p.v_stride = cw;
    }
    p.dst = dst_bgra;
    p.dst_stride = static_cast<std::size_t>(pkt.width) * 4U;
    p.width = pkt.width;
    p.height = pkt.height;
    p.matrix = select_yuv_matrix(effective_src);
    p.dst_bgra = true;
    core::simd::yuv420_to_rgb32(p);
  } else if (pkt.layout == hal::PixelFormat::yuv422p ||
             pkt.layout == hal::PixelFormat::yuv444p ||
             pipeline::is_yuva_layout(pkt.layout)) {
    convert_planar_yuv_to_bgra_scalar(src_bytes, pkt.width, pkt.height, pkt.layout,
                                      select_yuv_matrix(effective_src), dst_bgra);
  } else if (pkt.layout == hal::PixelFormat::bgra8) {
    std::memcpy(dst_bgra, src_bytes, static_cast<std::size_t>(pkt.width) * pkt.height * 4U);
  } else if (pkt.layout == hal::PixelFormat::rgba8) {
    const std::size_t n = static_cast<std::size_t>(pkt.width) * pkt.height;
    for (std::size_t i = 0; i < n; ++i) {
      dst_bgra[i * 4 + 0] = src_bytes[i * 4 + 2];
      dst_bgra[i * 4 + 1] = src_bytes[i * 4 + 1];
      dst_bgra[i * 4 + 2] = src_bytes[i * 4 + 0];
      dst_bgra[i * 4 + 3] = src_bytes[i * 4 + 3];
    }
  } else {
    return core::ErrorCode::unsupported_format;
  }

  const bool source_has_alpha = pipeline::has_alpha_layout(pkt.layout);
  if (active_lut != nullptr && active_lut->valid()) {
    apply_idt_lut_bgra_cpu(dst_bgra, static_cast<std::size_t>(pkt.width) * pkt.height, *active_lut,
                           effective_src, target_color, source_has_alpha);
  } else {
    apply_color_and_premult_bgra_cpu(dst_bgra, static_cast<std::size_t>(pkt.width) * pkt.height,
                                     effective_src, pkt.hdr_metadata, target_color,
                                     source_has_alpha);
  }
  return {};
}

core::Status normalize_cpu_packet_to_bgra(const DynamicDecodedPacket& pkt,
                                          const hal::ColorInfo& target_color,
                                          std::vector<std::uint8_t>& dst_bgra,
                                          std::uint32_t& out_width, std::uint32_t& out_height,
                                          std::vector<std::uint8_t>* scratch) {
  const NormalizedDimensions dims = compute_normalized_dimensions(pkt);
  if (dims.width == 0 || dims.height == 0) {
    return core::ErrorCode::invalid_argument;
  }
  out_width = dims.width;
  out_height = dims.height;

  if (!dims.needs_transform) {
    dst_bgra.resize(static_cast<std::size_t>(pkt.width) * pkt.height * 4U);
    return convert_cpu_packet_to_bgra(pkt, target_color, dst_bgra.data());
  }

  std::vector<std::uint8_t> local_scratch;
  std::vector<std::uint8_t>& pre = scratch != nullptr ? *scratch : local_scratch;
  pre.resize(static_cast<std::size_t>(pkt.width) * pkt.height * 4U);
  if (const core::Status st = convert_cpu_packet_to_bgra(pkt, target_color, pre.data()); !st.ok()) {
    return st;
  }
  dst_bgra.resize(static_cast<std::size_t>(dims.width) * dims.height * 4U);
  transform_bgra_cpu(pre.data(), pkt.width, pkt.height, pkt.sar_scale_x, pkt.sar_scale_y,
                     pkt.flip_horizontal, pkt.rotation_cw, dst_bgra.data(), dims.width,
                     dims.height);
  return {};
}

// ColorNormalizeOp：把解码帧统一到 BGRA8 / BT.709 工作色彩空间，并完成 SAR 缩放与朝向修正。
// GPU 直接支持输入格式时零回读；否则走 CPU SIMD/标量路径，必要时再上传回 GPU。
core::Task<core::NodeOutputs> eval_color_normalize(OpContext& ctx, const core::ColorNormalizeOp& op,
                                                   std::span<const core::EvaluatedInput> inputs,
                                                   const core::VideoToken& token) {
  if (inputs.empty() || inputs[0].status != core::ExecStatus::ok || !inputs[0].frame.valid()) {
    co_return inputs.empty()
        ? core::NodeOutputs::missing()
        : core::NodeOutputs::status_only(inputs[0].status, inputs[0].error);
  }
  if (token.expired_for_playback()) {
    co_return core::NodeOutputs::skipped();
  }
  const auto* pkt = inputs[0].frame.as<DynamicDecodedPacket>();
  if (pkt == nullptr || !pkt->raw_frame.valid() || pkt->width == 0 || pkt->height == 0) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }

  const NormalizedDimensions dims = compute_normalized_dimensions(*pkt);
  std::uint32_t out_w = dims.width;
  std::uint32_t out_h = dims.height;
  // 输出约束反向分辨率推导：严格等比降采样到建图期静态分桶上限，不改变宽高比与画布几何。
  if (op.max_output_width > 0U && op.max_output_height > 0U &&
      (out_w > op.max_output_width || out_h > op.max_output_height)) {
    const double sx = static_cast<double>(op.max_output_width) / static_cast<double>(out_w);
    const double sy = static_cast<double>(op.max_output_height) / static_cast<double>(out_h);
    const double s = std::min(sx, sy);
    out_w = std::clamp<std::uint32_t>(
        static_cast<std::uint32_t>(std::lround(static_cast<double>(out_w) * s)), 2U, dims.width);
    out_h = std::clamp<std::uint32_t>(
        static_cast<std::uint32_t>(std::lround(static_cast<double>(out_h) * s)), 2U, dims.height);
  }
  const bool needs_transform = dims.needs_transform || (out_w != dims.width) || (out_h != dims.height);

  const hal::ColorInfo effective_src_color =
      ctx.resolve_asset_source_color(op.asset_id, pkt->color);

  hal::IColorConvertRenderer* color_renderer = ctx.renderer.color_convert_renderer();
  if (color_renderer != nullptr && pkt->layout != hal::PixelFormat::unknown &&
      color_renderer->supports_input(pkt->layout)) {
    hal::ExternalTexture ext;
    ext.native_handle = pkt->raw_frame.payload();
    ext.kind = pkt->kind;
    ext.format = pkt->layout;
    ext.width = pkt->width;
    ext.height = pkt->height;
    ext.color = effective_src_color;
    ext.owner = pkt->raw_frame;
    auto imported = ctx.renderer.context().import_texture(ext);
    if (imported) {
      hal::ColorConvertRequest req;
      req.input = std::move(imported.value().frame);
      req.output_width = out_w;
      req.output_height = out_h;
      req.output_format = ctx.working_format();
      req.output_color = ctx.working_color();
      req.hdr_metadata = pkt->hdr_metadata;
      req.rotation_cw = pkt->rotation_cw;
      req.flip_horizontal = pkt->flip_horizontal;
      req.preserve_hdr_linear =
          ctx.runtime.working_hdr_passthrough && (req.output_format == hal::PixelFormat::rgba16f);
      if (auto asset_idt = ctx.resolve_asset_idt_lut(op.asset_id, req.output_color.primaries)) {
        req.color_lut = std::move(asset_idt);
      } else if (ctx.runtime.color_backend != nullptr &&
                 req.output_format == hal::PixelFormat::rgba16f) {
        req.color_lut = ctx.runtime.color_backend->bake_input_lut(effective_src_color,
                                                                  req.output_color.primaries);
      }
      auto converted = co_await color_renderer->render(req, token);
      if (!converted) {
        co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
      }
      co_return core::NodeOutputs::single(std::move(converted.value().frame));
    }
    // GPU 导入失败：仅当原始载荷为 CPU 缓冲时回退至下方 CPU 归一化路径。
    if (pkt->kind != hal::TextureKind::cpu_buffer) {
      co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
    }
  }

  // CPU SIMD / 标量归一化兜底（支持 YUV420P / NV12 / YUV422P / YUV444P / BGRA8 / RGBA8）。
  // 显式校验 cpu_buffer，杜绝将平台句柄结构体指针误当像素字节流解引用。
  if (pkt->kind != hal::TextureKind::cpu_buffer) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }
  core::BufferHandle dst_h = ctx.cpu_bgra_pool(pkt->width, pkt->height).acquire();
  if (!dst_h.valid()) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }
  auto cpu_idt_lut = ctx.resolve_asset_idt_lut(op.asset_id, kWorkingColor.primaries);
  if (cpu_idt_lut == nullptr && ctx.runtime.color_backend != nullptr) {
    cpu_idt_lut =
        ctx.runtime.color_backend->bake_input_lut(effective_src_color, kWorkingColor.primaries);
  }
  const float eff_luma_scale =
      (ctx.runtime.working_hdr_passthrough && std::isfinite(op.luminance_scale) &&
       op.luminance_scale > 0.0)
          ? static_cast<float>(op.luminance_scale)
          : 1.0F;
  auto* dst_storage = hal::texture_storage_cast<CpuTextureStorage>(dst_h.data());
  if (!convert_cpu_packet_to_bgra(*pkt, kWorkingColor, dst_storage->pixels.data(),
                                  &effective_src_color, cpu_idt_lut.get())
           .ok()) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }
  if (std::abs(eff_luma_scale - 1.0F) > 1e-4F) {
    apply_color_and_premult_bgra_cpu(dst_storage->pixels.data(),
                                     static_cast<std::size_t>(pkt->width) * pkt->height,
                                     kWorkingColor, std::nullopt, kWorkingColor,
                                     pipeline::has_alpha_layout(pkt->layout), eff_luma_scale);
  }
  dst_storage->color = kWorkingColor;

  core::FrameRef result_frame(std::move(dst_h));
  if (needs_transform) {
    core::BufferHandle xf_h = ctx.cpu_bgra_pool(out_w, out_h).acquire();
    if (!xf_h.valid()) {
      co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
    }
    auto* xf_storage = hal::texture_storage_cast<CpuTextureStorage>(xf_h.data());
    const auto* pre = hal::texture_storage_cast<CpuTextureStorage>(result_frame.payload());
    transform_bgra_cpu(pre->pixels.data(), pkt->width, pkt->height, pkt->sar_scale_x,
                       pkt->sar_scale_y, pkt->flip_horizontal, pkt->rotation_cw,
                       xf_storage->pixels.data(), out_w, out_h);
    xf_storage->color = kWorkingColor;
    result_frame = core::FrameRef(std::move(xf_h));
  }

  // 若当前挂载了 GPU 渲染器但输入是 GPU 不直接支持的格式（如 yuv444p），
  // 将 CPU 归一化后的 BGRA8 帧上传为 GPU native_texture，并在 float16 工作空间下转为 rgba16f 线性。
  if (color_renderer != nullptr) {
    const auto* cpu_tex = hal::texture_storage_cast<CpuTextureStorage>(result_frame.payload());
    hal::ExternalTexture ext;
    ext.native_handle = cpu_tex->pixels.data();
    ext.kind = hal::TextureKind::cpu_buffer;
    ext.format = hal::PixelFormat::bgra8;
    ext.width = out_w;
    ext.height = out_h;
    ext.color = kWorkingColor;
    ext.owner = result_frame;
    auto imported = ctx.renderer.context().import_texture(ext);
    if (imported) {
      if (ctx.working_format() == hal::PixelFormat::rgba16f) {
        hal::ColorConvertRequest req;
        req.input = std::move(imported.value().frame);
        req.output_width = out_w;
        req.output_height = out_h;
        req.output_format = hal::PixelFormat::rgba16f;
        req.output_color = ctx.working_color();
        auto converted = co_await color_renderer->render(req, token);
        if (converted) {
          co_return core::NodeOutputs::single(std::move(converted.value().frame));
        }
        co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
      }
      co_return core::NodeOutputs::single(std::move(imported.value().frame));
    }
  }
  co_return core::NodeOutputs::single(std::move(result_frame));
}

}  // namespace yacut::editor
