// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/text/utf_utils.hpp"

#include <cstddef>

namespace yacut::text {
namespace {

constexpr char32_t kReplacementChar = U'\uFFFD';

inline bool is_continuation(unsigned char b) noexcept {
  return (b & 0xC0U) == 0x80U;
}

// WHATWG Encoding Standard UTF-8 decoder maximal-subpart step.
// 返回解码得到的码点；若非法则返回 false，并推进 pos 跳过最大非法子段（maximal subpart）。
bool decode_utf8_step(std::string_view utf8, std::size_t& pos, char32_t& out_cp) noexcept {
  const std::size_t n = utf8.size();
  const unsigned char b0 = static_cast<unsigned char>(utf8[pos]);

  if (b0 <= 0x7FU) {
    out_cp = static_cast<char32_t>(b0);
    ++pos;
    return true;
  }

  // 2-byte sequence: C2..DF, 80..BF (C0/C1 are overlong -> invalid 1-byte subpart)
  if (b0 >= 0xC2U && b0 <= 0xDFU) {
    if (pos + 1 >= n || !is_continuation(static_cast<unsigned char>(utf8[pos + 1]))) {
      ++pos;
      return false;
    }
    const unsigned char b1 = static_cast<unsigned char>(utf8[pos + 1]);
    out_cp = (static_cast<char32_t>(b0 & 0x1FU) << 6U) | static_cast<char32_t>(b1 & 0x3FU);
    pos += 2;
    return true;
  }

  // 3-byte sequence: E0..EF
  if (b0 >= 0xE0U && b0 <= 0xEFU) {
    const unsigned char lower1 = (b0 == 0xE0U) ? 0xA0U : 0x80U;  // reject overlong
    const unsigned char upper1 = (b0 == 0xEDU) ? 0x9FU : 0xBFU;  // reject surrogates U+D800..U+DFFF
    if (pos + 1 >= n) {
      ++pos;
      return false;
    }
    const unsigned char b1 = static_cast<unsigned char>(utf8[pos + 1]);
    if (b1 < lower1 || b1 > upper1) {
      ++pos;
      return false;
    }
    if (pos + 2 >= n) {
      pos += 2;
      return false;
    }
    const unsigned char b2 = static_cast<unsigned char>(utf8[pos + 2]);
    if (!is_continuation(b2)) {
      pos += 2;
      return false;
    }
    out_cp = (static_cast<char32_t>(b0 & 0x0FU) << 12U) |
             (static_cast<char32_t>(b1 & 0x3FU) << 6U) | static_cast<char32_t>(b2 & 0x3FU);
    pos += 3;
    return true;
  }

  // 4-byte sequence: F0..F4
  if (b0 >= 0xF0U && b0 <= 0xF4U) {
    const unsigned char lower1 = (b0 == 0xF0U) ? 0x90U : 0x80U;  // reject overlong
    const unsigned char upper1 = (b0 == 0xF4U) ? 0x8FU : 0xBFU;  // reject > U+10FFFF
    if (pos + 1 >= n) {
      ++pos;
      return false;
    }
    const unsigned char b1 = static_cast<unsigned char>(utf8[pos + 1]);
    if (b1 < lower1 || b1 > upper1) {
      ++pos;
      return false;
    }
    if (pos + 2 >= n) {
      pos += 2;
      return false;
    }
    const unsigned char b2 = static_cast<unsigned char>(utf8[pos + 2]);
    if (!is_continuation(b2)) {
      pos += 2;
      return false;
    }
    if (pos + 3 >= n) {
      pos += 3;
      return false;
    }
    const unsigned char b3 = static_cast<unsigned char>(utf8[pos + 3]);
    if (!is_continuation(b3)) {
      pos += 3;
      return false;
    }
    out_cp = (static_cast<char32_t>(b0 & 0x07U) << 18U) |
             (static_cast<char32_t>(b1 & 0x3FU) << 12U) |
             (static_cast<char32_t>(b2 & 0x3FU) << 6U) | static_cast<char32_t>(b3 & 0x3FU);
    pos += 4;
    return true;
  }

  // 0x80..0xC1, 0xF5..0xFF: single-byte invalid maximal subpart
  ++pos;
  return false;
}

inline bool is_filtered_control(char32_t cp) noexcept {
  if (cp == U'\n' || cp == U'\t') {
    return false;
  }
  return cp < 0x20U || cp == 0x7FU;
}

}  // namespace

core::Expected<Utf32NormalizeResult> normalize_and_decode_utf32(std::string_view utf8,
                                                                UtfDecodeMode mode) {
  Utf32NormalizeResult result;
  result.codepoints.reserve(utf8.size());

  std::size_t pos = 0;
  bool first_scalar = true;

  while (pos < utf8.size()) {
    char32_t cp = 0;
    const bool valid = decode_utf8_step(utf8, pos, cp);
    if (!valid) {
      if (mode == UtfDecodeMode::strict) {
        return core::ErrorCode::invalid_argument;
      }
      result.had_invalid_utf8 = true;
      first_scalar = false;
      result.codepoints.push_back(kReplacementChar);
      continue;
    }

    // 剥离单个前导 BOM (U+FEFF)
    if (first_scalar) {
      first_scalar = false;
      if (cp == U'\uFEFF') {
        continue;
      }
    }

    if (cp == U'\0') {
      if (mode == UtfDecodeMode::strict) {
        return core::ErrorCode::invalid_argument;
      }
      result.had_nul = true;
      continue;
    }

    // 规范化 \r\n 与 \r -> \n
    if (cp == U'\r') {
      if (pos < utf8.size() && utf8[pos] == '\n') {
        ++pos;
      }
      result.codepoints.push_back(U'\n');
      continue;
    }

    if (is_filtered_control(cp)) {
      continue;
    }

    result.codepoints.push_back(cp);
  }

  return result;
}

std::string encode_utf32_to_utf8(std::u32string_view utf32) {
  std::string out;
  out.reserve(utf32.size());
  for (char32_t cp : utf32) {
    if (cp > 0x10FFFFU || (cp >= 0xD800U && cp <= 0xDFFFU)) {
      cp = kReplacementChar;
    }
    if (cp <= 0x7FU) {
      out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFU) {
      out.push_back(static_cast<char>(0xC0U | (cp >> 6U)));
      out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp <= 0xFFFFU) {
      out.push_back(static_cast<char>(0xE0U | (cp >> 12U)));
      out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
      out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else {
      out.push_back(static_cast<char>(0xF0U | (cp >> 18U)));
      out.push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
      out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
      out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    }
  }
  return out;
}

bool is_unicode_whitespace(char32_t cp) noexcept {
  if (cp == U' ' || (cp >= 0x0009U && cp <= 0x000DU)) {
    return true;
  }
  if (cp == 0x0085U || cp == 0x00A0U || cp == 0x1680U || cp == 0x2028U || cp == 0x2029U ||
      cp == 0x202FU || cp == 0x205FU || cp == 0x3000U) {
    return true;
  }
  return cp >= 0x2000U && cp <= 0x200AU;
}

}  // namespace yacut::text
