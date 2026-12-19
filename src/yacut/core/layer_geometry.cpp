// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/layer_geometry.hpp"

#include <algorithm>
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
  double sx = transform.scale_x;
  double sy = transform.scale_y;
  double tx = transform.translate_x;
  double ty = transform.translate_y;

  const std::uint32_t eff_w = src_width > 0U ? src_width : canvas_width;
  const std::uint32_t eff_h = src_height > 0U ? src_height : canvas_height;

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

LayerBounds compute_layer_bounds(std::uint32_t src_width, std::uint32_t src_height,
                                 std::uint32_t canvas_width, std::uint32_t canvas_height,
                                 const LayerTransform& transform, const LayerCrop& crop) noexcept {
  LayerBounds out;
  out.rotation_deg = transform.rotation_deg;

  const std::uint32_t eff_w = src_width > 0U ? src_width : canvas_width;
  const std::uint32_t eff_h = src_height > 0U ? src_height : canvas_height;
  if (eff_w == 0U || eff_h == 0U || canvas_width == 0U || canvas_height == 0U ||
      crop.empty_area() || std::fabs(transform.scale_x) <= 1e-12 ||
      std::fabs(transform.scale_y) <= 1e-12) {
    out.clipped_empty = true;
    return out;
  }

  const double cl = std::clamp(crop.left, 0.0, 1.0);
  const double ct = std::clamp(crop.top, 0.0, 1.0);
  const double cr = std::clamp(crop.right, 0.0, 1.0);
  const double cb = std::clamp(crop.bottom, 0.0, 1.0);
  if (cl + cr >= 1.0 || ct + cb >= 1.0) {
    out.clipped_empty = true;
    return out;
  }

  const double x0 = cl * static_cast<double>(eff_w);
  const double x1 = (1.0 - cr) * static_cast<double>(eff_w);
  const double y0 = ct * static_cast<double>(eff_h);
  const double y1 = (1.0 - cb) * static_cast<double>(eff_h);

  // 直接复用与 CompositorOp 完全同源的 4x4 矩阵（已含围绕锚点的旋转）。
  const std::array<float, 16> m =
      fit_transform_matrix(transform, eff_w, eff_h, canvas_width, canvas_height);

  out.anchor = apply_col_major_affine(m, transform.anchor_x * static_cast<double>(eff_w),
                                      transform.anchor_y * static_cast<double>(eff_h));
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
