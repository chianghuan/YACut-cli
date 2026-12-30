// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 内部 Skia 桥接头：仅供 src/yacut/vector/*.cpp 与 src/yacut/platform/{apple,vulkan} 包含。
// 本头文件本身仅使用前置声明，绝不引入任何 <Sk*.h> 头文件。

#include <cstdint>
#include <functional>
#include <memory>
#include <span>

#include "yacut/vector/colr_glyph.hpp"

class SkCanvas;
class SkPaint;
class SkPath;
class SkTypeface;

namespace yacut::vector {
class SvgDocument;
class VectorPath;
class VectorShader;
struct VectorGlyphRun;
struct VectorPaint;
}  // namespace yacut::vector

namespace yacut::vector::internal {

// 将 SvgDocument 按目标矩形绘制到指定 SkCanvas。
void render_svg_document_to_canvas(const SvgDocument& doc, SkCanvas* canvas,
                                   float dst_x, float dst_y,
                                   float dst_w, float dst_h) noexcept;

// 在目标 SkCanvas 上回放 hal::VectorRenderRequest::scene 不透明矢量场景载荷。
// 当 source_width/height > 0 且与 target_width/height 不同时自动做等比/目标视口缩放。
bool replay_opaque_vector_scene(const std::shared_ptr<const void>& opaque_scene,
                                SkCanvas* canvas,
                                float source_width,
                                float source_height,
                                std::uint32_t target_width,
                                std::uint32_t target_height) noexcept;

// 从自定义 SkCanvas 绘制回调构造不透明矢量场景载荷（供内部单测或底层桥接使用）。
std::shared_ptr<const void> make_custom_canvas_scene(
    float width, float height, std::function<void(SkCanvas*)> draw_fn);

// 内部桥接：提取 VectorPath 底层只读 SkPath 指针（无效时返回 nullptr）。
const SkPath* extract_sk_path(const VectorPath& path) noexcept;

// 内部桥接：将 VectorShader 绑定到目标 SkPaint（若 shader 有效）。
void apply_vector_shader_to_paint(const VectorShader& shader, SkPaint* paint) noexcept;

// 内部桥接：获取或创建带引用计数（已 ref()）的缓存 SkTypeface*（调用方用 sk_sp<SkTypeface> 接管）。
SkTypeface* get_or_ref_cached_sk_typeface(std::uint64_t face_cache_id,
                                          std::span<const std::uint8_t> font_bytes,
                                          std::uint32_t face_index,
                                          std::span<const ColrVarAxis> var_axes);

// 内部桥接：将排版好的字形簇绘制到目标 SkCanvas（单色走 SkTextBlob，彩色走 COLR/sbix 分流）。
void draw_vector_glyph_run_to_canvas(const VectorGlyphRun& run, SkCanvas* canvas,
                                     const SkPaint& sk_paint, const VectorPaint& vp);

}  // namespace yacut::vector::internal
