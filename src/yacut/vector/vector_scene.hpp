// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Pimpl 封装的不可变 2D 矢量场景载荷（底层基于 SkPicture，零 Skia 头文件暴露）：
// - 支持从 SvgDocument、LottieAnimation 或命令式 VectorSceneBuilder（支持 >1.0 线性浮点 HDR 颜色、
//   SVG Path 'd' 曲线、圆角矩形、内置 SkSL / Perlin Noise / 三大 HDR 渐变画笔、Trim/Dash、
//   阴影/高斯模糊、裁剪栈与 SkTextBlob 字形簇）录制；
// - 通过 opaque_payload() 生成类型安全的不透明 std::shared_ptr<const void> 直通 hal::VectorRenderRequest；
// - 同时提供 CPU 软光栅兜底（支持 bgra8 / rgba8 / rgba16f）。

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "yacut/core/video_types.hpp"
#include "yacut/export.hpp"
#include "yacut/hal/media_info.hpp"
#include "yacut/vector/vector_path.hpp"
#include "yacut/vector/vector_shader.hpp"
#include "yacut/vector/vector_text.hpp"

namespace yacut::vector {

class SvgDocument;

enum class VectorStrokeCap : std::uint8_t {
  butt = 0,
  round,
  square,
};

enum class VectorStrokeJoin : std::uint8_t {
  miter = 0,
  round,
  bevel,
};

struct VectorDropShadow {
  float dx = 0.0F;
  float dy = 0.0F;
  float blur_sigma = 0.0F;
  VectorColor4f color{0.0F, 0.0F, 0.0F, 0.5F};
  bool color_is_linear = true;
};

struct VectorPaint {
  bool stroke = false;  // false = fill, true = stroke
  VectorColor4f color{1.0F, 1.0F, 1.0F, 1.0F};
  float stroke_width = 1.0F;
  VectorStrokeCap stroke_cap = VectorStrokeCap::butt;
  VectorStrokeJoin stroke_join = VectorStrokeJoin::miter;
  float miter_limit = 4.0F;
  bool anti_alias = true;
  // 为 true 时 color 按线性 sRGB 解释（支持 >1.0 HDR 浮点原值直写 RGBA16F）；false 时按 sRGB 编码解释。
  bool color_is_linear = true;
  core::BlendMode blend_mode = core::BlendMode::source_over;
  bool has_linear_gradient = false;
  VectorLinearGradient linear_gradient{};

  // Milestone 3 程序化画笔、描边裁剪/虚线、高斯模糊与投影扩展：
  VectorShader shader{};
  std::optional<VectorTrimSpec> trim{};
  std::vector<float> stroke_dasharray{};
  float stroke_dashoffset = 0.0F;
  float blur_sigma = 0.0F;
  std::optional<VectorDropShadow> shadow{};
};

class YACUT_API VectorScene {
 public:
  VectorScene() = default;
  ~VectorScene() = default;

  VectorScene(const VectorScene&) = default;
  VectorScene& operator=(const VectorScene&) = default;
  VectorScene(VectorScene&&) noexcept = default;
  VectorScene& operator=(VectorScene&&) noexcept = default;

  static VectorScene from_svg(const SvgDocument& document);

  bool valid() const noexcept;
  float width() const noexcept;
  float height() const noexcept;
  VectorRect cull_bounds() const noexcept;

  // 产出可直接赋给 hal::VectorRenderRequest::scene 的不透明只读载荷句柄。
  std::shared_ptr<const void> opaque_payload() const noexcept;

  // CPU 光栅化兜底（支持 bgra8 / rgba8 / rgba16f；rgba16f 使用线性 sRGB 工作空间）。
  bool rasterize_cpu(std::uint8_t* dst, std::uint32_t dst_width, std::uint32_t dst_height,
                     std::size_t dst_stride, core::PixelFormat format,
                     hal::AlphaMode alpha_mode = hal::AlphaMode::premultiplied,
                     bool clear_transparent = true) const;

  // 直接回放 opaque_payload() 不透明句柄到 CPU 像素缓冲（供 PassDispatch::vector_scene CPU 兜底使用）。
  static bool rasterize_opaque_cpu(const std::shared_ptr<const void>& opaque_scene,
                                   float source_width, float source_height, std::uint8_t* dst,
                                   std::uint32_t dst_width, std::uint32_t dst_height,
                                   std::size_t dst_stride, core::PixelFormat format,
                                   hal::AlphaMode alpha_mode = hal::AlphaMode::premultiplied,
                                   bool clear_transparent = true);

  struct Impl;
  explicit VectorScene(std::shared_ptr<const Impl> impl) noexcept;

 private:
  std::shared_ptr<const Impl> impl_;
};

// 纯 CPU 无锁 2D 矢量录制器（内部基于 SkPictureRecorder）。
class YACUT_API VectorSceneBuilder {
 public:
  VectorSceneBuilder(float width, float height);
  ~VectorSceneBuilder();

  VectorSceneBuilder(const VectorSceneBuilder&) = delete;
  VectorSceneBuilder& operator=(const VectorSceneBuilder&) = delete;

  void save();
  void save_layer(float opacity, core::BlendMode blend = core::BlendMode::source_over,
                  float blur_sigma = 0.0F);
  void restore();
  void translate(float dx, float dy);
  void scale(float sx, float sy);
  void rotate_degrees(float degrees);
  void skew(float sx, float sy);

  void clip_rect(const VectorRect& rect, bool anti_alias = true);
  void clip_round_rect(const VectorRect& rect, float rx, float ry, bool anti_alias = true);
  void clip_path(const VectorPath& path, bool anti_alias = true);

  void clear(const VectorColor4f& color);
  void draw_rect(const VectorRect& rect, const VectorPaint& paint);
  void draw_round_rect(const VectorRect& rect, float rx, float ry, const VectorPaint& paint);
  void draw_circle(float cx, float cy, float radius, const VectorPaint& paint);
  void draw_oval(const VectorRect& rect, const VectorPaint& paint);
  void draw_line(float x0, float y0, float x1, float y1, const VectorPaint& paint);
  void draw_path(const VectorPath& path, const VectorPaint& paint);
  bool draw_svg_path(std::string_view svg_path_d, const VectorPaint& paint);
  void draw_glyph_run(const VectorGlyphRun& run, const VectorPaint& paint);
  void draw_svg(const SvgDocument& document, const VectorRect& dst_rect);
  void draw_scene(const VectorScene& scene, float x = 0.0F, float y = 0.0F);

  VectorScene finish();

 private:
  struct BuilderImpl;
  std::unique_ptr<BuilderImpl> impl_;
};

}  // namespace yacut::vector
