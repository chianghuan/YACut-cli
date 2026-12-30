// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Pimpl 封装的不可变 2D SVG 路径与多轮廓弧长几何测量（底层基于 SkParsePath + SkContourMeasure，
// 公开头零 <Sk*.h> 暴露）。

#include <memory>
#include <optional>
#include <string_view>

#include "yacut/core/error.hpp"
#include "yacut/export.hpp"

namespace yacut::vector {

struct VectorRect {
  float x = 0.0F;
  float y = 0.0F;
  float width = 0.0F;
  float height = 0.0F;
};

struct VectorPosTan {
  float x = 0.0F;
  float y = 0.0F;
  float degrees = 0.0F;  // atan2(tan.y, tan.x) * 180 / pi，顺时针角度制（与 rotate_degrees 一致）
};

struct VectorTrimSpec {
  float start = 0.0F;   // [0, 1]
  float end = 1.0F;     // [0, 1]
  float offset = 0.0F;  // 相位偏移（归一化弧长比例，如 0.25 表示整体顺延 25%）
};

class YACUT_API VectorPath {
 public:
  VectorPath() = default;
  ~VectorPath() = default;

  VectorPath(const VectorPath&) = default;
  VectorPath& operator=(const VectorPath&) = default;
  VectorPath(VectorPath&&) noexcept = default;
  VectorPath& operator=(VectorPath&&) noexcept = default;

  static core::Expected<VectorPath> from_svg_string(std::string_view svg_path_d);

  bool valid() const noexcept;
  float total_length() const noexcept;
  VectorRect tight_bounds() const noexcept;

  // progress ∈ [0, 1]（自动 clamp 到 [0, 1]）：支持多子轮廓（multi-contour）总弧长累加寻址；
  // 空路径、零长路径或非有限输入返回 std::nullopt。
  std::optional<VectorPosTan> pos_tan(float progress) const noexcept;

  struct Impl;
  const std::shared_ptr<const Impl>& impl() const noexcept { return impl_; }

 private:
  explicit VectorPath(std::shared_ptr<const Impl> impl) noexcept;
  std::shared_ptr<const Impl> impl_;
};

}  // namespace yacut::vector
