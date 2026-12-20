// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <thorvg.h>

namespace yacut::pipeline {

// 进程级单次初始化 ThorVG 引擎（使用 0 后台工作线程，渲染在调用方 decode 执行器同步执行）。
// 通过单个 inline 函数内的静态 Guard 保证跨 TU（Lottie / SVG）只触发一次 init(0)/term()。
inline void ensure_thorvg_initialized() noexcept {
  struct Guard {
    Guard() { static_cast<void>(tvg::Initializer::init(0)); }
    ~Guard() { static_cast<void>(tvg::Initializer::term()); }
  };
  static const Guard kGuard;
  (void)kGuard;
}

}  // namespace yacut::pipeline
