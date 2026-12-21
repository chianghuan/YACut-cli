// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 严格 UTF-8 -> UTF-32 规范化与解码工具（零第三方头文件依赖）。
// 供 draft_validator 与排版引擎共享，保证 spans[] 0-based UTF-32 码点索引与
// HarfBuzz glyph_info.cluster 1:1 零漂移。

#include <cstdint>
#include <string>
#include <string_view>

#include "yacut/core/error.hpp"
#include "yacut/export.hpp"

namespace yacut::text {

enum class UtfDecodeMode : std::uint8_t {
  // 严格校验：拒绝过长编码、截断尾字节、> U+10FFFF、代理项 U+D800..U+DFFF 与 U+0000。
  strict = 0,
  // 容错模式：按 WHATWG maximal-subpart 规则将非法 UTF-8 替换为 U+FFFD，并过滤 C0 控制字符。
  replace_invalid = 1,
};

struct Utf32NormalizeResult {
  std::u32string codepoints;
  bool had_invalid_utf8 = false;
  bool had_nul = false;
};

// 严格 UTF-8 -> UTF-32 规范化：
// 1. 剥离单个前导 BOM (U+FEFF)；
// 2. 将 \r\n 与 \r 统一规范化为 \n；
// 3. 标量解码：strict 模式下拒绝非法 UTF-8 与 U+0000（返回 ErrorCode::invalid_argument）；
//    replace_invalid 模式下按 WHATWG maximal-subpart 替换为 U+FFFD；
// 4. 一致性过滤 C0 控制字符（保留 \n、\t，剔除其余 0x00..0x1F 及 0x7F）。
YACUT_API core::Expected<Utf32NormalizeResult> normalize_and_decode_utf32(
    std::string_view utf8, UtfDecodeMode mode = UtfDecodeMode::strict);

// 将合法 UTF-32 标量序列编码为 UTF-8（非法代理项或 > U+10FFFF 替换为 U+FFFD）。
YACUT_API std::string encode_utf32_to_utf8(std::u32string_view utf32);

// 判断码点是否属于 Unicode White_Space 属性（用于动画空白单元排除与断行辅助）。
YACUT_API bool is_unicode_whitespace(char32_t cp) noexcept;

}  // namespace yacut::text
