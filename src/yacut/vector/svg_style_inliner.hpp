// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 纯 C++ SVG <style> CSS 选择器属性内联预展开器（零 Skia / 第三方头文件暴露）：
// - 解析 <style>...</style>（含 <![CDATA[...]]> 与 CSS 注释）中的 tag / .class / #id /
//   组合与后代选择器及逗号并列选择器；
// - 按 CSS 特异性优先级将 fill / stroke / stroke-width / stroke-linecap / stroke-linejoin /
//   stroke-dasharray / stroke-dashoffset / opacity / fill-opacity / stroke-opacity /
//   stop-color / stop-opacity 等表现属性拍平为 XML 元素属性；
// - 严守优先级：绝不覆盖元素已有的更高优先级内联 style="..." 属性，且保证零重复 XML 属性名。

#include <string>
#include <string_view>

#include "yacut/export.hpp"

namespace yacut::vector {

// 将 SVG XML 文本中的 <style> CSS 规则预展开为节点表现属性；若不含 <style> 则原样返回。
YACUT_API std::string inline_svg_styles(std::string_view svg_xml);

}  // namespace yacut::vector
