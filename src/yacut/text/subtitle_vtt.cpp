// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/text/subtitle_codec.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "yacut/text/subtitle_codec_internal.hpp"

namespace yacut::text {
namespace {

using core::ErrorCode;
using detail::append_span;
using detail::decode_subtitle_utf8;
using detail::format_hms_timestamp;
using detail::iequals_ascii;
using detail::istarts_with_ascii;
using detail::kUtf8Bom;
using detail::kUtf8Nbsp;
using detail::needs_space_between;
using detail::parse_cue_time_range;
using detail::parse_double_sv;
using detail::parse_hms_timestamp;
using detail::parse_int64;
using detail::split_lines;
using detail::stable_sort_cues;
using detail::trim_ascii;
using detail::validate_cue_time_range;

void skip_block(const std::vector<std::string_view>& lines, std::size_t& idx) noexcept {
  while (idx < lines.size() && !trim_ascii(lines[idx]).empty()) {
    ++idx;
  }
}

std::string unescape_vtt_entities(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (std::size_t i = 0; i < s.size();) {
    if (s[i] == '&') {
      const std::string_view rem = s.substr(i);
      if (istarts_with_ascii(rem, "&amp;")) {
        out.push_back('&');
        i += 5;
        continue;
      }
      if (istarts_with_ascii(rem, "&lt;")) {
        out.push_back('<');
        i += 4;
        continue;
      }
      if (istarts_with_ascii(rem, "&gt;")) {
        out.push_back('>');
        i += 4;
        continue;
      }
      if (istarts_with_ascii(rem, "&nbsp;")) {
        out.append(kUtf8Nbsp);
        i += 6;
        continue;
      }
      if (istarts_with_ascii(rem, "&lrm;")) {
        out.append("\xE2\x80\x8E");
        i += 5;
        continue;
      }
      if (istarts_with_ascii(rem, "&rlm;")) {
        out.append("\xE2\x80\x8F");
        i += 5;
        continue;
      }
    }
    out.push_back(s[i++]);
  }
  return out;
}

std::string escape_vtt_text(std::string_view text) {
  std::string out;
  out.reserve(text.size() + 8);
  bool prev_newline = false;
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char ch = text[i];
    if (ch == '\r') {
      continue;
    }
    if (ch == '\n') {
      if (prev_newline) {
        out.append("&nbsp;\n");
      } else {
        out.push_back('\n');
      }
      prev_newline = true;
      continue;
    }
    prev_newline = false;
    if (ch == '&') {
      out.append("&amp;");
    } else if (ch == '<') {
      out.append("&lt;");
    } else if (ch == '>') {
      out.append("&gt;");
    } else {
      out.push_back(ch);
    }
  }
  return out;
}

void parse_vtt_settings(std::string_view settings, SubtitleCue& cue) {
  std::optional<std::uint8_t> horiz;
  std::optional<double> pos_x;
  std::optional<double> pos_y;

  std::size_t pos = 0;
  while (pos < settings.size()) {
    while (pos < settings.size() && detail::is_ascii_space(settings[pos])) {
      ++pos;
    }
    if (pos >= settings.size()) {
      break;
    }
    const std::size_t tok_end = settings.find_first_of(" \t", pos);
    const std::string_view tok =
        (tok_end == std::string_view::npos) ? settings.substr(pos)
                                            : settings.substr(pos, tok_end - pos);
    pos = (tok_end == std::string_view::npos) ? settings.size() : tok_end + 1;

    const std::size_t colon = tok.find(':');
    if (colon == std::string_view::npos) {
      continue;
    }
    const std::string_view key = tok.substr(0, colon);
    const std::string_view val = tok.substr(colon + 1);
    if (iequals_ascii(key, "align")) {
      if (iequals_ascii(val, "start") || iequals_ascii(val, "left")) {
        horiz = 0;
      } else if (iequals_ascii(val, "center") || iequals_ascii(val, "middle")) {
        horiz = 1;
      } else if (iequals_ascii(val, "end") || iequals_ascii(val, "right")) {
        horiz = 2;
      }
    } else if (iequals_ascii(key, "position") || iequals_ascii(key, "line")) {
      const bool is_pos = iequals_ascii(key, "position");
      const std::size_t comma = val.find(',');
      const std::string_view num_part =
          (comma == std::string_view::npos) ? val : val.substr(0, comma);
      const std::string_view align_part =
          (comma == std::string_view::npos) ? std::string_view{} : val.substr(comma + 1);
      if (!align_part.empty()) {
        (is_pos ? cue.vtt_position_align : cue.vtt_line_align) = std::string(align_part);
      }
      const std::size_t pct = num_part.find('%');
      double num = 0.0;
      std::int64_t line_int = 0;
      if (pct != std::string_view::npos && parse_double_sv(num_part.substr(0, pct), num)) {
        const double norm = std::clamp(num / 100.0, 0.0, 1.0);
        (is_pos ? pos_x : pos_y) = norm;
      } else if (!is_pos && parse_int64(num_part, line_int)) {
        cue.vtt_line_number = static_cast<std::int32_t>(line_int);
      }
    } else if (iequals_ascii(key, "size")) {
      const std::size_t pct = val.find('%');
      double num = 0.0;
      if (pct != std::string_view::npos && parse_double_sv(val.substr(0, pct), num)) {
        cue.vtt_size = std::clamp(num, 0.0, 100.0);
      }
    } else if (iequals_ascii(key, "vertical")) {
      if (iequals_ascii(val, "rl") || iequals_ascii(val, "lr")) {
        cue.vtt_vertical = std::string(val);
      }
    } else if (iequals_ascii(key, "region") && !val.empty()) {
      cue.vtt_region = std::string(val);
    }
  }

  if (pos_x.has_value() || pos_y.has_value()) {
    cue.position = SubtitlePosition{pos_x.value_or(0.5), pos_y.value_or(0.9), true};
  }
  if (horiz.has_value() || pos_y.has_value()) {
    std::uint8_t row_base = 1;
    if (pos_y.has_value()) {
      row_base = (*pos_y < 0.33) ? 7 : ((*pos_y < 0.67) ? 4 : 1);
    }
    cue.alignment = static_cast<std::uint8_t>(row_base + horiz.value_or(1));
  }
}

bool is_known_vtt_nonstyle_tag(std::string_view tag) noexcept {
  return iequals_ascii(tag, "/v") || iequals_ascii(tag, "c") || istarts_with_ascii(tag, "c.") ||
         iequals_ascii(tag, "/c") || istarts_with_ascii(tag, "lang ") ||
         istarts_with_ascii(tag, "lang.") || iequals_ascii(tag, "/lang") ||
         iequals_ascii(tag, "ruby") || iequals_ascii(tag, "/ruby") ||
         iequals_ascii(tag, "rt") || iequals_ascii(tag, "/rt");
}

void parse_vtt_payload(std::string_view raw, const SubtitleParseOptions& options,
                       SubtitleCue& cue) {
  SubtitleSpanStyle cur{};
  bool has_style = false;
  bool has_word_ts = false;
  core::Timestamp word_start = cue.start;
  std::string cur_word_text;

  auto append_text = [&](std::string_view chunk) {
    const std::string unescaped = unescape_vtt_entities(chunk);
    cue.text.append(unescaped);
    cur_word_text.append(unescaped);
    if (!options.strip_html_tags) {
      append_span(cue.spans, unescaped, cur);
    }
  };
  auto flush_word = [&](core::Timestamp word_end) {
    const std::string_view trimmed = trim_ascii(cur_word_text);
    if (!trimmed.empty()) {
      cue.words.push_back(SubtitleWord{std::string(trimmed), word_start,
                                       std::max(word_start, word_end), 1.0F, cue.speaker_id});
    }
    cur_word_text.clear();
  };

  std::size_t pos = 0;
  while (pos < raw.size()) {
    const std::size_t lt = raw.find('<', pos);
    if (lt == std::string_view::npos) {
      append_text(raw.substr(pos));
      break;
    }
    if (lt > pos) {
      append_text(raw.substr(pos, lt - pos));
    }
    const std::size_t gt = raw.find('>', lt + 1);
    if (gt == std::string_view::npos) {
      append_text(raw.substr(lt));
      break;
    }
    const std::string_view tag = trim_ascii(raw.substr(lt + 1, gt - lt - 1));
    core::Timestamp inline_ts{0};
    if (parse_hms_timestamp(tag, inline_ts)) {
      has_word_ts = true;
      flush_word(inline_ts);
      word_start = inline_ts;
    } else if (iequals_ascii(tag, "b") || iequals_ascii(tag, "/b")) {
      cur.bold = (tag.front() != '/');
      has_style = has_style || cur.bold;
    } else if (iequals_ascii(tag, "i") || iequals_ascii(tag, "/i")) {
      cur.italic = (tag.front() != '/');
      has_style = has_style || cur.italic;
    } else if (iequals_ascii(tag, "u") || iequals_ascii(tag, "/u")) {
      cur.underline = (tag.front() != '/');
      has_style = has_style || cur.underline;
    } else if (istarts_with_ascii(tag, "v ") || istarts_with_ascii(tag, "v.")) {
      const std::size_t sp = tag.find(' ');
      if (sp != std::string_view::npos && cue.speaker_id.empty()) {
        cue.speaker_id = unescape_vtt_entities(trim_ascii(tag.substr(sp + 1)));
      }
    } else if (!is_known_vtt_nonstyle_tag(tag)) {
      // 保留未知 <...> 字面文本，避免误删。
      append_text(raw.substr(lt, gt - lt + 1));
    }
    pos = gt + 1;
  }

  if (has_word_ts) {
    flush_word(cue.end);
  }
  if (!has_style) {
    cue.spans.clear();
  }
}

void write_vtt_settings(std::string& out, const SubtitleCue& cue) {
  if (!cue.vtt_vertical.empty()) {
    out.append(" vertical:" + cue.vtt_vertical);
  }
  if (!cue.vtt_region.empty()) {
    out.append(" region:" + cue.vtt_region);
  }
  if (cue.alignment.has_value()) {
    const auto col = static_cast<std::uint8_t>((*cue.alignment - 1) % 3);
    out.append(col == 0 ? " align:start" : (col == 1 ? " align:center" : " align:end"));
  }
  if (cue.vtt_size.has_value()) {
    const int sz = static_cast<int>(std::llround(std::clamp(*cue.vtt_size, 0.0, 100.0)));
    out.append(" size:" + std::to_string(sz) + "%");
  }
  if (cue.position.has_value() && cue.position->normalized) {
    const int px = static_cast<int>(std::llround(std::clamp(cue.position->x, 0.0, 1.0) * 100.0));
    out.append(" position:" + std::to_string(px) + "%");
    if (!cue.vtt_position_align.empty()) {
      out.append("," + cue.vtt_position_align);
    }
  }
  if (cue.vtt_line_number.has_value()) {
    out.append(" line:" + std::to_string(*cue.vtt_line_number));
    if (!cue.vtt_line_align.empty()) {
      out.append("," + cue.vtt_line_align);
    }
  } else if (cue.position.has_value() && cue.position->normalized) {
    const int py = static_cast<int>(std::llround(std::clamp(cue.position->y, 0.0, 1.0) * 100.0));
    out.append(" line:" + std::to_string(py) + "%");
    if (!cue.vtt_line_align.empty()) {
      out.append("," + cue.vtt_line_align);
    }
  }
}

void write_vtt_span(std::string& out, const SubtitleSpan& span) {
  if (span.style.bold) out.append("<b>");
  if (span.style.italic) out.append("<i>");
  if (span.style.underline) out.append("<u>");
  out.append(escape_vtt_text(span.text));
  if (span.style.underline) out.append("</u>");
  if (span.style.italic) out.append("</i>");
  if (span.style.bold) out.append("</b>");
}

}  // namespace

core::Expected<SubtitleParseResult> parse_vtt(std::string_view content,
                                              const SubtitleParseOptions& options) {
  SubtitleParseResult result{};
  result.document.source_format = SubtitleFormat::vtt;
  auto decoded = decode_subtitle_utf8(content, options.fault_tolerant, result.warnings);
  if (!decoded) {
    return decoded.error();
  }
  const auto lines = split_lines(decoded.value());

  std::size_t idx = 0;
  while (idx < lines.size() && trim_ascii(lines[idx]).empty()) {
    ++idx;
  }
  if (idx >= lines.size()) {
    return result;
  }

  const std::string_view header = trim_ascii(lines[idx]);
  if (istarts_with_ascii(header, "WEBVTT")) {
    if (const auto rest = trim_ascii(header.substr(6)); !rest.empty()) {
      result.document.title = std::string(rest);
    }
    skip_block(lines, idx);
  } else {
    if (!options.fault_tolerant) {
      return ErrorCode::decode_failed;
    }
    result.warnings.push_back("vtt: missing WEBVTT header");
  }

  while (idx < lines.size()) {
    while (idx < lines.size() && trim_ascii(lines[idx]).empty()) {
      ++idx;
    }
    if (idx >= lines.size()) {
      break;
    }
    const std::string_view first = trim_ascii(lines[idx]);
    if (istarts_with_ascii(first, "NOTE") || istarts_with_ascii(first, "STYLE") ||
        istarts_with_ascii(first, "REGION")) {
      skip_block(lines, idx);
      continue;
    }

    const std::size_t block_start = idx;
    std::string cue_id;
    core::Timestamp start{0};
    core::Timestamp end{0};
    std::string_view settings;
    if (!parse_cue_time_range(lines[idx], start, end, settings)) {
      if (idx + 1 < lines.size() && parse_cue_time_range(lines[idx + 1], start, end, settings)) {
        cue_id = std::string(first);
        ++idx;
      } else {
        if (!options.fault_tolerant) {
          return ErrorCode::decode_failed;
        }
        result.warnings.push_back("vtt: skipped malformed block at line " +
                                  std::to_string(block_start + 1));
        skip_block(lines, idx);
        continue;
      }
    }
    ++idx;

    std::string raw_text;
    while (idx < lines.size() && !trim_ascii(lines[idx]).empty()) {
      if (!raw_text.empty()) {
        raw_text.push_back('\n');
      }
      raw_text.append(lines[idx++]);
    }

    auto range_ok = validate_cue_time_range(start, end, "vtt", block_start + 1,
                                            options.fault_tolerant, result.warnings);
    if (!range_ok) {
      return range_ok.error();
    }
    if (!range_ok.value()) {
      continue;
    }

    SubtitleCue cue{};
    cue.id = std::move(cue_id);
    cue.start = start;
    cue.end = end;
    parse_vtt_settings(settings, cue);
    parse_vtt_payload(raw_text, options, cue);
    result.document.cues.push_back(std::move(cue));
  }
  stable_sort_cues(result.document.cues);
  return result;
}

core::Expected<std::string> serialize_vtt(const SubtitleDocument& doc,
                                          const SubtitleSerializeOptions& options) {
  std::string out;
  if (options.emit_bom) {
    out.append(kUtf8Bom);
  }
  out.append("WEBVTT");
  if (!doc.title.empty()) {
    out.append(" " + doc.title);
  }
  out.append("\n\n");

  for (std::size_t i = 0; i < doc.cues.size(); ++i) {
    const auto& cue = doc.cues[i];
    if (i > 0) {
      out.push_back('\n');
    }
    if (!cue.id.empty()) {
      out.append(cue.id + "\n");
    }
    out.append(format_hms_timestamp(cue.start, '.') + " --> " + format_hms_timestamp(cue.end, '.'));
    write_vtt_settings(out, cue);
    out.push_back('\n');

    const bool wrap_voice = options.emit_inline_tags && !cue.speaker_id.empty();
    if (wrap_voice) {
      out.append("<v " + escape_vtt_text(cue.speaker_id) + ">");
    }
    if (options.emit_word_timestamps && !cue.words.empty()) {
      for (std::size_t w = 0; w < cue.words.size(); ++w) {
        if (w > 0 && needs_space_between(cue.words[w - 1].text, cue.words[w].text)) {
          out.push_back(' ');
        }
        if (w > 0 || cue.words[w].start > cue.start) {
          out.append("<" + format_hms_timestamp(cue.words[w].start, '.') + ">");
        }
        out.append(escape_vtt_text(cue.words[w].text));
      }
    } else if (options.emit_inline_tags && !cue.spans.empty()) {
      for (const auto& span : cue.spans) {
        write_vtt_span(out, span);
      }
    } else {
      out.append(escape_vtt_text(cue.text));
    }
    if (wrap_voice) {
      out.append("</v>");
    }
    out.push_back('\n');
  }
  return out;
}

}  // namespace yacut::text
