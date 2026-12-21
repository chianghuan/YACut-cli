// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 字幕编解码内部共享工具：BOM 剥离、行切分、时间戳解析/格式化、颜色编解码与 UTF-8 计数。

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/core/error.hpp"
#include "yacut/text/subtitle_types.hpp"

namespace yacut::text::detail {

inline constexpr std::string_view kUtf8Bom = "\xEF\xBB\xBF";
inline constexpr std::string_view kUtf8Replacement = "\xEF\xBF\xBD";
inline constexpr std::string_view kUtf8Nbsp = "\xC2\xA0";

// 剥离 UTF-8 BOM，检测并转码 UTF-16 LE/BE BOM（严格代理对校验），校验/容错替换非法 UTF-8。
core::Expected<std::string> decode_subtitle_utf8(std::string_view raw, bool fault_tolerant,
                                                 std::vector<std::string>& warnings);

// 统一 end <= start 策略：end < start 严格模式报 invalid_argument / 容错模式告警丢弃；
// end == start 统一告警 zero_duration_cue 并丢弃。返回 true 表示保留该 Cue。
core::Expected<bool> validate_cue_time_range(core::Timestamp start, core::Timestamp end,
                                             std::string_view format_tag, std::size_t line_or_idx,
                                             bool fault_tolerant,
                                             std::vector<std::string>& warnings);

// Unicode Script 感知词间空格判定（CJK/假名/谚文/泰/老挝/高棉/缅甸文不插空格；
// 拉丁含重音拉丁、西里尔、希腊、阿拉伯、希伯来与数字按需插空格）。
bool needs_space_between(std::string_view prev, std::string_view next) noexcept;

// 按 (start, end, original_index) 稳定排序，完整保留同轨重叠 Cue。
void stable_sort_cues(std::vector<SubtitleCue>& cues);

inline std::string_view strip_utf8_bom(std::string_view s) noexcept {
  if (s.size() >= kUtf8Bom.size() && s.substr(0, kUtf8Bom.size()) == kUtf8Bom) {
    s.remove_prefix(kUtf8Bom.size());
  }
  return s;
}

inline bool is_ascii_space(char ch) noexcept {
  return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\f' || ch == '\v';
}

inline std::string_view trim_ascii(std::string_view s) noexcept {
  while (!s.empty() && is_ascii_space(s.front())) {
    s.remove_prefix(1);
  }
  while (!s.empty() && is_ascii_space(s.back())) {
    s.remove_suffix(1);
  }
  return s;
}

inline char ascii_lower(char ch) noexcept {
  return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
}

inline std::string to_lower_ascii(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char ch : s) {
    out.push_back(ascii_lower(ch));
  }
  return out;
}

inline bool iequals_ascii(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (ascii_lower(a[i]) != ascii_lower(b[i])) {
      return false;
    }
  }
  return true;
}

inline bool istarts_with_ascii(std::string_view s, std::string_view prefix) noexcept {
  return s.size() >= prefix.size() && iequals_ascii(s.substr(0, prefix.size()), prefix);
}

inline std::vector<std::string_view> split_lines(std::string_view content) {
  std::vector<std::string_view> lines;
  std::size_t pos = 0;
  while (pos <= content.size()) {
    const std::size_t nl = content.find_first_of("\r\n", pos);
    if (nl == std::string_view::npos) {
      lines.push_back(content.substr(pos));
      break;
    }
    lines.push_back(content.substr(pos, nl - pos));
    if (content[nl] == '\r' && nl + 1 < content.size() && content[nl + 1] == '\n') {
      pos = nl + 2;
    } else {
      pos = nl + 1;
    }
  }
  return lines;
}

inline bool parse_int64(std::string_view sv, std::int64_t& out) noexcept {
  sv = trim_ascii(sv);
  if (sv.empty()) {
    return false;
  }
  std::int64_t value = 0;
  const auto res = std::from_chars(sv.data(), sv.data() + sv.size(), value);
  if (res.ec != std::errc{} || res.ptr != sv.data() + sv.size()) {
    return false;
  }
  out = value;
  return true;
}

inline bool parse_uint64(std::string_view sv, std::uint64_t& out) noexcept {
  sv = trim_ascii(sv);
  if (sv.empty()) {
    return false;
  }
  std::uint64_t value = 0;
  const auto res = std::from_chars(sv.data(), sv.data() + sv.size(), value);
  if (res.ec != std::errc{} || res.ptr != sv.data() + sv.size()) {
    return false;
  }
  out = value;
  return true;
}

inline bool parse_double_sv(std::string_view sv, double& out) noexcept {
  sv = trim_ascii(sv);
  if (sv.empty()) {
    return false;
  }
  double value = 0.0;
  const auto res = std::from_chars(sv.data(), sv.data() + sv.size(), value);
  if (res.ec != std::errc{} || res.ptr != sv.data() + sv.size() || !std::isfinite(value)) {
    return false;
  }
  out = value;
  return true;
}

// 解析 HH:MM:SS,mmm / HH:MM:SS.mmm / MM:SS.mmm / H:MM:SS.cc 格式时间戳。
inline bool parse_hms_timestamp(std::string_view sv, core::Timestamp& out) noexcept {
  sv = trim_ascii(sv);
  if (sv.empty()) {
    return false;
  }
  const std::size_t sep = sv.find_first_of(",.");
  const std::string_view hms = (sep == std::string_view::npos) ? sv : sv.substr(0, sep);
  const std::string_view frac = (sep == std::string_view::npos) ? std::string_view{}
                                                                : sv.substr(sep + 1);

  std::uint64_t hours = 0;
  std::uint64_t minutes = 0;
  std::uint64_t seconds = 0;
  const std::size_t c1 = hms.find(':');
  if (c1 == std::string_view::npos) {
    return false;
  }
  const std::size_t c2 = hms.find(':', c1 + 1);
  if (c2 == std::string_view::npos) {
    if (!parse_uint64(hms.substr(0, c1), minutes) ||
        !parse_uint64(hms.substr(c1 + 1), seconds)) {
      return false;
    }
  } else {
    if (hms.find(':', c2 + 1) != std::string_view::npos ||
        !parse_uint64(hms.substr(0, c1), hours) ||
        !parse_uint64(hms.substr(c1 + 1, c2 - c1 - 1), minutes) ||
        !parse_uint64(hms.substr(c2 + 1), seconds)) {
      return false;
    }
  }
  if (minutes >= 60 || seconds >= 60) {
    return false;
  }

  std::uint64_t ms = 0;
  if (!frac.empty()) {
    const std::string_view digits = frac.substr(0, std::min<std::size_t>(frac.size(), 3));
    std::uint64_t raw = 0;
    if (!parse_uint64(digits, raw)) {
      return false;
    }
    if (digits.size() == 1) {
      ms = raw * 100;
    } else if (digits.size() == 2) {
      ms = raw * 10;
    } else {
      ms = raw;
    }
  }

  const std::uint64_t total_ms = ((hours * 3600ULL) + (minutes * 60ULL) + seconds) * 1000ULL + ms;
  constexpr std::uint64_t kMaxSafeMs =
      static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) / 1'000'000ULL;
  if (total_ms > kMaxSafeMs) {
    return false;
  }
  out = std::chrono::milliseconds{static_cast<std::int64_t>(total_ms)};
  return true;
}

inline std::string format_hms_timestamp(core::Timestamp ts, char frac_sep,
                                        bool centiseconds = false) {
  const std::int64_t raw_ns = std::max<std::int64_t>(0, ts.count());
  const std::int64_t total_ms = (raw_ns + 500'000) / 1'000'000;
  const std::int64_t ms = total_ms % 1000;
  const std::int64_t total_s = total_ms / 1000;
  const std::int64_t sec = total_s % 60;
  const std::int64_t min = (total_s / 60) % 60;
  const std::int64_t hrs = total_s / 3600;
  std::array<char, 32> buf{};
  if (centiseconds) {
    const std::int64_t cs = ms / 10;
    std::snprintf(buf.data(), buf.size(), "%lld:%02lld:%02lld%c%02lld",
                  static_cast<long long>(hrs), static_cast<long long>(min),
                  static_cast<long long>(sec), frac_sep, static_cast<long long>(cs));
  } else {
    std::snprintf(buf.data(), buf.size(), "%02lld:%02lld:%02lld%c%03lld",
                  static_cast<long long>(hrs), static_cast<long long>(min),
                  static_cast<long long>(sec), frac_sep, static_cast<long long>(ms));
  }
  return std::string(buf.data());
}

// 解析 "START --> END [trailing]" 形式的时间轴行（SRT 与 WebVTT 共用）。
inline bool parse_cue_time_range(std::string_view line, core::Timestamp& start,
                                 core::Timestamp& end, std::string_view& trailing) noexcept {
  const std::size_t arrow = line.find("-->");
  if (arrow == std::string_view::npos) {
    return false;
  }
  const std::string_view lhs = trim_ascii(line.substr(0, arrow));
  std::string_view rhs = trim_ascii(line.substr(arrow + 3));
  const std::size_t sp = rhs.find_first_of(" \t");
  const std::string_view end_tok = (sp == std::string_view::npos) ? rhs : rhs.substr(0, sp);
  trailing = (sp == std::string_view::npos) ? std::string_view{} : trim_ascii(rhs.substr(sp + 1));
  return parse_hms_timestamp(lhs, start) && parse_hms_timestamp(end_tok, end);
}

inline bool parse_hex_byte(std::string_view sv, std::uint8_t& out) noexcept {
  if (sv.size() != 2) {
    return false;
  }
  unsigned int val = 0;
  const auto res = std::from_chars(sv.data(), sv.data() + 2, val, 16);
  if (res.ec != std::errc{} || res.ptr != sv.data() + 2 || val > 255U) {
    return false;
  }
  out = static_cast<std::uint8_t>(val);
  return true;
}

inline bool parse_hex_rgb(std::string_view sv, RgbaColor& out) noexcept {
  sv = trim_ascii(sv);
  if (!sv.empty() && sv.front() == '#') {
    sv.remove_prefix(1);
  }
  if (sv.size() != 6 && sv.size() != 8) {
    return false;
  }
  RgbaColor color{};
  if (!parse_hex_byte(sv.substr(0, 2), color.r) || !parse_hex_byte(sv.substr(2, 2), color.g) ||
      !parse_hex_byte(sv.substr(4, 2), color.b)) {
    return false;
  }
  if (sv.size() == 8 && !parse_hex_byte(sv.substr(6, 2), color.a)) {
    return false;
  }
  out = color;
  return true;
}

inline std::string format_hex_rgb(const RgbaColor& c) {
  std::array<char, 16> buf{};
  std::snprintf(buf.data(), buf.size(), "#%02X%02X%02X", static_cast<unsigned>(c.r),
                static_cast<unsigned>(c.g), static_cast<unsigned>(c.b));
  return std::string(buf.data());
}

// ASS 颜色为 &HAABBGGRR 或 &HBBGGRR&，其中 AA 为反向不透明度（00=不透明，FF=全透明）。
inline bool parse_ass_color(std::string_view sv, RgbaColor& out) noexcept {
  sv = trim_ascii(sv);
  if (istarts_with_ascii(sv, "&h")) {
    sv.remove_prefix(2);
  }
  if (!sv.empty() && sv.back() == '&') {
    sv.remove_suffix(1);
  }
  if (sv.size() != 6 && sv.size() != 8) {
    return false;
  }
  std::uint8_t ass_alpha = 0;
  std::size_t off = 0;
  if (sv.size() == 8) {
    if (!parse_hex_byte(sv.substr(0, 2), ass_alpha)) {
      return false;
    }
    off = 2;
  }
  RgbaColor color{};
  if (!parse_hex_byte(sv.substr(off, 2), color.b) ||
      !parse_hex_byte(sv.substr(off + 2, 2), color.g) ||
      !parse_hex_byte(sv.substr(off + 4, 2), color.r)) {
    return false;
  }
  color.a = static_cast<std::uint8_t>(255U - ass_alpha);
  out = color;
  return true;
}

inline std::string format_ass_color(const RgbaColor& c) {
  const auto ass_alpha = static_cast<unsigned>(255U - c.a);
  std::array<char, 16> buf{};
  std::snprintf(buf.data(), buf.size(), "&H%02X%02X%02X%02X", ass_alpha,
                static_cast<unsigned>(c.b), static_cast<unsigned>(c.g),
                static_cast<unsigned>(c.r));
  return std::string(buf.data());
}

inline std::size_t utf8_codepoint_count(std::string_view s) noexcept {
  std::size_t count = 0;
  for (char ch : s) {
    if ((static_cast<unsigned char>(ch) & 0xC0U) != 0x80U) {
      ++count;
    }
  }
  return count;
}

inline void append_span(std::vector<SubtitleSpan>& spans, std::string_view text,
                        const SubtitleSpanStyle& style) {
  if (text.empty()) {
    return;
  }
  if (!spans.empty() && spans.back().style == style) {
    spans.back().text.append(text);
    return;
  }
  spans.push_back(SubtitleSpan{std::string(text), style});
}

inline core::Timestamp seconds_to_timestamp(double sec) noexcept {
  if (!std::isfinite(sec) || sec <= 0.0) {
    return core::Timestamp{0};
  }
  constexpr double kMaxSafeSec = 9.0e9;  // ~285 years, well within int64 ns
  const double clamped = std::min(sec, kMaxSafeSec);
  return core::Timestamp{static_cast<std::int64_t>(std::llround(clamped * 1.0e9))};
}

inline double timestamp_to_seconds(core::Timestamp ts) noexcept {
  return static_cast<double>(ts.count()) / 1.0e9;
}

}  // namespace yacut::text::detail
