// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 图层合成几何与包围盒纯计算原语（零渲染器 / FFmpeg / OS SDK 依赖）：
//
// 1. CompositorOp 与 UI 选框/点选（query_clip_bounds / hit_test）共用同一份
//    fit_transform_matrix()，保证选框与 GPU/CPU 实际渲染结果像素级严格一致；
// 2. compute_layer_bounds() 在纯 CPU 下直接算出 OBB 四角、AABB 外接框与画布锚点，
//    百纳秒级无锁完成，天然适配 60/120Hz 关键帧动画与拖拽交互。

#include <array>
#include <cstdint>

#include "yacut/core/animation/anim_track.hpp"   // Vec2
#include "yacut/core/runtime/effect_params.hpp"  // LayerTransform, LayerCrop
#include "yacut/export.hpp"

namespace yacut::core {

// 某时刻图层在画布像素坐标系下的几何包围盒。
struct LayerBounds {
  // OBB 有向包围盒四角（顺时针：Top-Left, Top-Right, Bottom-Right, Bottom-Left，画布像素制）。
  std::array<Vec2, 4> corners{};
  // AABB 轴对齐外接框（画布像素制）。
  double min_x = 0.0;
  double min_y = 0.0;
  double max_x = 0.0;
  double max_y = 0.0;
  // 变换锚点在画布上的像素坐标。
  Vec2 anchor{};
  double rotation_deg = 0.0;
  // 全裁空或缩放到零面积时为 true。
  bool clipped_empty = false;

  double width() const noexcept { return max_x - min_x; }
  double height() const noexcept { return max_y - min_y; }
};

// 将像素制 LayerTransform（不含旋转）转为 4x4 列主序仿射矩阵。
YACUT_API std::array<float, 16> transform_matrix(const LayerTransform& transform) noexcept;

// 将源图等比 letterbox 适配到画布后再叠加 LayerTransform（含围绕 anchor 的顺时针旋转）的
// 4x4 列主序矩阵。CompositorOp 与 compute_layer_bounds 共用同一份实现。
YACUT_API std::array<float, 16> fit_transform_matrix(const LayerTransform& transform,
                                                     std::uint32_t src_width,
                                                     std::uint32_t src_height,
                                                     std::uint32_t canvas_width,
                                                     std::uint32_t canvas_height) noexcept;

// 纯 CPU 计算某时刻图层在画布像素空间下的 OBB / AABB / 锚点。
// 当 transform 中已含 rotation_deg / anchor_x / anchor_y 时直接使用；也可通过可选参数覆盖。
YACUT_API LayerBounds compute_layer_bounds(std::uint32_t src_width, std::uint32_t src_height,
                                           std::uint32_t canvas_width, std::uint32_t canvas_height,
                                           const LayerTransform& transform,
                                           const LayerCrop& crop = {}) noexcept;

// 便捷重载（显式覆盖旋转角与锚点）。
YACUT_API LayerBounds compute_layer_bounds(std::uint32_t src_width, std::uint32_t src_height,
                                           std::uint32_t canvas_width, std::uint32_t canvas_height,
                                           const LayerTransform& transform, const LayerCrop& crop,
                                           double rotation_deg, Vec2 anchor_norm) noexcept;

// 判断画布像素点 canvas_pt 是否落在 LayerBounds 的 OBB 凸四边形内（兼容负缩放镜像翻转）。
YACUT_API bool point_in_obb(const LayerBounds& bounds, Vec2 canvas_pt) noexcept;

}  // namespace yacut::core
