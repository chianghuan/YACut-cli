// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <string>
#include <string_view>

struct lua_State;

#include "yacut/core/error.hpp"
#include "yacut/vector/vector_scene.hpp"

namespace yacut::effect::dsl {

struct LuaDslEvalSession;

// 向沙箱 safe_stdlib 注册冻结只读 svg.* 模块（render / escape / cache / asset）。
void register_svg_module(lua_State* L, int stdlib_idx);

// 从当前 EffectPackage::assets 读取并缓存包内 .svg 矢量场景（供 svg.asset 与 c:draw_svg_asset 共享）。
core::Expected<vector::VectorScene> load_package_svg_asset_scene(
    LuaDslEvalSession& session, std::string_view rel_path, std::string* err_out = nullptr);

}  // namespace yacut::effect::dsl
