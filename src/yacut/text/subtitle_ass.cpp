// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/text/subtitle_codec.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yacut/text/subtitle_codec_internal.hpp"

namespace yacut::text {
namespace {

using core::ErrorCode;
using namespace detail;

enum class AssSection : std::uint8_t { none = 0, script_info, styles, events };
using ColMap = std::unordered_map<std::string, std::size_t>;

std::vector<std::string_view> split_csv_fields(std::string_view line, std::size_t max_fields) {
  std::vector<std::string_view> fields;
  std::size_t pos = 0;
  while (pos <= line.size()) {
    if (max_fields > 0 && fields.size() + 1 == max_fields) {
      fields.push_back(line.substr(pos));
      break;
    }
    const std::size_t comma = line.find(',', pos);
    if (comma == std::string_view::npos) {
      fields.push_back(line.substr(pos));
      break;
    }
    fields.push_back(line.substr(pos, comma - pos));
    pos = comma + 1;
  }
  return fields;
}

ColMap parse_format_header(std::string_view spec) {
  ColMap cols;
  const auto fields = split_csv_fields(spec, 0);
  for (std::size_t i = 0; i < fields.size(); ++i) {
    cols.emplace(to_lower_ascii(trim_ascii(fields[i])), i);
  }
  return cols;
}

std::string_view col_field(const std::vector<std::string_view>& fields, const ColMap& cols,
                           const char* name) {
  const auto it = cols.find(name);
  return (it == cols.end() || it->second >= fields.size()) ? std::string_view{}
                                                           : trim_ascii(fields[it->second]);
}

bool parse_ass_bool(std::string_view sv) noexcept {
  std::int64_t val = 0;
  return parse_int64(sv, val) && val != 0;
}

SubtitleStyle parse_ass_style(std::string_view spec, const ColMap& cols) {
  SubtitleStyle s{};
  const auto f = split_csv_fields(spec, 0);
  const auto g = [&](const char* k) { return col_field(f, cols, k); };

  if (const auto v = g("name"); !v.empty()) s.name = std::string(v);
  if (const auto v = g("fontname"); !v.empty()) s.font_family = std::string(v);
  parse_double_sv(g("fontsize"), s.font_size);
  parse_ass_color(g("primarycolour"), s.primary_color);
  parse_ass_color(g("secondarycolour"), s.secondary_color);
  parse_ass_color(g("outlinecolour"), s.outline_color);
  parse_ass_color(g("backcolour"), s.back_color);
  s.bold = parse_ass_bool(g("bold"));
  s.italic = parse_ass_bool(g("italic"));
  s.underline = parse_ass_bool(g("underline"));
  s.strikeout = parse_ass_bool(g("strikeout"));
  parse_double_sv(g("outline"), s.outline_width);
  parse_double_sv(g("shadow"), s.shadow_depth);
  std::int64_t tmp = 0;
  if (parse_int64(g("alignment"), tmp) && tmp >= 1 && tmp <= 9) {
    s.alignment = static_cast<std::uint8_t>(tmp);
  }
  if (parse_int64(g("marginl"), tmp)) s.margin_l = static_cast<std::int32_t>(tmp);
  if (parse_int64(g("marginr"), tmp)) s.margin_r = static_cast<std::int32_t>(tmp);
  if (parse_int64(g("marginv"), tmp)) s.margin_v = static_cast<std::int32_t>(tmp);
  return s;
}

void parse_ass_overrides(std::string_view block, SubtitleCue& cue, SubtitleSpanStyle& st,
                         bool& has_style, std::int64_t& pending_k_cs) {
  std::size_t pos = 0;
  while (pos < block.size()) {
    const std::size_t bs = block.find('\\', pos);
    if (bs == std::string_view::npos) break;
    const std::size_t next_bs = block.find('\\', bs + 1);
    const std::string_view tag =
        (next_bs == std::string_view::npos) ? block.substr(bs + 1)
                                            : block.substr(bs + 1, next_bs - bs - 1);
    pos = (next_bs == std::string_view::npos) ? block.size() : next_bs;

    std::int64_t num = 0;
    if (istarts_with_ascii(tag, "an") && parse_int64(tag.substr(2), num) && num >= 1 && num <= 9) {
      cue.alignment = static_cast<std::uint8_t>(num);
    } else if (istarts_with_ascii(tag, "pos(")) {
      const std::size_t close = tag.find(')', 4);
      const std::size_t comma = tag.find(',', 4);
      double x = 0.0;
      double y = 0.0;
      if (close != std::string_view::npos && comma != std::string_view::npos && comma < close &&
          parse_double_sv(tag.substr(4, comma - 4), x) &&
          parse_double_sv(tag.substr(comma + 1, close - comma - 1), y)) {
        cue.position = SubtitlePosition{x, y, false};
      }
    } else if (!tag.empty() && (tag[0] == 'k' || tag[0] == 'K')) {
      const std::size_t off =
          (istarts_with_ascii(tag, "kf") || istarts_with_ascii(tag, "ko")) ? 2 : 1;
      if (parse_int64(tag.substr(off), num) && num >= 0) {
        pending_k_cs = num;
      }
    } else if (tag.size() >= 2 && (tag[1] == '0' || tag[1] == '1') &&
               (tag[0] == 'b' || tag[0] == 'i' || tag[0] == 'u' || tag[0] == 's')) {
      const bool on = (tag[1] == '1');
      if (tag[0] == 'b') st.bold = on;
      else if (tag[0] == 'i') st.italic = on;
      else if (tag[0] == 'u') st.underline = on;
      else st.strikeout = on;
      has_style = true;
    } else if (istarts_with_ascii(tag, "1c") || (!tag.empty() && tag[0] == 'c')) {
      RgbaColor color{};
      if (parse_ass_color(istarts_with_ascii(tag, "1c") ? tag.substr(2) : tag.substr(1), color)) {
        st.color = color;
        has_style = true;
      }
    }
  }
}

void parse_ass_text(std::string_view raw, bool populate_spans, SubtitleCue& cue) {
  SubtitleSpanStyle cur{};
  bool has_style = false;
  core::Timestamp k_cursor = cue.start;
  std::int64_t active_k_cs = -1;
  std::string k_buf;

  auto flush_karaoke = [&]() {
    if (active_k_cs < 0) return;
    const auto dur = std::chrono::milliseconds{active_k_cs * 10};
    if (const auto trimmed = trim_ascii(k_buf); !trimmed.empty()) {
      cue.words.push_back(SubtitleWord{std::string(trimmed), k_cursor, k_cursor + dur, 1.0F,
                                       cue.speaker_id});
    }
    k_cursor += dur;
    k_buf.clear();
    active_k_cs = -1;
  };
  auto emit = [&](std::string_view ch) {
    cue.text.append(ch);
    k_buf.append(ch);
    if (populate_spans) append_span(cue.spans, ch, cur);
  };

  for (std::size_t pos = 0; pos < raw.size();) {
    if (raw[pos] == '{') {
      if (const std::size_t close = raw.find('}', pos + 1); close != std::string_view::npos) {
        std::int64_t next_k = -1;
        parse_ass_overrides(raw.substr(pos + 1, close - pos - 1), cue, cur, has_style, next_k);
        if (next_k >= 0) {
          flush_karaoke();
          active_k_cs = next_k;
        }
        pos = close + 1;
        continue;
      }
    }
    if (raw[pos] == '\\' && pos + 1 < raw.size() &&
        (raw[pos + 1] == 'N' || raw[pos + 1] == 'n' || raw[pos + 1] == 'h')) {
      emit(raw[pos + 1] == 'h' ? " " : "\n");
      pos += 2;
      continue;
    }
    emit(std::string_view(&raw[pos++], 1));
  }
  flush_karaoke();
  if (!has_style) cue.spans.clear();
}

std::string escape_ass_text(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (char ch : text) {
    if (ch == '\n') out.append("\\N");
    else if (ch != '\r') out.push_back(ch);
  }
  return out;
}

}  // namespace

core::Expected<SubtitleParseResult> parse_ass(std::string_view content,
                                              const SubtitleParseOptions& options) {
  SubtitleParseResult result{};
  result.document.source_format = SubtitleFormat::ass;
  const auto lines = split_lines(strip_utf8_bom(content));

  AssSection section = AssSection::none;
  ColMap style_cols;
  ColMap event_cols;

  for (std::size_t i = 0; i < lines.size(); ++i) {
    const std::string_view line = trim_ascii(lines[i]);
    if (line.empty() || line.front() == ';') continue;
    if (line.front() == '[' && line.back() == ']') {
      const std::string_view sec = line.substr(1, line.size() - 2);
      if (iequals_ascii(sec, "Script Info")) section = AssSection::script_info;
      else if (iequals_ascii(sec, "V4+ Styles") || iequals_ascii(sec, "V4 Styles"))
        section = AssSection::styles;
      else if (iequals_ascii(sec, "Events")) section = AssSection::events;
      else section = AssSection::none;
      continue;
    }
    const std::size_t colon = line.find(':');
    if (colon == std::string_view::npos) continue;
    const std::string_view key = trim_ascii(line.substr(0, colon));
    const std::string_view val = trim_ascii(line.substr(colon + 1));

    if (section == AssSection::script_info) {
      std::int64_t v = 0;
      if (iequals_ascii(key, "Title")) result.document.title = std::string(val);
      else if (iequals_ascii(key, "PlayResX") && parse_int64(val, v) && v > 0)
        result.document.play_res_x = static_cast<std::int32_t>(v);
      else if (iequals_ascii(key, "PlayResY") && parse_int64(val, v) && v > 0)
        result.document.play_res_y = static_cast<std::int32_t>(v);
    } else if (section == AssSection::styles) {
      if (iequals_ascii(key, "Format")) style_cols = parse_format_header(val);
      else if (iequals_ascii(key, "Style") && !style_cols.empty())
        result.document.styles.push_back(parse_ass_style(val, style_cols));
    } else if (section == AssSection::events) {
      if (iequals_ascii(key, "Format")) {
        event_cols = parse_format_header(val);
      } else if (iequals_ascii(key, "Dialogue") && !event_cols.empty()) {
        const auto fields = split_csv_fields(val, event_cols.size());
        core::Timestamp start{0};
        core::Timestamp end{0};
        if (!parse_hms_timestamp(col_field(fields, event_cols, "start"), start) ||
            !parse_hms_timestamp(col_field(fields, event_cols, "end"), end)) {
          if (!options.fault_tolerant) return ErrorCode::decode_failed;
          result.warnings.push_back("ass: malformed dialogue timestamp at line " +
                                    std::to_string(i + 1));
          continue;
        }
        SubtitleCue cue{};
        cue.start = start;
        cue.end = std::max(start, end);
        std::int64_t layer = 0;
        if (parse_int64(col_field(fields, event_cols, "layer"), layer)) {
          cue.layer = static_cast<std::int32_t>(layer);
        }
        cue.style_name = std::string(col_field(fields, event_cols, "style"));
        cue.speaker_id = std::string(col_field(fields, event_cols, "name"));
        const auto tit = event_cols.find("text");
        parse_ass_text(
            (tit != event_cols.end() && tit->second < fields.size()) ? fields[tit->second] : "",
            !options.strip_html_tags, cue);
        result.document.cues.push_back(std::move(cue));
      }
    }
  }
  return result;
}

core::Expected<std::string> serialize_ass(const SubtitleDocument& doc,
                                          const SubtitleSerializeOptions& options) {
  std::string out;
  if (options.emit_bom) out.append(kUtf8Bom);
  out.append("[Script Info]\nScriptType: v4.00+\n");
  if (!doc.title.empty()) out.append("Title: " + doc.title + "\n");
  out.append("PlayResX: " + std::to_string(doc.play_res_x) + "\nPlayResY: " +
             std::to_string(doc.play_res_y) + "\n\n[V4+ Styles]\n");
  out.append("Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, "
             "BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, "
             "BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\n");

  const std::vector<SubtitleStyle> fallback = {SubtitleStyle{}};
  for (const auto& s : (doc.styles.empty() ? fallback : doc.styles)) {
    const auto r = [](double v) { return std::to_string(static_cast<int>(std::llround(v))); };
    out.append("Style: " + (s.name.empty() ? "Default" : s.name) + "," +
               (s.font_family.empty() ? "Sans" : s.font_family) + "," + r(s.font_size) + "," +
               format_ass_color(s.primary_color) + "," + format_ass_color(s.secondary_color) + "," +
               format_ass_color(s.outline_color) + "," + format_ass_color(s.back_color) +
               (s.bold ? ",-1" : ",0") + (s.italic ? ",-1" : ",0") + (s.underline ? ",-1" : ",0") +
               (s.strikeout ? ",-1" : ",0") + ",100,100,0,0,1," + r(s.outline_width) + "," +
               r(s.shadow_depth) + "," + std::to_string(static_cast<unsigned>(s.alignment)) + "," +
               std::to_string(s.margin_l) + "," + std::to_string(s.margin_r) + "," +
               std::to_string(s.margin_v) + ",1\n");
  }

  out.append("\n[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, "
             "Effect, Text\n");
  for (const auto& cue : doc.cues) {
    out.append("Dialogue: " + std::to_string(cue.layer) + "," +
               format_hms_timestamp(cue.start, '.', true) + "," +
               format_hms_timestamp(cue.end, '.', true) + "," +
               (cue.style_name.empty() ? std::string("Default") : cue.style_name) + "," +
               cue.speaker_id + ",0,0,0,,");
    if (cue.alignment.has_value() || cue.position.has_value()) {
      out.push_back('{');
      if (cue.alignment.has_value()) out.append("\\an" + std::to_string(static_cast<unsigned>(*cue.alignment)));
      if (cue.position.has_value()) {
        const double px = cue.position->normalized ? cue.position->x * doc.play_res_x : cue.position->x;
        const double py = cue.position->normalized ? cue.position->y * doc.play_res_y : cue.position->y;
        out.append("\\pos(" + std::to_string(static_cast<int>(std::llround(px))) + "," +
                   std::to_string(static_cast<int>(std::llround(py))) + ")");
      }
      out.push_back('}');
    }
    if (options.emit_word_timestamps && !cue.words.empty()) {
      for (std::size_t w = 0; w < cue.words.size(); ++w) {
        const auto ms = std::max<std::int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(
                                                      cue.words[w].end - cue.words[w].start)
                                                      .count());
        out.append("{\\k" + std::to_string((ms + 5) / 10) + "}" + (w > 0 ? " " : "") +
                   escape_ass_text(cue.words[w].text));
      }
    } else {
      out.append(escape_ass_text(cue.text));
    }
    out.push_back('\n');
  }
  return out;
}

}  // namespace yacut::text
