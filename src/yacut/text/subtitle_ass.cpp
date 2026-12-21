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

const SubtitleStyle* find_ass_style(const std::vector<SubtitleStyle>& styles,
                                    std::string_view name) noexcept {
  for (const auto& s : styles) {
    if (iequals_ascii(s.name, name)) {
      return &s;
    }
  }
  return nullptr;
}

SubtitleSpanStyle span_style_from_base(const SubtitleStyle* base) {
  SubtitleSpanStyle st{};
  if (base == nullptr) {
    return st;
  }
  st.bold = base->bold;
  st.italic = base->italic;
  st.underline = base->underline;
  st.strikeout = base->strikeout;
  st.color = base->primary_color;
  if (!base->font_family.empty()) {
    st.font_family = base->font_family;
  }
  st.font_size = base->font_size;
  return st;
}

void parse_ass_overrides(std::string_view block, const std::vector<SubtitleStyle>& styles,
                         const SubtitleSpanStyle& base_span, SubtitleCue& cue,
                         SubtitleSpanStyle& st, bool& has_style, std::int64_t& pending_k_cs) {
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
    double dval = 0.0;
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
    } else if (!tag.empty() && (tag[0] == 'r' || tag[0] == 'R')) {
      const std::string_view target = trim_ascii(tag.substr(1));
      if (target.empty()) {
        st = base_span;
      } else if (const SubtitleStyle* found = find_ass_style(styles, target); found != nullptr) {
        st = span_style_from_base(found);
      } else {
        st = base_span;
      }
      has_style = true;
    } else if (istarts_with_ascii(tag, "fn")) {
      const std::string_view fname = trim_ascii(tag.substr(2));
      if (fname.empty()) {
        st.font_family = base_span.font_family;
      } else {
        st.font_family = std::string(fname);
      }
      has_style = true;
    } else if (istarts_with_ascii(tag, "fs")) {
      const std::string_view fsz = trim_ascii(tag.substr(2));
      if (fsz.empty()) {
        st.font_size = base_span.font_size;
        has_style = true;
      } else if (parse_double_sv(fsz, dval) && dval > 0.0) {
        st.font_size = dval;
        has_style = true;
      }
    } else if (tag.size() >= 2 && (tag[0] == 'b' || tag[0] == 'B') &&
               parse_int64(tag.substr(1), num) && num >= 0) {
      st.bold = (num == 1 || num >= 600);
      has_style = true;
    } else if (tag.size() >= 2 && (tag[1] == '0' || tag[1] == '1') &&
               (tag[0] == 'i' || tag[0] == 'u' || tag[0] == 's')) {
      const bool on = (tag[1] == '1');
      if (tag[0] == 'i') st.italic = on;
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

void parse_ass_text(std::string_view raw, bool populate_spans,
                    const std::vector<SubtitleStyle>& styles, std::int32_t wrap_style,
                    SubtitleCue& cue) {
  const SubtitleStyle* base = find_ass_style(
      styles, cue.style_name.empty() ? std::string_view("Default") : std::string_view(cue.style_name));
  const SubtitleSpanStyle base_span = span_style_from_base(base);
  SubtitleSpanStyle cur = base_span;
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
    if (raw[pos] == '\\' && pos + 1 < raw.size()) {
      const char next = raw[pos + 1];
      if (next == 'N') {
        emit("\n");
        pos += 2;
        continue;
      }
      if (next == 'n') {
        emit(wrap_style == 2 ? "\n" : " ");
        pos += 2;
        continue;
      }
      if (next == 'h') {
        emit(kUtf8Nbsp);
        pos += 2;
        continue;
      }
      if (next == '{' || next == '}' || next == '\\') {
        emit(std::string_view(&raw[pos + 1], 1));
        pos += 2;
        continue;
      }
    }
    if (raw[pos] == '{') {
      if (const std::size_t close = raw.find('}', pos + 1); close != std::string_view::npos) {
        std::int64_t next_k = -1;
        parse_ass_overrides(raw.substr(pos + 1, close - pos - 1), styles, base_span, cue, cur,
                            has_style, next_k);
        if (next_k >= 0) {
          flush_karaoke();
          active_k_cs = next_k;
        }
        pos = close + 1;
        continue;
      }
    }
    emit(std::string_view(&raw[pos++], 1));
  }
  flush_karaoke();
  if (!has_style) cue.spans.clear();
}

std::string escape_ass_text(std::string_view text) {
  std::string out;
  out.reserve(text.size() + 8);
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char ch = text[i];
    if (ch == '\r') {
      continue;
    }
    if (ch == '\n') {
      out.append("\\N");
    } else if (ch == '{' || ch == '}' || ch == '\\') {
      out.push_back('\\');
      out.push_back(ch);
    } else if (i + 1 < text.size() && static_cast<std::uint8_t>(ch) == 0xC2U &&
               static_cast<std::uint8_t>(text[i + 1]) == 0xA0U) {
      out.append("\\h");
      ++i;
    } else {
      out.push_back(ch);
    }
  }
  return out;
}

std::string format_ass_rgb_override(const RgbaColor& c) {
  std::array<char, 16> buf{};
  std::snprintf(buf.data(), buf.size(), "&H%02X%02X%02X&", static_cast<unsigned>(c.b),
                static_cast<unsigned>(c.g), static_cast<unsigned>(c.r));
  return std::string(buf.data());
}

void write_ass_spans(std::string& out, const SubtitleCue& cue, const SubtitleStyle* base) {
  SubtitleSpanStyle prev = span_style_from_base(base);
  for (const auto& span : cue.spans) {
    std::string tags;
    if (span.style.bold != prev.bold) tags.append(span.style.bold ? "\\b1" : "\\b0");
    if (span.style.italic != prev.italic) tags.append(span.style.italic ? "\\i1" : "\\i0");
    if (span.style.underline != prev.underline) tags.append(span.style.underline ? "\\u1" : "\\u0");
    if (span.style.strikeout != prev.strikeout) tags.append(span.style.strikeout ? "\\s1" : "\\s0");
    if (span.style.font_family != prev.font_family && span.style.font_family.has_value()) {
      tags.append("\\fn" + *span.style.font_family);
    }
    if (span.style.font_size != prev.font_size && span.style.font_size.has_value() &&
        *span.style.font_size > 0.0) {
      tags.append("\\fs" + std::to_string(static_cast<int>(std::llround(*span.style.font_size))));
    }
    if (span.style.color != prev.color && span.style.color.has_value()) {
      tags.append("\\1c" + format_ass_rgb_override(*span.style.color));
    }
    if (!tags.empty()) {
      out.push_back('{');
      out.append(tags);
      out.push_back('}');
    }
    out.append(escape_ass_text(span.text));
    prev = span.style;
  }
}

}  // namespace

core::Expected<SubtitleParseResult> parse_ass(std::string_view content,
                                              const SubtitleParseOptions& options) {
  SubtitleParseResult result{};
  result.document.source_format = SubtitleFormat::ass;
  // ASS 规范缺省 PlayResX/PlayResY 为 384x288。
  result.document.play_res_x = 384;
  result.document.play_res_y = 288;
  auto decoded = decode_subtitle_utf8(content, options.fault_tolerant, result.warnings);
  if (!decoded) {
    return decoded.error();
  }
  const auto lines = split_lines(decoded.value());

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
      else if (iequals_ascii(key, "ScaledBorderAndShadow"))
        result.document.scaled_border_and_shadow =
            iequals_ascii(val, "yes") || iequals_ascii(val, "true") || val == "1";
      else if (iequals_ascii(key, "WrapStyle") && parse_int64(val, v) && v >= 0 && v <= 3)
        result.document.wrap_style = static_cast<std::int32_t>(v);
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
        auto range_ok = validate_cue_time_range(start, end, "ass", i + 1, options.fault_tolerant,
                                                result.warnings);
        if (!range_ok) return range_ok.error();
        if (!range_ok.value()) continue;

        SubtitleCue cue{};
        cue.start = start;
        cue.end = end;
        std::int64_t layer = 0;
        if (parse_int64(col_field(fields, event_cols, "layer"), layer)) {
          cue.layer = static_cast<std::int32_t>(layer);
        }
        cue.style_name = std::string(col_field(fields, event_cols, "style"));
        cue.speaker_id = std::string(col_field(fields, event_cols, "name"));
        const auto tit = event_cols.find("text");
        parse_ass_text(
            (tit != event_cols.end() && tit->second < fields.size()) ? fields[tit->second] : "",
            !options.strip_html_tags, result.document.styles, result.document.wrap_style, cue);
        result.document.cues.push_back(std::move(cue));
      }
    }
  }
  stable_sort_cues(result.document.cues);
  return result;
}

core::Expected<std::string> serialize_ass(const SubtitleDocument& doc,
                                          const SubtitleSerializeOptions& options) {
  std::string out;
  if (options.emit_bom) out.append(kUtf8Bom);
  out.append("[Script Info]\nScriptType: v4.00+\n");
  if (!doc.title.empty()) out.append("Title: " + doc.title + "\n");
  out.append("WrapStyle: " + std::to_string(std::clamp(doc.wrap_style, 0, 3)) + "\n");
  out.append("ScaledBorderAndShadow: " +
             std::string(doc.scaled_border_and_shadow ? "yes" : "no") + "\n");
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
        const bool need_sp =
            (w > 0) && needs_space_between(cue.words[w - 1].text, cue.words[w].text);
        out.append("{\\k" + std::to_string((ms + 5) / 10) + "}" + (need_sp ? " " : "") +
                   escape_ass_text(cue.words[w].text));
      }
    } else if (options.emit_inline_tags && !cue.spans.empty()) {
      const SubtitleStyle* base = find_ass_style(
          doc.styles,
          cue.style_name.empty() ? std::string_view("Default") : std::string_view(cue.style_name));
      write_ass_spans(out, cue, base);
    } else {
      out.append(escape_ass_text(cue.text));
    }
    out.push_back('\n');
  }
  return out;
}

}  // namespace yacut::text
