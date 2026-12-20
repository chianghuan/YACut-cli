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

bool is_ascii_byte(char ch) noexcept {
  return static_cast<unsigned char>(ch) < 0x80U;
}

bool needs_space_between(std::string_view prev, std::string_view next) noexcept {
  if (prev.empty() || next.empty()) {
    return false;
  }
  if (detail::is_ascii_space(prev.back()) || detail::is_ascii_space(next.front())) {
    return false;
  }
  // 紧跟西文标点前不插空格；其余只要相邻字节均为 ASCII 则插空格。
  const char nf = next.front();
  if (nf == ',' || nf == '.' || nf == '!' || nf == '?' || nf == ';' || nf == ':' || nf == ')') {
    return false;
  }
  return is_ascii_byte(prev.back()) && is_ascii_byte(nf);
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

}  // namespace

SubtitleFormat detect_subtitle_format(std::string_view content,
                                      std::string_view filename_hint) noexcept {
  const std::string_view trimmed = trim_ascii(strip_utf8_bom(content));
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
      const bool add_space = needs_space_between(current.text, w.text);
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
      if (needs_space_between(current.text, w.text)) {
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
