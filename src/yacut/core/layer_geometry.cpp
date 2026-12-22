// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/layer_geometry.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace yacut::core {
namespace {

constexpr double kDegToRad = 3.14159265358979323846 / 180.0;

inline Vec2 apply_col_major_affine(const std::array<float, 16>& m, double x, double y) noexcept {
  return Vec2{
      static_cast<double>(m[0]) * x + static_cast<double>(m[4]) * y + static_cast<double>(m[12]),
      static_cast<double>(m[1]) * x + static_cast<double>(m[5]) * y + static_cast<double>(m[13]),
  };
}

}  // namespace

std::array<float, 16> transform_matrix(const LayerTransform& transform) noexcept {
  return {static_cast<float>(transform.scale_x), 0.0F, 0.0F, 0.0F,
          0.0F, static_cast<float>(transform.scale_y), 0.0F, 0.0F,
          0.0F, 0.0F, 1.0F, 0.0F,
          static_cast<float>(transform.translate_x),
          static_cast<float>(transform.translate_y), 0.0F, 1.0F};
}

std::array<float, 16> fit_transform_matrix(const LayerTransform& transform,
                                           std::uint32_t src_width, std::uint32_t src_height,
                                           std::uint32_t canvas_width,
                                           std::uint32_t canvas_height) noexcept {
  return fit_transform_matrix(transform, src_width, src_height, canvas_width, canvas_height,
                              LayerGeometryOptions{});
}

std::array<float, 16> fit_transform_matrix(const LayerTransform& transform,
                                           std::uint32_t src_width, std::uint32_t src_height,
                                           std::uint32_t canvas_width, std::uint32_t canvas_height,
                                           const LayerGeometryOptions& options) noexcept {
  const std::uint32_t eff_w = src_width > 0U ? src_width : canvas_width;
  const std::uint32_t eff_h = src_height > 0U ? src_height : canvas_height;

  if (options.sizing_mode == LayerSizingMode::native_size) {
    const double safe_tex_scale =
        (std::isfinite(options.tex_scale) && options.tex_scale > 1e-9) ? options.tex_scale : 1.0;
    const double quad_w = static_cast<double>(eff_w) / safe_tex_scale;
    const double quad_h = static_cast<double>(eff_h) / safe_tex_scale;

    const double cl = std::clamp(options.content_rect.left, 0.0, 1.0);
    const double cr = std::clamp(options.content_rect.right, 0.0, 1.0);
    const double ct = std::clamp(options.content_rect.top, 0.0, 1.0);
    const double cb = std::clamp(options.content_rect.bottom, 0.0, 1.0);
    const double ax_prime =
        (cl + cr < 1.0) ? (cl + transform.anchor_x * (1.0 - cl - cr)) : transform.anchor_x;
    const double ay_prime =
        (ct + cb < 1.0) ? (ct + transform.anchor_y * (1.0 - ct - cb)) : transform.anchor_y;

    const double tx_scaled =
        (options.logical_canvas_width > 0U && canvas_width > 0U)
            ? (transform.translate_x *
               (static_cast<double>(canvas_width) /
                static_cast<double>(options.logical_canvas_width)))
            : transform.translate_x;
    const double ty_scaled =
        (options.logical_canvas_height > 0U && canvas_height > 0U)
            ? (transform.translate_y *
               (static_cast<double>(canvas_height) /
                static_cast<double>(options.logical_canvas_height)))
            : transform.translate_y;

    // A = (canvas_w*0.5 + tx_scaled, canvas_h*0.5 + ty_scaled)
    // M = T(A) * R(theta) * S(flip_x?-sx:sx, flip_y?-sy:sy) * T(-anchor_x'*quad_w, -anchor_y'*quad_h)
    //     * S(1/tex_scale, 1/tex_scale)（将源纹理像素坐标直接映入物理画布，避免双重缩放）。
    const double ax = static_cast<double>(canvas_width) * 0.5 + tx_scaled;
    const double ay = static_cast<double>(canvas_height) * 0.5 + ty_scaled;
    const double signed_sx = transform.flip_x ? -transform.scale_x : transform.scale_x;
    const double signed_sy = transform.flip_y ? -transform.scale_y : transform.scale_y;
    const double usx = signed_sx / safe_tex_scale;
    const double usy = signed_sy / safe_tex_scale;
    const double ox = -signed_sx * ax_prime * quad_w;
    const double oy = -signed_sy * ay_prime * quad_h;

    if (std::fabs(transform.rotation_deg) <= 1e-9 || eff_w == 0U || eff_h == 0U) {
      return {static_cast<float>(usx), 0.0F, 0.0F, 0.0F,
              0.0F, static_cast<float>(usy), 0.0F, 0.0F,
              0.0F, 0.0F, 1.0F, 0.0F,
              static_cast<float>(ax + ox), static_cast<float>(ay + oy), 0.0F, 1.0F};
    }

    const double rad = transform.rotation_deg * kDegToRad;
    const double cs = std::cos(rad);
    const double sn = std::sin(rad);
    const double m00 = cs * usx;
    const double m10 = sn * usx;
    const double m01 = -sn * usy;
    const double m11 = cs * usy;
    const double m03 = ax + cs * ox - sn * oy;
    const double m13 = ay + sn * ox + cs * oy;
    return {static_cast<float>(m00), static_cast<float>(m10), 0.0F, 0.0F,
            static_cast<float>(m01), static_cast<float>(m11), 0.0F, 0.0F,
            0.0F, 0.0F, 1.0F, 0.0F,
            static_cast<float>(m03), static_cast<float>(m13), 0.0F, 1.0F};
  }

  double sx = transform.scale_x;
  double sy = transform.scale_y;
  double tx = transform.translate_x;
  double ty = transform.translate_y;

  if (src_width > 0U && src_height > 0U && canvas_width > 0U && canvas_height > 0U &&
      (src_width != canvas_width || src_height != canvas_height)) {
    const double rx = static_cast<double>(canvas_width) / static_cast<double>(src_width);
    const double ry = static_cast<double>(canvas_height) / static_cast<double>(src_height);
    const double fit = std::min(rx, ry);
    const double fit_x =
        (static_cast<double>(canvas_width) - static_cast<double>(src_width) * fit) * 0.5;
    const double fit_y =
        (static_cast<double>(canvas_height) - static_cast<double>(src_height) * fit) * 0.5;
    sx = fit * transform.scale_x;
    sy = fit * transform.scale_y;
    tx = fit_x * transform.scale_x + transform.translate_x;
    ty = fit_y * transform.scale_y + transform.translate_y;
  }

  // 先围绕画布空间锚点 A = (ax, ay) 执行水平/垂直原位镜像（与正向 scale/rotation 正交），
  // 再围绕同一锚点执行顺时针旋转：M = T(A) * R(theta) * S(flip) * T(-A) * Base。
  const double ax = sx * (transform.anchor_x * static_cast<double>(eff_w)) + tx;
  const double ay = sy * (transform.anchor_y * static_cast<double>(eff_h)) + ty;
  if (transform.flip_x && eff_w > 0U) {
    sx = -sx;
    tx = 2.0 * ax - tx;
  }
  if (transform.flip_y && eff_h > 0U) {
    sy = -sy;
    ty = 2.0 * ay - ty;
  }

  if (std::fabs(transform.rotation_deg) <= 1e-9 || eff_w == 0U || eff_h == 0U) {
    return {static_cast<float>(sx), 0.0F, 0.0F, 0.0F,
            0.0F, static_cast<float>(sy), 0.0F, 0.0F,
            0.0F, 0.0F, 1.0F, 0.0F,
            static_cast<float>(tx), static_cast<float>(ty), 0.0F, 1.0F};
  }

  const double rad = transform.rotation_deg * kDegToRad;
  const double cs = std::cos(rad);
  const double sn = std::sin(rad);

  const double m00 = cs * sx;
  const double m10 = sn * sx;
  const double m01 = -sn * sy;
  const double m11 = cs * sy;
  const double dx = tx - ax;
  const double dy = ty - ay;
  const double m03 = ax + cs * dx - sn * dy;
  const double m13 = ay + sn * dx + cs * dy;

  return {static_cast<float>(m00), static_cast<float>(m10), 0.0F, 0.0F,
          static_cast<float>(m01), static_cast<float>(m11), 0.0F, 0.0F,
          0.0F, 0.0F, 1.0F, 0.0F,
          static_cast<float>(m03), static_cast<float>(m13), 0.0F, 1.0F};
}

std::array<float, 16> native_size_transform_matrix(
    const LayerTransform& transform, std::uint32_t src_width, std::uint32_t src_height,
    std::uint32_t canvas_width, std::uint32_t canvas_height, double tex_scale,
    const LayerCrop& content_rect, std::uint32_t logical_canvas_width,
    std::uint32_t logical_canvas_height) noexcept {
  LayerGeometryOptions options;
  options.sizing_mode = LayerSizingMode::native_size;
  options.tex_scale = tex_scale;
  options.content_rect = content_rect;
  options.logical_canvas_width = logical_canvas_width;
  options.logical_canvas_height = logical_canvas_height;
  return fit_transform_matrix(transform, src_width, src_height, canvas_width, canvas_height,
                              options);
}

Vec2 compute_padded_anchor(double anchor_x, double anchor_y, double content_w, double content_h,
                           double pad_left, double pad_right, double pad_top,
                           double pad_bottom) noexcept {
  const double total_w = content_w + pad_left + pad_right;
  const double total_h = content_h + pad_top + pad_bottom;
  return Vec2{
      total_w > 1e-12 ? (pad_left + anchor_x * content_w) / total_w : anchor_x,
      total_h > 1e-12 ? (pad_top + anchor_y * content_h) / total_h : anchor_y,
  };
}

LayerBounds compute_layer_bounds(std::uint32_t src_width, std::uint32_t src_height,
                                 std::uint32_t canvas_width, std::uint32_t canvas_height,
                                 const LayerTransform& transform, const LayerCrop& crop) noexcept {
  return compute_layer_bounds(src_width, src_height, canvas_width, canvas_height, transform, crop,
                              LayerGeometryOptions{});
}

LayerBounds compute_layer_bounds(std::uint32_t src_width, std::uint32_t src_height,
                                 std::uint32_t canvas_width, std::uint32_t canvas_height,
                                 const LayerTransform& transform, const LayerCrop& crop,
                                 const LayerGeometryOptions& options) noexcept {
  LayerBounds out;
  out.rotation_deg = transform.rotation_deg;

  const std::uint32_t eff_w = src_width > 0U ? src_width : canvas_width;
  const std::uint32_t eff_h = src_height > 0U ? src_height : canvas_height;
  if (eff_w == 0U || eff_h == 0U || canvas_width == 0U || canvas_height == 0U ||
      crop.empty_area() || options.content_rect.empty_area() ||
      std::fabs(transform.scale_x) <= 1e-12 || std::fabs(transform.scale_y) <= 1e-12) {
    out.clipped_empty = true;
    return out;
  }

  const double cl = std::clamp(crop.left, 0.0, 1.0);
  const double ct = std::clamp(crop.top, 0.0, 1.0);
  const double cr = std::clamp(crop.right, 0.0, 1.0);
  const double cb = std::clamp(crop.bottom, 0.0, 1.0);
  const double rl = std::clamp(options.content_rect.left, 0.0, 1.0);
  const double rt = std::clamp(options.content_rect.top, 0.0, 1.0);
  const double rr = std::clamp(options.content_rect.right, 0.0, 1.0);
  const double rb = std::clamp(options.content_rect.bottom, 0.0, 1.0);
  if (cl + cr >= 1.0 || ct + cb >= 1.0 || rl + rr >= 1.0 || rt + rb >= 1.0) {
    out.clipped_empty = true;
    return out;
  }

  const double content_w_norm = 1.0 - rl - rr;
  const double content_h_norm = 1.0 - rt - rb;
  const double x0 = (rl + cl * content_w_norm) * static_cast<double>(eff_w);
  const double x1 = (rl + (1.0 - cr) * content_w_norm) * static_cast<double>(eff_w);
  const double y0 = (rt + ct * content_h_norm) * static_cast<double>(eff_h);
  const double y1 = (rt + (1.0 - cb) * content_h_norm) * static_cast<double>(eff_h);

  // 直接复用与 CompositorOp 完全同源的 4x4 矩阵（已含围绕锚点的旋转与 native_size 补偿）。
  const std::array<float, 16> m =
      fit_transform_matrix(transform, eff_w, eff_h, canvas_width, canvas_height, options);

  const double anchor_u = rl + transform.anchor_x * content_w_norm;
  const double anchor_v = rt + transform.anchor_y * content_h_norm;
  out.anchor = apply_col_major_affine(m, anchor_u * static_cast<double>(eff_w),
                                      anchor_v * static_cast<double>(eff_h));
  out.corners = {
      apply_col_major_affine(m, x0, y0),  // TL
      apply_col_major_affine(m, x1, y0),  // TR
      apply_col_major_affine(m, x1, y1),  // BR
      apply_col_major_affine(m, x0, y1),  // BL
  };

  out.min_x = std::numeric_limits<double>::infinity();
  out.min_y = std::numeric_limits<double>::infinity();
  out.max_x = -std::numeric_limits<double>::infinity();
  out.max_y = -std::numeric_limits<double>::infinity();
  for (const Vec2& pt : out.corners) {
    out.min_x = std::min(out.min_x, pt.x);
    out.min_y = std::min(out.min_y, pt.y);
    out.max_x = std::max(out.max_x, pt.x);
    out.max_y = std::max(out.max_y, pt.y);
  }
  return out;
}

LayerBounds compute_layer_bounds(std::uint32_t src_width, std::uint32_t src_height,
                                 std::uint32_t canvas_width, std::uint32_t canvas_height,
                                 const LayerTransform& transform, const LayerCrop& crop,
                                 double rotation_deg, Vec2 anchor_norm) noexcept {
  LayerTransform xf = transform;
  xf.rotation_deg = rotation_deg;
  xf.anchor_x = anchor_norm.x;
  xf.anchor_y = anchor_norm.y;
  return compute_layer_bounds(src_width, src_height, canvas_width, canvas_height, xf, crop);
}

bool point_in_obb(const LayerBounds& bounds, Vec2 canvas_pt) noexcept {
  if (bounds.clipped_empty) {
    return false;
  }
  if (canvas_pt.x < bounds.min_x || canvas_pt.x > bounds.max_x || canvas_pt.y < bounds.min_y ||
      canvas_pt.y > bounds.max_y) {
    return false;
  }
  bool has_pos = false;
  bool has_neg = false;
  for (std::size_t i = 0; i < 4U; ++i) {
    const Vec2& a = bounds.corners[i];
    const Vec2& b = bounds.corners[(i + 1U) % 4U];
    const double cross = (b.x - a.x) * (canvas_pt.y - a.y) - (b.y - a.y) * (canvas_pt.x - a.x);
    if (cross > 1e-9) {
      has_pos = true;
    } else if (cross < -1e-9) {
      has_neg = true;
    }
    if (has_pos && has_neg) {
      return false;
    }
  }
  return true;
}

}  // namespace yacut::core
