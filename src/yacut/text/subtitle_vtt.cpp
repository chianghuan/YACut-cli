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
using detail::format_hms_timestamp;
using detail::iequals_ascii;
using detail::istarts_with_ascii;
using detail::kUtf8Bom;
using detail::parse_cue_time_range;
using detail::parse_double_sv;
using detail::parse_hms_timestamp;
using detail::split_lines;
using detail::strip_utf8_bom;
using detail::trim_ascii;

void skip_block(const std::vector<std::string_view>& lines, std::size_t& idx) noexcept {
  while (idx < lines.size() && !trim_ascii(lines[idx]).empty()) {
    ++idx;
  }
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
      const std::size_t pct = val.find('%');
      double num = 0.0;
      if (pct != std::string_view::npos && parse_double_sv(val.substr(0, pct), num)) {
        const double norm = std::clamp(num / 100.0, 0.0, 1.0);
        (iequals_ascii(key, "position") ? pos_x : pos_y) = norm;
      }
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

void parse_vtt_payload(std::string_view raw, const SubtitleParseOptions& options,
                       SubtitleCue& cue) {
  SubtitleSpanStyle cur{};
  bool has_style = false;
  bool has_word_ts = false;
  core::Timestamp word_start = cue.start;
  std::string cur_word_text;

  auto append_text = [&](std::string_view chunk) {
    cue.text.append(chunk);
    cur_word_text.append(chunk);
    if (!options.strip_html_tags) {
      append_span(cue.spans, chunk, cur);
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
        cue.speaker_id = std::string(trim_ascii(tag.substr(sp + 1)));
      }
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
  if (cue.alignment.has_value()) {
    const auto col = static_cast<std::uint8_t>((*cue.alignment - 1) % 3);
    out.append(col == 0 ? " align:start" : (col == 1 ? " align:center" : " align:end"));
  }
  if (cue.position.has_value() && cue.position->normalized) {
    const int px = static_cast<int>(std::llround(std::clamp(cue.position->x, 0.0, 1.0) * 100.0));
    const int py = static_cast<int>(std::llround(std::clamp(cue.position->y, 0.0, 1.0) * 100.0));
    out.append(" position:" + std::to_string(px) + "% line:" + std::to_string(py) + "%");
  }
}

}  // namespace

core::Expected<SubtitleParseResult> parse_vtt(std::string_view content,
                                              const SubtitleParseOptions& options) {
  SubtitleParseResult result{};
  result.document.source_format = SubtitleFormat::vtt;
  const auto lines = split_lines(strip_utf8_bom(content));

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

    SubtitleCue cue{};
    cue.id = std::move(cue_id);
    cue.start = start;
    cue.end = std::max(start, end);
    parse_vtt_settings(settings, cue);
    parse_vtt_payload(raw_text, options, cue);
    result.document.cues.push_back(std::move(cue));
  }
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

    if (options.emit_word_timestamps && !cue.words.empty()) {
      for (std::size_t w = 0; w < cue.words.size(); ++w) {
        if (w > 0) {
          out.push_back(' ');
        }
        if (w > 0 || cue.words[w].start > cue.start) {
          out.append("<" + format_hms_timestamp(cue.words[w].start, '.') + ">");
        }
        out.append(cue.words[w].text);
      }
    } else if (options.emit_inline_tags && !cue.speaker_id.empty()) {
      out.append("<v " + cue.speaker_id + ">" + cue.text + "</v>");
    } else {
      out.append(cue.text);
    }
    out.push_back('\n');
  }
  return out;
}

}  // namespace yacut::text
