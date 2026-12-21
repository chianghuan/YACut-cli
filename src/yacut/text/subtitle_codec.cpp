// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/text/subtitle_codec.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "yacut/text/subtitle_codec_internal.hpp"

namespace yacut::text {
namespace {

using core::ErrorCode;
using detail::iequals_ascii;
using detail::istarts_with_ascii;
using detail::strip_utf8_bom;
using detail::trim_ascii;
using detail::utf8_codepoint_count;

SubtitleFormat detect_from_filename(std::string_view filename) noexcept {
  const std::size_t dot = filename.rfind('.');
  if (dot == std::string_view::npos) {
    return SubtitleFormat::unknown;
  }
  const std::string_view ext = filename.substr(dot + 1);
  if (iequals_ascii(ext, "srt")) {
    return SubtitleFormat::srt;
  }
  if (iequals_ascii(ext, "vtt") || iequals_ascii(ext, "webvtt")) {
    return SubtitleFormat::vtt;
  }
  if (iequals_ascii(ext, "ass") || iequals_ascii(ext, "ssa")) {
    return SubtitleFormat::ass;
  }
  if (iequals_ascii(ext, "json")) {
    return SubtitleFormat::asr_json;
  }
  return SubtitleFormat::unknown;
}

bool ends_with_sentence_punct(std::string_view s) noexcept {
  s = trim_ascii(s);
  if (s.empty()) {
    return false;
  }
  const char last = s.back();
  if (last == '.' || last == '!' || last == '?') {
    return true;
  }
  // UTF-8 中文句末标点：。 (E3 80 82)、！ (EF BC 81)、？ (EF BC 9F)
  if (s.size() >= 3) {
    const std::string_view tail = s.substr(s.size() - 3);
    if (tail == "\xE3\x80\x82" || tail == "\xEF\xBC\x81" || tail == "\xEF\xBC\x9F") {
      return true;
    }
  }
  return false;
}

void append_utf8_codepoint(std::string& out, char32_t cp) {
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

core::Expected<std::string> transcode_utf16_to_utf8(std::string_view payload, bool big_endian,
                                                    bool fault_tolerant,
                                                    std::vector<std::string>& warnings) {
  std::string out;
  out.reserve(payload.size());
  bool warned = false;
  auto handle_invalid = [&]() -> core::Status {
    if (!fault_tolerant) {
      return ErrorCode::invalid_argument;
    }
    if (!warned) {
      warnings.push_back("subtitle: replaced invalid UTF-16 sequence with U+FFFD");
      warned = true;
    }
    out.append(detail::kUtf8Replacement);
    return {};
  };

  const auto read_u16 = [&](std::size_t off) noexcept -> std::uint16_t {
    const auto b0 = static_cast<std::uint8_t>(payload[off]);
    const auto b1 = static_cast<std::uint8_t>(payload[off + 1]);
    return big_endian ? static_cast<std::uint16_t>((b0 << 8U) | b1)
                      : static_cast<std::uint16_t>((b1 << 8U) | b0);
  };

  std::size_t i = 0;
  while (i + 1 < payload.size()) {
    const std::uint16_t u1 = read_u16(i);
    i += 2;
    if (u1 >= 0xD800U && u1 <= 0xDBFFU) {
      if (i + 1 < payload.size()) {
        const std::uint16_t u2 = read_u16(i);
        if (u2 >= 0xDC00U && u2 <= 0xDFFFU) {
          i += 2;
          const char32_t cp =
              0x10000U + ((static_cast<char32_t>(u1 - 0xD800U) << 10U) | (u2 - 0xDC00U));
          append_utf8_codepoint(out, cp);
          continue;
        }
      }
      if (const core::Status st = handle_invalid(); !st.ok()) {
        return st.error();
      }
    } else if (u1 >= 0xDC00U && u1 <= 0xDFFFU) {
      if (const core::Status st = handle_invalid(); !st.ok()) {
        return st.error();
      }
    } else {
      append_utf8_codepoint(out, static_cast<char32_t>(u1));
    }
  }
  if (i < payload.size()) {
    if (const core::Status st = handle_invalid(); !st.ok()) {
      return st.error();
    }
  }
  return out;
}

bool decode_first_utf8_cp(std::string_view s, char32_t& out) noexcept {
  if (s.empty()) return false;
  const auto b0 = static_cast<std::uint8_t>(s[0]);
  if (b0 < 0x80U) {
    out = b0;
    return true;
  }
  if ((b0 & 0xE0U) == 0xC0U && s.size() >= 2) {
    out = ((static_cast<char32_t>(b0 & 0x1FU) << 6U) |
           (static_cast<char32_t>(static_cast<std::uint8_t>(s[1])) & 0x3FU));
    return true;
  }
  if ((b0 & 0xF0U) == 0xE0U && s.size() >= 3) {
    out = ((static_cast<char32_t>(b0 & 0x0FU) << 12U) |
           ((static_cast<char32_t>(static_cast<std::uint8_t>(s[1])) & 0x3FU) << 6U) |
           (static_cast<char32_t>(static_cast<std::uint8_t>(s[2])) & 0x3FU));
    return true;
  }
  if ((b0 & 0xF8U) == 0xF0U && s.size() >= 4) {
    out = ((static_cast<char32_t>(b0 & 0x07U) << 18U) |
           ((static_cast<char32_t>(static_cast<std::uint8_t>(s[1])) & 0x3FU) << 12U) |
           ((static_cast<char32_t>(static_cast<std::uint8_t>(s[2])) & 0x3FU) << 6U) |
           (static_cast<char32_t>(static_cast<std::uint8_t>(s[3])) & 0x3FU));
    return true;
  }
  return false;
}

bool decode_last_utf8_cp(std::string_view s, char32_t& out) noexcept {
  if (s.empty()) return false;
  std::size_t idx = s.size() - 1;
  while (idx > 0 && (static_cast<std::uint8_t>(s[idx]) & 0xC0U) == 0x80U) {
    --idx;
  }
  return decode_first_utf8_cp(s.substr(idx), out);
}

bool is_space_cp(char32_t cp) noexcept {
  return cp == ' ' || cp == '\t' || cp == '\r' || cp == '\n' || cp == '\f' || cp == '\v' ||
         cp == 0x00A0U || cp == 0x3000U;
}

bool is_no_space_script(char32_t cp) noexcept {
  return (cp >= 0x3000U && cp <= 0x30FFU) ||   // CJK punct, Hiragana, Katakana
         (cp >= 0x3100U && cp <= 0x319FU) ||   // Bopomofo, Hangul compat
         (cp >= 0x31F0U && cp <= 0x31FFU) ||   // Katakana ext
         (cp >= 0x3400U && cp <= 0x4DBFU) ||   // CJK Ext A
         (cp >= 0x4E00U && cp <= 0x9FFFU) ||   // CJK Unified
         (cp >= 0x1100U && cp <= 0x11FFU) ||   // Hangul Jamo
         (cp >= 0xAC00U && cp <= 0xD7AFU) ||   // Hangul Syllables
         (cp >= 0xF900U && cp <= 0xFAFFU) ||   // CJK Compat Ideographs
         (cp >= 0xFF00U && cp <= 0xFFEFU) ||   // Halfwidth/Fullwidth
         (cp >= 0x20000U && cp <= 0x2FA1FU) || // CJK Ext B..F
         (cp >= 0x0E00U && cp <= 0x0EFFU) ||   // Thai, Lao
         (cp >= 0x1000U && cp <= 0x109FU) ||   // Myanmar
         (cp >= 0x1780U && cp <= 0x17FFU);     // Khmer
}

bool is_spaced_word_cp(char32_t cp) noexcept {
  if ((cp >= '0' && cp <= '9') || (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z')) {
    return true;
  }
  return (cp >= 0x00C0U && cp <= 0x024FU && cp != 0x00D7U && cp != 0x00F7U) ||  // Latin-1/Ext A-B
         (cp >= 0x0300U && cp <= 0x036FU) ||  // Combining diacritics (decomposed Latin)
         (cp >= 0x0370U && cp <= 0x052FU) ||  // Greek, Cyrillic
         (cp >= 0x0590U && cp <= 0x06FFU) ||  // Hebrew, Arabic
         (cp >= 0x0750U && cp <= 0x077FU) ||  // Arabic Supplement
         (cp >= 0x08A0U && cp <= 0x08FFU) ||  // Arabic Extended-A
         (cp >= 0x1E00U && cp <= 0x1EFFU);    // Latin Extended Additional
}

bool is_closing_punct(char32_t cp) noexcept {
  return cp == ',' || cp == '.' || cp == '!' || cp == '?' || cp == ';' || cp == ':' || cp == ')' ||
         cp == ']' || cp == '}' || cp == '\'' || cp == '"';
}

bool is_opening_punct(char32_t cp) noexcept {
  return cp == '(' || cp == '[' || cp == '{';
}

}  // namespace

namespace detail {

core::Expected<std::string> decode_subtitle_utf8(std::string_view raw, bool fault_tolerant,
                                                 std::vector<std::string>& warnings) {
  if (raw.size() >= 2) {
    const auto b0 = static_cast<std::uint8_t>(raw[0]);
    const auto b1 = static_cast<std::uint8_t>(raw[1]);
    if (b0 == 0xFFU && b1 == 0xFEU) {
      return transcode_utf16_to_utf8(raw.substr(2), /*big_endian=*/false, fault_tolerant, warnings);
    }
    if (b0 == 0xFEU && b1 == 0xFFU) {
      return transcode_utf16_to_utf8(raw.substr(2), /*big_endian=*/true, fault_tolerant, warnings);
    }
  }

  const std::string_view src = strip_utf8_bom(raw);
  std::string out;
  out.reserve(src.size());
  bool warned = false;
  auto emit_invalid = [&]() -> core::Status {
    if (!fault_tolerant) {
      return ErrorCode::invalid_argument;
    }
    if (!warned) {
      warnings.push_back("subtitle: replaced invalid UTF-8 sequence with U+FFFD");
      warned = true;
    }
    out.append(kUtf8Replacement);
    return {};
  };

  std::size_t i = 0;
  while (i < src.size()) {
    const auto b0 = static_cast<std::uint8_t>(src[i]);
    if (b0 < 0x80U) {
      out.push_back(static_cast<char>(b0));
      ++i;
      continue;
    }
    std::size_t expected = 0;
    std::uint8_t min_b1 = 0x80U;
    std::uint8_t max_b1 = 0xBFU;
    if (b0 >= 0xC2U && b0 <= 0xDFU) {
      expected = 2;
    } else if (b0 == 0xE0U) {
      expected = 3;
      min_b1 = 0xA0U;
    } else if ((b0 >= 0xE1U && b0 <= 0xECU) || b0 == 0xEEU || b0 == 0xEFU) {
      expected = 3;
    } else if (b0 == 0xEDU) {
      expected = 3;
      max_b1 = 0x9FU;  // 拒绝 UTF-8 编码的代理项 U+D800..U+DFFF
    } else if (b0 == 0xF0U) {
      expected = 4;
      min_b1 = 0x90U;
    } else if (b0 >= 0xF1U && b0 <= 0xF3U) {
      expected = 4;
    } else if (b0 == 0xF4U) {
      expected = 4;
      max_b1 = 0x8FU;  // 拒绝 > U+10FFFF
    } else {
      if (const core::Status st = emit_invalid(); !st.ok()) return st.error();
      ++i;
      continue;
    }

    // WHATWG maximal-subpart：检查后续合法续字节数。
    std::size_t valid_len = 1;
    while (valid_len < expected && i + valid_len < src.size()) {
      const auto bx = static_cast<std::uint8_t>(src[i + valid_len]);
      const std::uint8_t lo = (valid_len == 1) ? min_b1 : 0x80U;
      const std::uint8_t hi = (valid_len == 1) ? max_b1 : 0xBFU;
      if (bx < lo || bx > hi) {
        break;
      }
      ++valid_len;
    }
    if (valid_len == expected) {
      out.append(src.substr(i, expected));
      i += expected;
    } else {
      if (const core::Status st = emit_invalid(); !st.ok()) return st.error();
      i += valid_len;
    }
  }
  return out;
}

core::Expected<bool> validate_cue_time_range(core::Timestamp start, core::Timestamp end,
                                             std::string_view format_tag, std::size_t line_or_idx,
                                             bool fault_tolerant,
                                             std::vector<std::string>& warnings) {
  if (end < start) {
    if (!fault_tolerant) {
      return ErrorCode::invalid_argument;
    }
    warnings.push_back(std::string(format_tag) + ": cue end precedes start at " +
                       std::to_string(line_or_idx));
    return false;
  }
  if (end == start) {
    warnings.push_back(std::string(format_tag) + ": zero_duration_cue at " +
                       std::to_string(line_or_idx));
    return false;
  }
  return true;
}

bool needs_space_between(std::string_view prev, std::string_view next) noexcept {
  char32_t cp_prev = 0;
  char32_t cp_next = 0;
  if (!decode_last_utf8_cp(prev, cp_prev) || !decode_first_utf8_cp(next, cp_next)) {
    return false;
  }
  if (is_space_cp(cp_prev) || is_space_cp(cp_next)) {
    return false;
  }
  if (is_closing_punct(cp_next) || is_opening_punct(cp_prev)) {
    return false;
  }
  if (is_no_space_script(cp_prev) || is_no_space_script(cp_next)) {
    return false;
  }
  if (is_spaced_word_cp(cp_next) &&
      (is_spaced_word_cp(cp_prev) || is_closing_punct(cp_prev))) {
    return true;
  }
  return false;
}

void stable_sort_cues(std::vector<SubtitleCue>& cues) {
  std::stable_sort(cues.begin(), cues.end(), [](const SubtitleCue& a, const SubtitleCue& b) {
    if (a.start != b.start) return a.start < b.start;
    return a.end < b.end;
  });
}

}  // namespace detail

SubtitleFormat detect_subtitle_format(std::string_view content,
                                      std::string_view filename_hint) noexcept {
  std::string decoded_storage;
  std::string_view inspect = content;
  if (content.size() >= 2) {
    const auto b0 = static_cast<std::uint8_t>(content[0]);
    const auto b1 = static_cast<std::uint8_t>(content[1]);
    if ((b0 == 0xFFU && b1 == 0xFEU) || (b0 == 0xFEU && b1 == 0xFFU)) {
      std::vector<std::string> ignored_warnings;
      const std::size_t sample_len = std::min<std::size_t>(content.size(), 4096U) & ~std::size_t{1U};
      if (auto dec = detail::decode_subtitle_utf8(content.substr(0, sample_len), true,
                                                  ignored_warnings);
          dec.has_value()) {
        decoded_storage = std::move(dec.value());
        inspect = decoded_storage;
      }
    }
  }
  const std::string_view trimmed = trim_ascii(strip_utf8_bom(inspect));
  if (!trimmed.empty()) {
    if (istarts_with_ascii(trimmed, "WEBVTT")) {
      return SubtitleFormat::vtt;
    }
    if (istarts_with_ascii(trimmed, "[Script Info]") ||
        trimmed.find("[V4+ Styles]") != std::string_view::npos ||
        trimmed.find("[Events]") != std::string_view::npos) {
      return SubtitleFormat::ass;
    }
    if (trimmed.front() == '{' || trimmed.front() == '[') {
      return SubtitleFormat::asr_json;
    }
    const std::size_t arrow = trimmed.find("-->");
    if (arrow != std::string_view::npos) {
      const std::string_view before = trimmed.substr(0, arrow);
      if (before.find(',') != std::string_view::npos) {
        return SubtitleFormat::srt;
      }
      if (before.find('.') != std::string_view::npos) {
        return SubtitleFormat::vtt;
      }
      return SubtitleFormat::srt;
    }
  }
  return detect_from_filename(filename_hint);
}

std::string_view subtitle_format_name(SubtitleFormat format) noexcept {
  switch (format) {
    case SubtitleFormat::srt:
      return "srt";
    case SubtitleFormat::vtt:
      return "vtt";
    case SubtitleFormat::ass:
      return "ass";
    case SubtitleFormat::asr_json:
      return "asr_json";
    case SubtitleFormat::unknown:
      return "unknown";
  }
  return "unknown";
}

core::Expected<SubtitleParseResult> parse_subtitle(std::string_view content, SubtitleFormat format,
                                                   const SubtitleParseOptions& options,
                                                   std::string_view filename_hint) {
  const SubtitleFormat resolved =
      (format == SubtitleFormat::unknown) ? detect_subtitle_format(content, filename_hint) : format;
  switch (resolved) {
    case SubtitleFormat::srt:
      return parse_srt(content, options);
    case SubtitleFormat::vtt:
      return parse_vtt(content, options);
    case SubtitleFormat::ass:
      return parse_ass(content, options);
    case SubtitleFormat::asr_json:
      return parse_asr_json(content, options);
    case SubtitleFormat::unknown:
      return ErrorCode::unsupported_format;
  }
  return ErrorCode::unsupported_format;
}

core::Expected<std::string> serialize_subtitle(const SubtitleDocument& doc, SubtitleFormat format,
                                               const SubtitleSerializeOptions& options) {
  switch (format) {
    case SubtitleFormat::srt:
      return serialize_srt(doc, options);
    case SubtitleFormat::vtt:
      return serialize_vtt(doc, options);
    case SubtitleFormat::ass:
      return serialize_ass(doc, options);
    case SubtitleFormat::asr_json:
      return serialize_asr_json(doc, options);
    case SubtitleFormat::unknown:
      return ErrorCode::unsupported_format;
  }
  return ErrorCode::unsupported_format;
}

std::vector<SubtitleCue> wrap_words_to_cues(const std::vector<SubtitleWord>& words,
                                            const WordWrapOptions& options) {
  std::vector<SubtitleCue> cues;
  if (words.empty()) {
    return cues;
  }

  SubtitleCue current{};
  std::size_t cur_chars = 0;
  bool has_current = false;

  auto flush = [&]() {
    if (!has_current) {
      return;
    }
    current.end = std::max(current.start, current.end);
    cues.push_back(std::move(current));
    current = SubtitleCue{};
    cur_chars = 0;
    has_current = false;
  };

  for (const auto& w : words) {
    if (w.text.empty()) {
      continue;
    }
    const std::size_t word_chars = utf8_codepoint_count(w.text);
    if (has_current) {
      const bool speaker_changed = options.break_on_speaker_change && !w.speaker_id.empty() &&
                                   !current.speaker_id.empty() &&
                                   w.speaker_id != current.speaker_id;
      const bool gap_exceeded =
          (options.max_word_gap.count() > 0) && (w.start - current.end > options.max_word_gap);
      const bool dur_exceeded = (options.max_cue_duration.count() > 0) &&
                                (w.end - current.start > options.max_cue_duration);
      const bool add_space = detail::needs_space_between(current.text, w.text);
      const bool chars_exceeded = (options.max_chars_per_cue > 0) &&
                                  (cur_chars + (add_space ? 1U : 0U) + word_chars >
                                   options.max_chars_per_cue);
      const bool prev_sentence_end =
          options.break_on_sentence_end && ends_with_sentence_punct(current.text);
      if (speaker_changed || gap_exceeded || dur_exceeded || chars_exceeded || prev_sentence_end) {
        flush();
      }
    }

    if (!has_current) {
      current.start = w.start;
      current.end = std::max(w.start, w.end);
      current.speaker_id = w.speaker_id;
      current.text = w.text;
      cur_chars = word_chars;
      has_current = true;
    } else {
      if (detail::needs_space_between(current.text, w.text)) {
        current.text.push_back(' ');
        ++cur_chars;
      }
      current.text.append(w.text);
      cur_chars += word_chars;
      current.end = std::max(current.end, w.end);
      if (current.speaker_id.empty()) {
        current.speaker_id = w.speaker_id;
      }
    }
    current.words.push_back(w);
  }
  flush();
  return cues;
}

}  // namespace yacut::text
