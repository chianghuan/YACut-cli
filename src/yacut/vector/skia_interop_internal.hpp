// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 内部 SkCanvas* 桥接头：仅供 src/yacut/vector/*.cpp 与 src/yacut/platform/{apple,vulkan} 包含。
// 本头文件本身仅前置声明 SkCanvas，不引入任何 <Sk*.h> 头文件。

#include <cstdint>
#include <functional>
#include <memory>

class SkCanvas;

namespace yacut::vector {
class SvgDocument;
}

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

}  // namespace yacut::vector::internal
