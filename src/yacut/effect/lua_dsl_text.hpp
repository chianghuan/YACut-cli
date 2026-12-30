// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <memory>
#include <string_view>

struct lua_State;

#include "yacut/text/text_layout.hpp"
#include "yacut/vector/vector_scene.hpp"

namespace yacut::effect::dsl {

struct LuaDslEvalSession;

// 向沙箱 safe_stdlib 注册冻结只读 text.* 模块（measure / break_lines）。
void register_text_module(lua_State* L, int stdlib_idx);

text::TextLayoutStyle parse_dsl_text_style(lua_State* L, int style_idx, float explicit_max_width,
                                           bool default_auto_wrap);

std::shared_ptr<const text::CachedTextLayout> resolve_cached_text_layout(
    LuaDslEvalSession& session, std::string_view utf8_text, const text::TextLayoutStyle& style);

// 将同一份 CachedTextLayout 按 FontFaceHandle 聚合成 VectorGlyphRun 送入 VectorSceneBuilder::draw_glyph_run。
void emit_text_layout_to_builder(const text::CachedTextLayout& layout,
                                 vector::VectorSceneBuilder& builder, float origin_x,
                                 float origin_y, bool origin_is_top_left,
                                 const vector::VectorPaint& paint);

}  // namespace yacut::effect::dsl
