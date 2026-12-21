// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/text/subtitle_codec.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "yacut/text/subtitle_codec_internal.hpp"

namespace yacut::text {
namespace {

using core::ErrorCode;
using detail::append_span;
using detail::format_hex_rgb;
using detail::format_hms_timestamp;
using detail::iequals_ascii;
using detail::istarts_with_ascii;
using detail::kUtf8Bom;
using detail::parse_cue_time_range;
using detail::parse_hex_rgb;
using detail::split_lines;
using detail::trim_ascii;

bool parse_font_color_attr(std::string_view tag_body, RgbaColor& color) noexcept {
  // 支持 color="#RRGGBB" / color='#RRGGBB' / color=#RRGGBB
  for (std::size_t i = 0; i + 6 <= tag_body.size(); ++i) {
    if (!istarts_with_ascii(tag_body.substr(i), "color")) {
      continue;
    }
    std::size_t pos = i + 5;
    while (pos < tag_body.size() && detail::is_ascii_space(tag_body[pos])) {
      ++pos;
    }
    if (pos >= tag_body.size() || tag_body[pos] != '=') {
      continue;
    }
    ++pos;
    while (pos < tag_body.size() && detail::is_ascii_space(tag_body[pos])) {
      ++pos;
    }
    if (pos >= tag_body.size()) {
      return false;
    }
    char quote = '\0';
    if (tag_body[pos] == '"' || tag_body[pos] == '\'') {
      quote = tag_body[pos++];
    }
    const std::size_t val_start = pos;
    while (pos < tag_body.size() &&
           (quote != '\0' ? tag_body[pos] != quote : !detail::is_ascii_space(tag_body[pos]))) {
      ++pos;
    }
    return parse_hex_rgb(tag_body.substr(val_start, pos - val_start), color);
  }
  return false;
}

void parse_srt_inline_tags(std::string_view raw, bool populate_spans, std::string& plain_out,
                           std::vector<SubtitleSpan>& spans_out) {
  SubtitleSpanStyle cur{};
  std::vector<std::optional<RgbaColor>> color_stack;
  bool has_style = false;
  std::size_t pos = 0;

  while (pos < raw.size()) {
    const std::size_t lt = raw.find('<', pos);
    if (lt == std::string_view::npos) {
      const std::string_view chunk = raw.substr(pos);
      plain_out.append(chunk);
      if (populate_spans) {
        append_span(spans_out, chunk, cur);
      }
      break;
    }
    if (lt > pos) {
      const std::string_view chunk = raw.substr(pos, lt - pos);
      plain_out.append(chunk);
      if (populate_spans) {
        append_span(spans_out, chunk, cur);
      }
    }
    const std::size_t gt = raw.find('>', lt + 1);
    if (gt == std::string_view::npos) {
      const std::string_view rest = raw.substr(lt);
      plain_out.append(rest);
      if (populate_spans) {
        append_span(spans_out, rest, cur);
      }
      break;
    }

    const std::string_view tag = trim_ascii(raw.substr(lt + 1, gt - lt - 1));
    if (iequals_ascii(tag, "b")) {
      cur.bold = true;
      has_style = true;
    } else if (iequals_ascii(tag, "/b")) {
      cur.bold = false;
    } else if (iequals_ascii(tag, "i")) {
      cur.italic = true;
      has_style = true;
    } else if (iequals_ascii(tag, "/i")) {
      cur.italic = false;
    } else if (iequals_ascii(tag, "u")) {
      cur.underline = true;
      has_style = true;
    } else if (iequals_ascii(tag, "/u")) {
      cur.underline = false;
    } else if (iequals_ascii(tag, "s")) {
      cur.strikeout = true;
      has_style = true;
    } else if (iequals_ascii(tag, "/s")) {
      cur.strikeout = false;
    } else if (istarts_with_ascii(tag, "font")) {
      color_stack.push_back(cur.color);
      RgbaColor color{};
      if (parse_font_color_attr(tag.substr(4), color)) {
        cur.color = color;
        has_style = true;
      }
    } else if (iequals_ascii(tag, "/font")) {
      if (!color_stack.empty()) {
        cur.color = color_stack.back();
        color_stack.pop_back();
      } else {
        cur.color.reset();
      }
    } else {
      // 非识别标签保留为原文本，避免误删 "<3" 等内容。
      const std::string_view literal = raw.substr(lt, gt - lt + 1);
      plain_out.append(literal);
      if (populate_spans) {
        append_span(spans_out, literal, cur);
      }
    }
    pos = gt + 1;
  }

  if (!has_style) {
    spans_out.clear();
  }
}

void write_srt_span(std::string& out, const SubtitleSpan& span) {
  if (span.style.color.has_value()) {
    out.append("<font color=\"");
    out.append(format_hex_rgb(*span.style.color));
    out.append("\">");
  }
  if (span.style.bold) {
    out.append("<b>");
  }
  if (span.style.italic) {
    out.append("<i>");
  }
  if (span.style.underline) {
    out.append("<u>");
  }
  if (span.style.strikeout) {
    out.append("<s>");
  }
  out.append(span.text);
  if (span.style.strikeout) {
    out.append("</s>");
  }
  if (span.style.underline) {
    out.append("</u>");
  }
  if (span.style.italic) {
    out.append("</i>");
  }
  if (span.style.bold) {
    out.append("</b>");
  }
  if (span.style.color.has_value()) {
    out.append("</font>");
  }
}

}  // namespace

core::Expected<SubtitleParseResult> parse_srt(std::string_view content,
                                              const SubtitleParseOptions& options) {
  SubtitleParseResult result{};
  result.document.source_format = SubtitleFormat::srt;
  auto decoded = detail::decode_subtitle_utf8(content, options.fault_tolerant, result.warnings);
  if (!decoded) {
    return decoded.error();
  }
  const auto lines = split_lines(decoded.value());

  std::size_t idx = 0;
  while (idx < lines.size()) {
    while (idx < lines.size() && trim_ascii(lines[idx]).empty()) {
      ++idx;
    }
    if (idx >= lines.size()) {
      break;
    }

    const std::size_t block_start = idx;
    std::string cue_id;
    core::Timestamp start{0};
    core::Timestamp end{0};
    std::string_view trailing;

    if (!parse_cue_time_range(lines[idx], start, end, trailing)) {
      if (idx + 1 < lines.size() && parse_cue_time_range(lines[idx + 1], start, end, trailing)) {
        cue_id = std::string(trim_ascii(lines[idx]));
        ++idx;
      } else {
        if (!options.fault_tolerant) {
          return ErrorCode::decode_failed;
        }
        result.warnings.push_back("srt: skipped malformed block at line " +
                                  std::to_string(block_start + 1));
        while (idx < lines.size() && !trim_ascii(lines[idx]).empty()) {
          ++idx;
        }
        continue;
      }
    }
    ++idx;

    std::string raw_text;
    while (idx < lines.size() && !trim_ascii(lines[idx]).empty()) {
      if (!raw_text.empty()) {
        raw_text.push_back('\n');
      }
      raw_text.append(lines[idx]);
      ++idx;
    }

    auto range_ok = detail::validate_cue_time_range(start, end, "srt", block_start + 1,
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
    parse_srt_inline_tags(raw_text, !options.strip_html_tags, cue.text, cue.spans);
    result.document.cues.push_back(std::move(cue));
  }

  detail::stable_sort_cues(result.document.cues);
  return result;
}

core::Expected<std::string> serialize_srt(const SubtitleDocument& doc,
                                          const SubtitleSerializeOptions& options) {
  std::string out;
  if (options.emit_bom) {
    out.append(kUtf8Bom);
  }
  for (std::size_t i = 0; i < doc.cues.size(); ++i) {
    const auto& cue = doc.cues[i];
    if (i > 0) {
      out.push_back('\n');
    }
    out.append(std::to_string(i + 1));
    out.push_back('\n');
    out.append(format_hms_timestamp(cue.start, ','));
    out.append(" --> ");
    out.append(format_hms_timestamp(cue.end, ','));
    out.push_back('\n');
    if (options.emit_inline_tags && !cue.spans.empty()) {
      for (const auto& span : cue.spans) {
        write_srt_span(out, span);
      }
    } else {
      out.append(cue.text);
    }
    out.push_back('\n');
  }
  return out;
}

}  // namespace yacut::text
