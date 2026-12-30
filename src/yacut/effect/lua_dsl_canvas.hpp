// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

struct lua_State;

namespace yacut::effect::dsl {

// 向沙箱 safe_stdlib 注册冻结只读 canvas.* 模块（render / cache / path / shader / noise / *_gradient）。
void register_canvas_module(lua_State* L, int stdlib_idx);

}  // namespace yacut::effect::dsl
