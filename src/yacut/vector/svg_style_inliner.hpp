// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 纯 C++ SVG <style> CSS 选择器属性内联预展开器与声明式 #id / trim 属性覆写辅助器
// （零 Skia / 第三方头文件暴露）：
// - 解析 <style>...</style>（含 <![CDATA[...]]> 与 CSS 注释）中的 tag / .class / #id /
//   组合与后代选择器及逗号并列选择器；
// - 按 CSS 特异性优先级将 fill / stroke / stroke-width / stroke-linecap / stroke-linejoin /
//   stroke-dasharray / stroke-dashoffset / opacity / fill-opacity / stroke-opacity /
//   stop-color / stop-opacity 等表现属性拍平为 XML 元素属性；
// - 支持按全局几何节点或 #id 动态覆写 fill / stroke / stroke_width / opacity / visible，
//   并按每个几何图元真实弧长精确换算 stroke-dasharray + stroke-dashoffset 实现 SVG Trim Paths。

#include <cmath>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

#include "yacut/export.hpp"

namespace yacut::vector {

struct SvgNodeOverride {
  std::optional<std::string> fill;
  std::optional<std::string> stroke;
  std::optional<float> stroke_width;
  std::optional<float> opacity;
  std::optional<bool> visible;  // false -> display="none"

  bool is_empty() const noexcept {
    return !fill.has_value() && !stroke.has_value() && !stroke_width.has_value() &&
           !opacity.has_value() && !visible.has_value();
  }
  bool operator==(const SvgNodeOverride&) const noexcept = default;
};

struct SvgStyleOverrides {
  float trim_start = 0.0F;
  float trim_end = 1.0F;
  float trim_offset = 0.0F;
  SvgNodeOverride global;
  // 键支持带或不带前导 '#'（如 "#arrow" 或 "arrow" 归一匹配元素 id="arrow"）。
  std::unordered_map<std::string, SvgNodeOverride> by_id;

  bool is_identity() const noexcept {
    if (std::fabs(trim_start) > 1e-6F || std::fabs(trim_end - 1.0F) > 1e-6F) {
      return false;
    }
    if (!global.is_empty()) {
      return false;
    }
    for (const auto& [_, node_ov] : by_id) {
      if (!node_ov.is_empty()) {
        return false;
      }
    }
    return true;
  }

  bool operator==(const SvgStyleOverrides&) const noexcept = default;
};

// 将 SVG XML 文本中的 <style> CSS 规则预展开为节点表现属性；若不含 <style> 则原样返回。
YACUT_API std::string inline_svg_styles(std::string_view svg_xml);

// 先执行 inline_svg_styles 展开 <style>，再流式应用全局 / #id 属性覆写与几何弧长 Trim Paths。
YACUT_API std::string apply_svg_style_overrides(std::string_view svg_xml,
                                                const SvgStyleOverrides& overrides);

}  // namespace yacut::vector
