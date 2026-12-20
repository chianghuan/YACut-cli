// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 跨平台桌面输出面共用的 CPU BGRA/RGBA 呈现缩放与黑边填充工具。
// 结合 core::PresentMapping，同时支持 aspect_fit（等比黑边）、aspect_fill（等比裁切）与 stretch。

#include <cstdint>
#include <vector>

#include "yacut/core/present_geometry.hpp"
#include "yacut/export.hpp"

namespace yacut::platform::common {

// 按 mapping 将源 BGRA8 / RGBA8 图像写入视口大小的 BGRA8 缓冲 out_bgra（未覆盖区填不透明黑）。
// - 返回 false 表示 1:1 满视口 BGRA 直通，调用方可直接把 source 原样提交，省去整帧拷贝。
// - 返回 true 表示已将结果写入 out_bgra（尺寸为 viewport_width * viewport_height * 4）。
YACUT_API bool blit_present_bgra(const std::uint8_t* source, std::uint32_t src_width,
                                 std::uint32_t src_height, bool swap_red_blue,
                                 std::uint32_t viewport_width, std::uint32_t viewport_height,
                                 const core::PresentMapping& mapping,
                                 std::vector<std::uint8_t>& out_bgra);

}  // namespace yacut::platform::common
