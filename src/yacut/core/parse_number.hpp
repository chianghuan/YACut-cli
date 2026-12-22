// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 跨平台、严格 locale-independent 的浮点数解析辅助。
// Apple libc++ 的浮点 std::from_chars 需要 iOS 26+，在 Apple 平台统一使用
// C locale 的 strtod_l(buf, &end, nullptr) 保持与 std::from_chars 一致的严格语义。

#include <cctype>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <string_view>

#if defined(__APPLE__)
#include <cstdlib>
#include <xlocale.h>
#endif

namespace yacut::core {

inline bool parse_finite_double(std::string_view sv, double& out) noexcept {
  if (sv.empty()) {
    return false;
  }
#if defined(__APPLE__)
  // 严格对齐 std::from_chars 语义：拒绝前导空白、前导 '+'、十六进制浮点（0x/0X）与超长输入。
  const unsigned char first = static_cast<unsigned char>(sv.front());
  if (std::isspace(first) != 0 || sv.front() == '+') {
    return false;
  }
  const std::string_view unsigned_part =
      (sv.front() == '-') ? std::string_view(sv.data() + 1, sv.size() - 1) : sv;
  if (unsigned_part.size() >= 2U && unsigned_part[0] == '0' &&
      (unsigned_part[1] == 'x' || unsigned_part[1] == 'X')) {
    return false;
  }
  constexpr std::size_t kMaxBuf = 127;
  if (sv.size() > kMaxBuf) {
    return false;
  }
  char buf[kMaxBuf + 1];
  std::memcpy(buf, sv.data(), sv.size());
  buf[sv.size()] = '\0';
  errno = 0;
  char* end_ptr = nullptr;
  const double val = strtod_l(buf, &end_ptr, nullptr);
  if (errno == ERANGE || end_ptr != buf + sv.size() || !std::isfinite(val)) {
    return false;
  }
  out = val;
  return true;
#else
  double val = 0.0;
  const char* begin = sv.data();
  const char* end = sv.data() + sv.size();
  const auto res = std::from_chars(begin, end, val);
  if (res.ec != std::errc{} || res.ptr != end || !std::isfinite(val)) {
    return false;
  }
  out = val;
  return true;
#endif
}

}  // namespace yacut::core
