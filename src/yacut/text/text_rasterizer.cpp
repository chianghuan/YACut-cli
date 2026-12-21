// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/text/text_rasterizer.hpp"
#include "yacut/text/text_rasterizer_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <utility>

namespace yacut::text {
namespace {

constexpr float kPiF = 3.14159265358979323846F;

struct DirtyRect {
  int x0 = std::numeric_limits<int>::max();
  int y0 = std::numeric_limits<int>::max();
  int x1 = 0;
  int y1 = 0;

  void expand(int rx0, int ry0, int rx1, int ry1, int max_w, int max_h) noexcept {
    rx0 = std::clamp(rx0, 0, max_w);
    ry0 = std::clamp(ry0, 0, max_h);
    rx1 = std::clamp(rx1, 0, max_w);
    ry1 = std::clamp(ry1, 0, max_h);
    if (rx0 < rx1 && ry0 < ry1) {
      x0 = std::min(x0, rx0);
      y0 = std::min(y0, ry0);
      x1 = std::max(x1, rx1);
      y1 = std::max(y1, ry1);
    }
  }

  [[nodiscard]] bool empty() const noexcept { return x0 >= x1 || y0 >= y1; }
};

inline std::uint8_t div255_u32(std::uint32_t x) noexcept {
  const std::uint32_t t = x + 128U;
  return static_cast<std::uint8_t>((t + (t >> 8U)) >> 8U);
}

inline std::uint8_t float_to_u8(float v) noexcept {
  if (v <= 0.0F) return 0U;
  if (v >= 1.0F) return 255U;
  return static_cast<std::uint8_t>(v * 255.0F + 0.5F);
}

inline void blend_premul_pixel_u8(std::uint8_t* dst, std::uint8_t sr, std::uint8_t sg,
                                  std::uint8_t sb, std::uint8_t sa) noexcept {
  if (sa == 0U) return;
  if (sa == 255U || dst[3] == 0U) {
    dst[0] = sr;
    dst[1] = sg;
    dst[2] = sb;
    dst[3] = sa;
    return;
  }
  const std::uint32_t inv = 255U - static_cast<std::uint32_t>(sa);
  dst[0] = static_cast<std::uint8_t>(
      std::min<std::uint32_t>(255U, static_cast<std::uint32_t>(sr) + div255_u32(dst[0] * inv)));
  dst[1] = static_cast<std::uint8_t>(
      std::min<std::uint32_t>(255U, static_cast<std::uint32_t>(sg) + div255_u32(dst[1] * inv)));
  dst[2] = static_cast<std::uint8_t>(
      std::min<std::uint32_t>(255U, static_cast<std::uint32_t>(sb) + div255_u32(dst[2] * inv)));
  dst[3] = static_cast<std::uint8_t>(
      std::min<std::uint32_t>(255U, static_cast<std::uint32_t>(sa) + div255_u32(dst[3] * inv)));
}

const std::array<std::uint32_t, 256>& unpremul_lut() noexcept {
  static const std::array<std::uint32_t, 256> kLut = [] {
    std::array<std::uint32_t, 256> t{};
    t[0] = 0U;
    for (std::uint32_t a = 1U; a < 256U; ++a) {
      t[a] = (255U * 65536U + (a / 2U)) / a;
    }
    return t;
  }();
  return kLut;
}

inline void blend_premul_pixel(std::uint8_t* dst, float sr, float sg, float sb, float sa) noexcept {
  if (sa <= 0.0F) return;
  if (dst[3] == 0U) {
    dst[0] = float_to_u8(sr);
    dst[1] = float_to_u8(sg);
    dst[2] = float_to_u8(sb);
    dst[3] = float_to_u8(sa);
    return;
  }
  const float inv = 1.0F - sa;
  constexpr float kInv255 = 1.0F / 255.0F;
  dst[0] = float_to_u8(sr + static_cast<float>(dst[0]) * kInv255 * inv);
  dst[1] = float_to_u8(sg + static_cast<float>(dst[1]) * kInv255 * inv);
  dst[2] = float_to_u8(sb + static_cast<float>(dst[2]) * kInv255 * inv);
  dst[3] = float_to_u8(sa + static_cast<float>(dst[3]) * kInv255 * inv);
}

void fill_rounded_rect(std::vector<std::uint8_t>& buf, int w, int h, float rx, float ry, float rw,
                       float rh, float radius, RgbaColor col, DirtyRect* dirty = nullptr) {
  if (col.a == 0 || rw <= 0.0F || rh <= 0.0F) return;
  const float r = std::clamp(radius, 0.0F, 0.5F * std::min(rw, rh));
  const int x0 = std::max(0, static_cast<int>(std::floor(rx)));
  const int y0 = std::max(0, static_cast<int>(std::floor(ry)));
  const int x1 = std::min(w, static_cast<int>(std::ceil(rx + rw)));
  const int y1 = std::min(h, static_cast<int>(std::ceil(ry + rh)));
  if (x0 >= x1 || y0 >= y1) return;
  if (dirty != nullptr) dirty->expand(x0, y0, x1, y1, w, h);

  const float ca = static_cast<float>(col.a) * (1.0F / 255.0F);
  const float sr_full = static_cast<float>(col.r) * (1.0F / 255.0F) * ca;
  const float sg_full = static_cast<float>(col.g) * (1.0F / 255.0F) * ca;
  const float sb_full = static_cast<float>(col.b) * (1.0F / 255.0F) * ca;
  const std::uint8_t px_r = float_to_u8(sr_full);
  const std::uint8_t px_g = float_to_u8(sg_full);
  const std::uint8_t px_b = float_to_u8(sb_full);
  const std::uint8_t px_a = col.a;

  const float inner_x0 = rx + r;
  const float inner_x1 = rx + rw - r;
  const float inner_y0 = ry + r;
  const float inner_y1 = ry + rh - r;
  const int solid_x0 = (r > 0.5F) ? std::clamp(static_cast<int>(std::ceil(inner_x0)), x0, x1) : x0;
  const int solid_x1 = (r > 0.5F) ? std::clamp(static_cast<int>(std::floor(inner_x1)), solid_x0, x1) : x1;
  const int solid_y0 = (r > 0.5F) ? std::clamp(static_cast<int>(std::ceil(inner_y0)), y0, y1) : y0;
  const int solid_y1 = (r > 0.5F) ? std::clamp(static_cast<int>(std::floor(inner_y1)), solid_y0, y1) : y1;

  auto fill_solid_span = [&](int y, int sx0, int sx1) {
    std::uint8_t* row = &buf[static_cast<std::size_t>((y * w + sx0) * 4)];
    for (int x = sx0; x < sx1; ++x, row += 4) {
      if (row[3] == 0U) {
        row[0] = px_r;
        row[1] = px_g;
        row[2] = px_b;
        row[3] = px_a;
      } else {
        blend_premul_pixel(row, sr_full, sg_full, sb_full, ca);
      }
    }
  };

  auto fill_corner_pixel = [&](int x, int y, float py) {
    const float px = static_cast<float>(x) + 0.5F;
    const float cx = std::clamp(px, inner_x0, inner_x1);
    const float cy = std::clamp(py, inner_y0, inner_y1);
    const float dx = px - cx;
    const float dy = py - cy;
    const float cov = std::clamp(0.5F - (std::sqrt(dx * dx + dy * dy) - r), 0.0F, 1.0F);
    if (cov > 0.0F) {
      const float a = ca * cov;
      blend_premul_pixel(&buf[static_cast<std::size_t>((y * w + x) * 4)],
                         sr_full * cov, sg_full * cov, sb_full * cov, a);
    }
  };

  for (int y = y0; y < y1; ++y) {
    if (y >= solid_y0 && y < solid_y1) {
      fill_solid_span(y, x0, x1);
      continue;
    }
    const float py = static_cast<float>(y) + 0.5F;
    for (int x = x0; x < solid_x0; ++x) fill_corner_pixel(x, y, py);
    fill_solid_span(y, solid_x0, solid_x1);
    for (int x = solid_x1; x < x1; ++x) fill_corner_pixel(x, y, py);
  }
}

void blit_alpha_bitmap(std::vector<std::uint8_t>& canvas, int cw, int ch, const GlyphBitmap& bmp,
                       float dst_x, float dst_y, float scale_x, float scale_y, float rot_deg,
                       float pivot_x, float pivot_y, RgbaColor col, float opacity,
                       const std::optional<std::array<float, 4>>& clip_rect = std::nullopt,
                       DirtyRect* dirty = nullptr) {
  if (bmp.width <= 0 || bmp.height <= 0 || opacity <= 0.0F || col.a == 0) return;
  const float ca = (col.a / 255.0F) * opacity;
  const float cr = col.r / 255.0F, cg = col.g / 255.0F, cb = col.b / 255.0F;

  const bool simple = std::fabs(rot_deg) < 1e-3F && std::fabs(scale_x - 1.0F) < 1e-3F &&
                      std::fabs(scale_y - 1.0F) < 1e-3F;
  if (simple) {
    const int ox = static_cast<int>(std::floor(dst_x));
    const int oy = static_cast<int>(std::floor(dst_y));
    int x0 = std::max(0, ox), y0 = std::max(0, oy);
    int x1 = std::min(cw, ox + bmp.width), y1 = std::min(ch, oy + bmp.height);
    if (clip_rect) {
      x0 = std::max(x0, static_cast<int>(std::floor((*clip_rect)[0])));
      y0 = std::max(y0, static_cast<int>(std::floor((*clip_rect)[1])));
      x1 = std::min(x1, static_cast<int>(std::ceil((*clip_rect)[2])));
      y1 = std::min(y1, static_cast<int>(std::ceil((*clip_rect)[3])));
    }
    if (x0 >= x1 || y0 >= y1) return;
    if (dirty != nullptr) dirty->expand(x0, y0, x1, y1, cw, ch);

    const std::uint32_t ca_u8 = static_cast<std::uint32_t>(float_to_u8(ca));
    const std::uint32_t op_u8 = static_cast<std::uint32_t>(float_to_u8(opacity));
    for (int y = y0; y < y1; ++y) {
      const int sy = y - oy;
      std::uint8_t* dst_row = &canvas[static_cast<std::size_t>((y * cw + x0) * 4)];
      if (bmp.is_color_rgba) {
        const std::uint8_t* src_row =
            &bmp.pixels[static_cast<std::size_t>((sy * bmp.width + (x0 - ox)) * 4)];
        for (int x = x0; x < x1; ++x, dst_row += 4, src_row += 4) {
          const std::uint8_t sa = (op_u8 == 255U) ? src_row[3] : div255_u32(src_row[3] * op_u8);
          if (sa == 0U) continue;
          const std::uint8_t sr = (op_u8 == 255U) ? src_row[0] : div255_u32(src_row[0] * op_u8);
          const std::uint8_t sg = (op_u8 == 255U) ? src_row[1] : div255_u32(src_row[1] * op_u8);
          const std::uint8_t sb = (op_u8 == 255U) ? src_row[2] : div255_u32(src_row[2] * op_u8);
          blend_premul_pixel_u8(dst_row, sr, sg, sb, sa);
        }
      } else {
        const std::uint8_t* cov_row =
            &bmp.pixels[static_cast<std::size_t>(sy * bmp.width + (x0 - ox))];
        for (int x = x0; x < x1; ++x, dst_row += 4, ++cov_row) {
          const std::uint8_t cov = *cov_row;
          if (cov == 0U) continue;
          const std::uint8_t sa = (ca_u8 == 255U) ? cov : div255_u32(ca_u8 * cov);
          if (sa == 0U) continue;
          blend_premul_pixel_u8(dst_row, div255_u32(col.r * sa), div255_u32(col.g * sa),
                                div255_u32(col.b * sa), sa);
        }
      }
    }
    return;
  }

  const float rad = rot_deg * (kPiF / 180.0F);
  const float cos_r = std::cos(rad), sin_r = std::sin(rad);
  if (std::fabs(scale_x) <= 1e-4F || std::fabs(scale_y) <= 1e-4F) return;
  const float inv_sx = 1.0F / scale_x, inv_sy = 1.0F / scale_y;

  float min_x = 1e9F, min_y = 1e9F, max_x = -1e9F, max_y = -1e9F;
  for (int c = 0; c < 4; ++c) {
    const float sx = (dst_x + ((c & 1) ? static_cast<float>(bmp.width) : 0.0F) - pivot_x) * scale_x;
    const float sy = (dst_y + ((c & 2) ? static_cast<float>(bmp.height) : 0.0F) - pivot_y) * scale_y;
    const float fx = pivot_x + sx * cos_r - sy * sin_r;
    const float fy = pivot_y + sx * sin_r + sy * cos_r;
    min_x = std::min(min_x, fx);
    min_y = std::min(min_y, fy);
    max_x = std::max(max_x, fx);
    max_y = std::max(max_y, fy);
  }
  int x0 = std::max(0, static_cast<int>(std::floor(min_x)));
  int y0 = std::max(0, static_cast<int>(std::floor(min_y)));
  int x1 = std::min(cw, static_cast<int>(std::ceil(max_x)));
  int y1 = std::min(ch, static_cast<int>(std::ceil(max_y)));
  if (clip_rect) {
    x0 = std::max(x0, static_cast<int>(std::floor((*clip_rect)[0])));
    y0 = std::max(y0, static_cast<int>(std::floor((*clip_rect)[1])));
    x1 = std::min(x1, static_cast<int>(std::ceil((*clip_rect)[2])));
    y1 = std::min(y1, static_cast<int>(std::ceil((*clip_rect)[3])));
  }
  if (x0 >= x1 || y0 >= y1) return;
  if (dirty != nullptr) dirty->expand(x0, y0, x1, y1, cw, ch);

  for (int y = y0; y < y1; ++y) {
    for (int x = x0; x < x1; ++x) {
      const float dx = static_cast<float>(x) + 0.5F - pivot_x;
      const float dy = static_cast<float>(y) + 0.5F - pivot_y;
      const float ux = (dx * cos_r + dy * sin_r) * inv_sx + pivot_x - dst_x - 0.5F;
      const float uy = (-dx * sin_r + dy * cos_r) * inv_sy + pivot_y - dst_y - 0.5F;
      const int ix = static_cast<int>(std::floor(ux)), iy = static_cast<int>(std::floor(uy));
      if (ix < 0 || iy < 0 || ix + 1 >= bmp.width || iy + 1 >= bmp.height || bmp.is_color_rgba) {
        continue;
      }
      const float fx = ux - static_cast<float>(ix), fy = uy - static_cast<float>(iy);
      const float s00 = bmp.pixels[static_cast<std::size_t>(iy * bmp.width + ix)] / 255.0F;
      const float s10 = bmp.pixels[static_cast<std::size_t>(iy * bmp.width + ix + 1)] / 255.0F;
      const float s01 = bmp.pixels[static_cast<std::size_t>((iy + 1) * bmp.width + ix)] / 255.0F;
      const float s11 = bmp.pixels[static_cast<std::size_t>((iy + 1) * bmp.width + ix + 1)] / 255.0F;
      const float cov = (s00 * (1.0F - fx) + s10 * fx) * (1.0F - fy) + (s01 * (1.0F - fx) + s11 * fx) * fy;
      if (cov > 0.0F) {
        const float a = ca * cov;
        blend_premul_pixel(&canvas[static_cast<std::size_t>((y * cw + x) * 4)], cr * a, cg * a, cb * a, a);
      }
    }
  }
}

void box_blur_1d_pass(std::vector<float>& src, std::vector<float>& tmp, int w, int h, int radius) {
  if (radius <= 0) return;
  const float inv_w = 1.0F / static_cast<float>(radius * 2 + 1);
  // Horizontal sliding window: O(w * h), independent of radius
  for (int y = 0; y < h; ++y) {
    const float* srow = &src[static_cast<std::size_t>(y * w)];
    float* drow = &tmp[static_cast<std::size_t>(y * w)];
    float acc = srow[0] * static_cast<float>(radius + 1);
    for (int k = 1; k <= radius; ++k) acc += srow[std::min(k, w - 1)];
    for (int x = 0; x < w; ++x) {
      drow[x] = acc * inv_w;
      const int add_x = std::min(w - 1, x + radius + 1);
      const int sub_x = std::max(0, x - radius);
      acc += srow[add_x] - srow[sub_x];
    }
  }
  // Vertical sliding window: O(w * h), independent of radius
  for (int x = 0; x < w; ++x) {
    float acc = tmp[static_cast<std::size_t>(x)] * static_cast<float>(radius + 1);
    for (int k = 1; k <= radius; ++k) {
      acc += tmp[static_cast<std::size_t>(std::min(k, h - 1) * w + x)];
    }
    for (int y = 0; y < h; ++y) {
      src[static_cast<std::size_t>(y * w + x)] = acc * inv_w;
      const int add_y = std::min(h - 1, y + radius + 1);
      const int sub_y = std::max(0, y - radius);
      acc += tmp[static_cast<std::size_t>(add_y * w + x)] -
             tmp[static_cast<std::size_t>(sub_y * w + x)];
    }
  }
}

void separable_gaussian_blur_alpha(std::vector<float>& buf, int w, int h, float sigma) {
  if (sigma <= 0.25F || w <= 0 || h <= 0) return;
  // 3-pass Kovesi box blur approximates Gaussian in O(w * h) regardless of sigma.
  const float w_ideal = std::sqrt(4.0F * sigma * sigma + 1.0F);
  int wl = static_cast<int>(std::floor(w_ideal));
  if ((wl & 1) == 0) --wl;
  wl = std::max(1, wl);
  const int wu = wl + 2;
  const float m_ideal =
      (12.0F * sigma * sigma - 3.0F * static_cast<float>(wl * wl) - 12.0F * static_cast<float>(wl) -
       9.0F) /
      (-4.0F * static_cast<float>(wl) - 4.0F);
  const int m = std::clamp(static_cast<int>(std::lround(m_ideal)), 0, 3);
  std::vector<float> tmp(buf.size(), 0.0F);
  for (int p = 0; p < 3; ++p) {
    const int box_w = (p < m) ? wl : wu;
    const int radius = std::clamp((box_w - 1) / 2, 0, 64);
    box_blur_1d_pass(buf, tmp, w, h, radius);
  }
}

}  // namespace

RasterizedTextImage rasterize_text(const CachedTextLayout& layout, const TextLayoutStyle& style,
                                   const TextRasterOptions& opts,
                                   const EvaluatedTextAnimation* anim,
                                   GlyphBitmapCache* glyph_cache) {
  RasterizedTextImage out;
  out.format = opts.pixel_format;
  if (layout.glyphs.empty() && style.background_color.a == 0) return out;

  const float rs = std::max(0.1F, opts.raster_scale);
  const float stroke_pad = std::max(0.0F, style.stroke_width) * rs + 2.0F;
  const float shadow_blur_px = std::max(0.0F, style.shadow_blur) * rs;
  const float blur_pad = std::ceil(3.0F * shadow_blur_px);
  const float bg_px = style.background_padding_x * rs;
  const float bg_py = style.background_padding_y * rs;
  const float cap_pad_x =
      layout.span_capsules.empty()
          ? 0.0F
          : std::clamp(style.background_padding_x > 0.0F ? style.background_padding_x * 0.35F
                                                         : style.font_size * 0.18F,
                       4.0F, std::max(4.0F, style.font_size * 0.24F)) *
                rs;
  const float cap_pad_y =
      layout.span_capsules.empty()
          ? 0.0F
          : std::clamp(style.background_padding_y > 0.0F ? style.background_padding_y * 0.15F : 1.0F,
                       0.0F, std::max(2.0F, style.font_size * 0.08F)) *
                rs;

  const int pad_l = static_cast<int>(
      std::ceil(std::max({bg_px, cap_pad_x, stroke_pad,
                          std::max(0.0F, -style.shadow_offset_x * rs) + blur_pad}) +
                opts.extra_padding.left * rs));
  const int pad_r = static_cast<int>(
      std::ceil(std::max({bg_px, cap_pad_x, stroke_pad,
                          std::max(0.0F, style.shadow_offset_x * rs) + blur_pad}) +
                opts.extra_padding.right * rs));
  const int pad_t = static_cast<int>(
      std::ceil(std::max({bg_py, cap_pad_y, stroke_pad,
                          std::max(0.0F, -style.shadow_offset_y * rs) + blur_pad}) +
                opts.extra_padding.top * rs));
  const int pad_b = static_cast<int>(
      std::ceil(std::max({bg_py, cap_pad_y, stroke_pad,
                          std::max(0.0F, style.shadow_offset_y * rs) + blur_pad}) +
                opts.extra_padding.bottom * rs));

  const int content_w = std::max(1, static_cast<int>(std::ceil(layout.width * rs)));
  const int content_h = std::max(1, static_cast<int>(std::ceil(layout.height * rs)));
  const int tex_w = std::clamp(content_w + pad_l + pad_r, 1, opts.max_texture_dim);
  const int tex_h = std::clamp(content_h + pad_t + pad_b, 1, opts.max_texture_dim);

  out.width = tex_w;
  out.height = tex_h;
  out.content_offset_x = pad_l;
  out.content_offset_y = pad_t;
  out.content_width = content_w;
  out.content_height = content_h;

  std::vector<std::uint8_t> premul(static_cast<std::size_t>(tex_w * tex_h * 4), 0U);
  DirtyRect dirty;
  const bool draw_shared_bg = !opts.filter_effect_port.has_value() || *opts.filter_effect_port == 0U;

  // ---- Pass 1: Background (block / per_line overlap guard + BiDi visual-run capsules) ----
  if (draw_shared_bg && style.background_color.a > 0) {
    if (style.background_mode == TextBackgroundMode::block) {
      fill_rounded_rect(premul, tex_w, tex_h, static_cast<float>(pad_l) - bg_px,
                        static_cast<float>(pad_t) - bg_py,
                        static_cast<float>(content_w) + 2.0F * bg_px,
                        static_cast<float>(content_h) + 2.0F * bg_py,
                        style.background_radius * rs, style.background_color, &dirty);
    } else {
      for (const auto& line : layout.lines) {
        if (line.is_empty || line.width <= 0.0F) continue;
        const float ink_h = (line.ascent + line.descent) * rs;
        const float inter_gap = std::max(0.0F, line.height * rs - ink_h);
        const float clamped_py =
            (style.background_color.a < 255) ? std::min(bg_py, 0.5F * inter_gap) : bg_py;
        fill_rounded_rect(premul, tex_w, tex_h, static_cast<float>(pad_l) + line.x * rs - bg_px,
                          static_cast<float>(pad_t) + (line.baseline_y - line.ascent) * rs - clamped_py,
                          line.width * rs + 2.0F * bg_px, ink_h + 2.0F * clamped_py,
                          style.background_radius * rs, style.background_color, &dirty);
      }
    }
  }
  if (draw_shared_bg) {
    for (const auto& cap : layout.span_capsules) {
      const float cap_h = cap.height * rs;
      const float cap_radius = std::min(
          style.background_radius > 0.0F ? style.background_radius * 0.75F * rs : cap_h * 0.22F,
          cap_h * 0.5F);
      fill_rounded_rect(premul, tex_w, tex_h,
                        static_cast<float>(pad_l) + cap.x * rs,
                        static_cast<float>(pad_t) + cap.y * rs,
                        cap.width * rs, cap_h, cap_radius, cap.color, &dirty);
    }
  }

  auto fetch_glyph = [&](const ShapedGlyph& g, std::uint16_t stroke_q4, float gx_px, bool has_xform,
                         float& out_mip_scale) -> std::shared_ptr<const GlyphBitmap> {
    const float req_px = std::max(1.0F, g.font_size * rs);
    const std::uint16_t q_px =
        opts.dynamic_font_size
            ? quantize_sqrt2_mip_px(req_px)
            : static_cast<std::uint16_t>(std::clamp<int>(static_cast<int>(std::lround(req_px)), 1, 512));
    out_mip_scale = req_px / static_cast<float>(q_px);
    const bool use_subpixel = !has_xform && q_px <= 48U && !opts.dynamic_font_size;
    const std::uint8_t bin_x =
        use_subpixel ? static_cast<std::uint8_t>(std::clamp<int>(
                           static_cast<int>(std::floor((gx_px - std::floor(gx_px)) * 4.0F)), 0, 3))
                     : 0U;
    const GlyphBitmapKey key{g.face.cache_key_id(), g.var_axes_hash, g.glyph_id, q_px,
                             stroke_q4, bin_x, g.face.metadata().has_color_table};
    if (glyph_cache != nullptr) {
      if (auto hit = glyph_cache->find(key)) return hit;
    }
    auto bmp = detail::rasterize_single_glyph(g, q_px, stroke_q4, bin_x, !use_subpixel);
    if (bmp && glyph_cache != nullptr) glyph_cache->put(key, bmp);
    return bmp;
  };

  struct PreparedGlyph {
    const ShapedGlyph* g = nullptr;
    UnitAnimationState st{};
    float px = 0.0F, py = 0.0F, pivot_x = 0.0F, pivot_y = 0.0F, mip_scale = 1.0F;
    std::shared_ptr<const GlyphBitmap> fill_bmp;
    std::shared_ptr<const GlyphBitmap> stroke_bmp;
  };
  std::vector<PreparedGlyph> prepared;
  prepared.reserve(layout.glyphs.size());

  for (const auto& g : layout.glyphs) {
    if (opts.filter_effect_port.has_value() && g.effect_port != *opts.filter_effect_port) continue;
    UnitAnimationState st;
    if (anim != nullptr && g.grapheme_index < anim->units.size()) st = anim->units[g.grapheme_index];
    if (st.opacity <= 1e-4F) continue;
    const bool has_xform = std::fabs(st.rotation_deg) > 1e-3F ||
                           std::fabs(st.scale_x - 1.0F) > 1e-3F ||
                           std::fabs(st.scale_y - 1.0F) > 1e-3F;
    PreparedGlyph pg;
    pg.g = &g;
    pg.st = st;
    pg.px = static_cast<float>(pad_l) + (g.x + st.offset_x) * rs;
    pg.py = static_cast<float>(pad_t) + (g.y + st.offset_y) * rs;
    if (g.grapheme_index < layout.graphemes.size()) {
      const auto& gu = layout.graphemes[g.grapheme_index];
      pg.pivot_x = static_cast<float>(pad_l) + (gu.pivot_x + st.offset_x) * rs;
      pg.pivot_y = static_cast<float>(pad_t) + (gu.pivot_y + st.offset_y) * rs;
    } else {
      pg.pivot_x = pg.px;
      pg.pivot_y = pg.py;
    }
    pg.fill_bmp = fetch_glyph(g, 0U, pg.px, has_xform, pg.mip_scale);
    if (g.stroke_width > 0.0F && g.stroke_color.a > 0) {
      const auto sq4 = static_cast<std::uint16_t>(
          std::clamp<int>(static_cast<int>(std::lround(g.stroke_width * rs * 4.0F)), 1, 2048));
      float dummy = 1.0F;
      pg.stroke_bmp = fetch_glyph(g, sq4, pg.px, has_xform, dummy);
    }
    prepared.push_back(std::move(pg));
  }

  // ---- Pass 2: Dirty-bbox Shadow ----
  if (style.shadow_color.a > 0 && !prepared.empty() &&
      (std::fabs(style.shadow_offset_x) > 1e-4F || std::fabs(style.shadow_offset_y) > 1e-4F ||
       style.shadow_blur > 1e-4F)) {
    const float sox = style.shadow_offset_x * rs, soy = style.shadow_offset_y * rs;
    int bx0 = tex_w, by0 = tex_h, bx1 = 0, by1 = 0;
    for (const auto& pg : prepared) {
      const auto& bmp = pg.stroke_bmp ? pg.stroke_bmp : pg.fill_bmp;
      if (!bmp) continue;
      const int x0 = static_cast<int>(std::floor(pg.px + sox + bmp->bearing_x));
      const int y0 = static_cast<int>(std::floor(pg.py + soy - bmp->bearing_y));
      bx0 = std::min(bx0, x0);
      by0 = std::min(by0, y0);
      bx1 = std::max(bx1, x0 + bmp->width);
      by1 = std::max(by1, y0 + bmp->height);
    }
    const int margin = static_cast<int>(blur_pad) + 2;
    bx0 = std::max(0, bx0 - margin);
    by0 = std::max(0, by0 - margin);
    bx1 = std::min(tex_w, bx1 + margin);
    by1 = std::min(tex_h, by1 + margin);
    const int bw = bx1 - bx0, bh = by1 - by0;
    if (bw > 0 && bh > 0) {
      std::vector<float> mask(static_cast<std::size_t>(bw * bh), 0.0F);
      for (const auto& pg : prepared) {
        const auto& bmp = pg.stroke_bmp ? pg.stroke_bmp : pg.fill_bmp;
        if (!bmp) continue;
        const int ox = static_cast<int>(std::floor(pg.px + sox + bmp->bearing_x)) - bx0;
        const int oy = static_cast<int>(std::floor(pg.py + soy - bmp->bearing_y)) - by0;
        for (int r = 0; r < bmp->height; ++r) {
          const int dy = oy + r;
          if (dy < 0 || dy >= bh) continue;
          for (int c = 0; c < bmp->width; ++c) {
            const int dx = ox + c;
            if (dx < 0 || dx >= bw) continue;
            const float a = bmp->is_color_rgba
                                ? (bmp->pixels[static_cast<std::size_t>((r * bmp->width + c) * 4 + 3)] / 255.0F)
                                : (bmp->pixels[static_cast<std::size_t>(r * bmp->width + c)] / 255.0F);
            float& dst = mask[static_cast<std::size_t>(dy * bw + dx)];
            dst = std::min(1.0F, dst + a * pg.st.opacity);
          }
        }
      }
      separable_gaussian_blur_alpha(mask, bw, bh, shadow_blur_px);
      dirty.expand(bx0, by0, bx1, by1, tex_w, tex_h);
      const float sa_base = style.shadow_color.a / 255.0F;
      const std::uint32_t sr_u8 = style.shadow_color.r;
      const std::uint32_t sg_u8 = style.shadow_color.g;
      const std::uint32_t sb_u8 = style.shadow_color.b;
      for (int y = 0; y < bh; ++y) {
        std::uint8_t* dst_row =
            &premul[static_cast<std::size_t>(((by0 + y) * tex_w + bx0) * 4)];
        const float* mrow = &mask[static_cast<std::size_t>(y * bw)];
        for (int x = 0; x < bw; ++x, dst_row += 4) {
          const float a = mrow[x] * sa_base;
          if (a > 0.0F) {
            const std::uint8_t sa = float_to_u8(a);
            blend_premul_pixel_u8(dst_row, div255_u32(sr_u8 * sa), div255_u32(sg_u8 * sa),
                                  div255_u32(sb_u8 * sa), sa);
          }
        }
      }
    }
  }

  // ---- Pass 3: Outer Stroke ----
  for (const auto& pg : prepared) {
    if (!pg.stroke_bmp) continue;
    blit_alpha_bitmap(premul, tex_w, tex_h, *pg.stroke_bmp,
                      pg.px + static_cast<float>(pg.stroke_bmp->bearing_x) * pg.mip_scale,
                      pg.py - static_cast<float>(pg.stroke_bmp->bearing_y) * pg.mip_scale,
                      pg.st.scale_x * pg.mip_scale, pg.st.scale_y * pg.mip_scale,
                      pg.st.rotation_deg, pg.pivot_x, pg.pivot_y, pg.g->stroke_color, pg.st.opacity,
                      std::nullopt, &dirty);
  }

  // ---- Pass 4: Fill + COLRv0/v1 + Underline / Strikethrough + Karaoke Sweep ----
  for (const auto& pg : prepared) {
    const RgbaColor fill_col = pg.st.color_override.value_or(pg.g->color);
    if (pg.fill_bmp) {
      blit_alpha_bitmap(premul, tex_w, tex_h, *pg.fill_bmp,
                        pg.px + static_cast<float>(pg.fill_bmp->bearing_x) * pg.mip_scale,
                        pg.py - static_cast<float>(pg.fill_bmp->bearing_y) * pg.mip_scale,
                        pg.st.scale_x * pg.mip_scale, pg.st.scale_y * pg.mip_scale,
                        pg.st.rotation_deg, pg.pivot_x, pg.pivot_y, fill_col, pg.st.opacity,
                        std::nullopt, &dirty);
    }
    const float thickness = std::max(1.0F, pg.g->font_size * rs * 0.06F);
    if (pg.g->underline) {
      fill_rounded_rect(premul, tex_w, tex_h, pg.px, pg.py + thickness * 1.5F,
                        pg.g->advance_x * rs, thickness, 0.0F, fill_col, &dirty);
    }
    if (pg.g->strikethrough) {
      fill_rounded_rect(premul, tex_w, tex_h, pg.px, pg.py - pg.g->font_size * rs * 0.32F,
                        pg.g->advance_x * rs, thickness, 0.0F, fill_col, &dirty);
    }
  }
  if (anim != nullptr && !anim->karaoke_rects.empty()) {
    for (const auto& kr : anim->karaoke_rects) {
      const std::array<float, 4> clip{
          static_cast<float>(pad_l) + kr.clip_x0 * rs, static_cast<float>(pad_t) + kr.clip_y0 * rs,
          static_cast<float>(pad_l) + kr.clip_x1 * rs, static_cast<float>(pad_t) + kr.clip_y1 * rs};
      for (const auto& pg : prepared) {
        if (!pg.fill_bmp || pg.g->line_index != kr.line_index) continue;
        blit_alpha_bitmap(premul, tex_w, tex_h, *pg.fill_bmp,
                          pg.px + static_cast<float>(pg.fill_bmp->bearing_x) * pg.mip_scale,
                          pg.py - static_cast<float>(pg.fill_bmp->bearing_y) * pg.mip_scale,
                          pg.st.scale_x * pg.mip_scale, pg.st.scale_y * pg.mip_scale,
                          pg.st.rotation_deg, pg.pivot_x, pg.pivot_y, kr.highlight_color,
                          pg.st.opacity, clip, &dirty);
      }
    }
  }

  out.pixels.assign(premul.size(), 0U);
  if (!dirty.empty()) {
    const bool bgra = opts.pixel_format == TextPixelFormat::straight_bgra8;
    const auto& inv_lut = unpremul_lut();
    for (int y = dirty.y0; y < dirty.y1; ++y) {
      const std::size_t row_off = static_cast<std::size_t>((y * tex_w + dirty.x0) * 4);
      const std::uint8_t* src = &premul[row_off];
      std::uint8_t* dst = &out.pixels[row_off];
      for (int x = dirty.x0; x < dirty.x1; ++x, src += 4, dst += 4) {
        const std::uint8_t a = src[3];
        if (a == 0U) continue;
        std::uint8_t r = src[0];
        std::uint8_t g = src[1];
        std::uint8_t b = src[2];
        if (a != 255U) {
          const std::uint32_t inv = inv_lut[a];
          r = static_cast<std::uint8_t>(std::min<std::uint32_t>(255U, (r * inv + 32768U) >> 16U));
          g = static_cast<std::uint8_t>(std::min<std::uint32_t>(255U, (g * inv + 32768U) >> 16U));
          b = static_cast<std::uint8_t>(std::min<std::uint32_t>(255U, (b * inv + 32768U) >> 16U));
        }
        dst[0] = bgra ? b : r;
        dst[1] = g;
        dst[2] = bgra ? r : b;
        dst[3] = a;
      }
    }
  }
  return out;
}

}  // namespace yacut::text
