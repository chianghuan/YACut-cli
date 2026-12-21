// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/text/text_layout.hpp"
#include "yacut/text/text_layout_internal.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

extern "C" {
#include <SheenBidi/SheenBidi.h>
#include <linebreak.h>
}

#include "yacut/text/utf_utils.hpp"

namespace yacut::text {
namespace {

CachedTextLayout layout_once(const std::u32string& cps, const TextLayoutStyle& style,
                             const std::vector<TextSpanOverride>& spans,
                             const FontRegistrySnapshot& fonts, float shrink_factor) {
  CachedTextLayout out;
  out.codepoints = cps;
  out.shrink_factor = shrink_factor;
  if (cps.empty()) return out;

  const std::size_t n = cps.size();
  std::vector<detail::GraphemeSpan> g_spans;
  std::vector<std::uint32_t> cp_to_grapheme;
  std::vector<char> line_breaks;
  detail::segment_graphemes_and_words(cps, style.language, g_spans, cp_to_grapheme, line_breaks);

  auto char_styles = detail::build_char_styles(n, style, spans, shrink_factor);
  std::vector<FontFaceHandle> cp_faces(n);
  for (const auto& gs : g_spans) {
    const auto& first_cs = char_styles[gs.start];
    FontResolveRequest req{first_cs.font_asset_id, style.font_asset_id, first_cs.font_family,
                           first_cs.font_weight, first_cs.italic};
    auto resolved = fonts.resolve_grapheme(
        std::u32string_view(cps.data() + gs.start, gs.end - gs.start), req);
    if (resolved.missing_glyph) out.missing_glyph = true;
    for (std::uint32_t c = gs.start; c < gs.end; ++c) {
      char_styles[c] = first_cs;
      cp_faces[c] = resolved.face;
    }
  }

  const SBLevel req_level = style.direction == TextDirectionMode::ltr
                                ? static_cast<SBLevel>(0)
                                : (style.direction == TextDirectionMode::rtl
                                       ? static_cast<SBLevel>(1)
                                       : SBLevelDefaultLTR);

  struct LineSlice {
    std::uint32_t start = 0;
    std::uint32_t end = 0;
    bool empty = false;
  };
  std::vector<LineSlice> line_slices;

  std::uint32_t para_start = 0;
  bool first_para = true;
  while (para_start <= n) {
    std::uint32_t para_end = para_start;
    while (para_end < n && cps[para_end] != U'\n') ++para_end;

    if (para_start == para_end) {
      line_slices.push_back(LineSlice{para_start, para_end, true});
    } else if (style.wrap_mode == TextWrapMode::no_wrap || style.max_width_px <= 0.0F) {
      line_slices.push_back(LineSlice{para_start, para_end, false});
    } else {
      std::uint32_t cur = para_start;
      while (cur < para_end) {
        std::uint32_t last_fit_break = cur;
        std::uint32_t last_any_fit = cur;
        float accum_w = 0.0F;
        for (std::uint32_t gi = cp_to_grapheme[cur]; gi < g_spans.size(); ++gi) {
          const auto& gs = g_spans[gi];
          if (gs.start >= para_end) break;
          const std::uint32_t seg_end = std::min(gs.end, para_end);
          std::vector<ShapedGlyph> probe;
          float a = 0.0F, d = 0.0F;
          detail::shape_visual_run(cps, gs.start, seg_end, false, char_styles, cp_faces,
                                   cp_to_grapheme, style, style.letter_spacing, probe, a, d);
          float seg_w = 0.0F;
          for (const auto& g : probe) seg_w += g.advance_x;
          if (accum_w + seg_w > style.max_width_px && last_any_fit > cur) break;
          accum_w += seg_w;
          last_any_fit = seg_end;
          const char lb = line_breaks[seg_end - 1];
          if (lb == LINEBREAK_ALLOWBREAK || lb == LINEBREAK_MUSTBREAK || seg_end == para_end) {
            last_fit_break = seg_end;
          }
        }
        const std::uint32_t next =
            (last_fit_break > cur)
                ? last_fit_break
                : (last_any_fit > cur ? last_any_fit : g_spans[cp_to_grapheme[cur]].end);
        line_slices.push_back(LineSlice{cur, std::min(next, para_end), false});
        cur = std::min(next, para_end);
      }
    }
    if (para_end >= n) break;
    para_start = para_end + 1;
  }

  if (style.max_lines > 0 && line_slices.size() > style.max_lines) {
    out.overflow_clipped = true;
    line_slices.resize(style.max_lines);
  }

  out.graphemes.resize(g_spans.size());
  for (std::size_t i = 0; i < g_spans.size(); ++i) {
    out.graphemes[i].cp_start = g_spans[i].start;
    out.graphemes[i].cp_end = g_spans[i].end;
    out.graphemes[i].word_index = g_spans[i].word_index;
    out.graphemes[i].is_whitespace = g_spans[i].is_whitespace;
  }

  float pen_y = 0.0F;
  float max_line_w = 0.0F;

  for (std::uint32_t li = 0; li < line_slices.size(); ++li) {
    const auto& sl = line_slices[li];
    LayoutLine line;
    line.line_index = li;
    line.cp_start = sl.start;
    line.cp_end = sl.end;
    line.is_empty = sl.empty;
    line.glyph_begin = static_cast<std::uint32_t>(out.glyphs.size());

    float ascent = style.font_size * shrink_factor * 0.8F;
    float descent = style.font_size * shrink_factor * 0.2F;

    if (!sl.empty) {
      ascent = 0.0F;
      descent = 0.0F;
      SBCodepointSequence seq{SBStringEncodingUTF32, const_cast<char32_t*>(cps.data() + sl.start),
                              sl.end - sl.start};
      SBAlgorithmRef algo = SBAlgorithmCreate(&seq);
      SBParagraphRef para =
          algo ? SBAlgorithmCreateParagraph(algo, 0, seq.stringLength, req_level) : nullptr;
      if (para != nullptr) {
        if (first_para) {
          out.base_is_rtl = (SBParagraphGetBaseLevel(para) & 1U) != 0U;
          first_para = false;
        }
        SBLineRef sb_line = SBParagraphCreateLine(para, 0, SBParagraphGetLength(para));
        if (sb_line != nullptr) {
          const SBUInteger rcount = SBLineGetRunCount(sb_line);
          const SBRun* runs = SBLineGetRunsPtr(sb_line);
          for (SBUInteger ri = 0; ri < rcount; ++ri) {
            const bool rtl = (runs[ri].level & 1U) != 0U;
            const std::uint32_t r_start = sl.start + static_cast<std::uint32_t>(runs[ri].offset);
            const std::uint32_t r_end = r_start + static_cast<std::uint32_t>(runs[ri].length);
            detail::shape_visual_run(cps, r_start, r_end, rtl, char_styles, cp_faces,
                                     cp_to_grapheme, style, style.letter_spacing, out.glyphs,
                                     ascent, descent);
          }
          SBLineRelease(sb_line);
        }
        SBParagraphRelease(para);
      }
      if (algo != nullptr) SBAlgorithmRelease(algo);

      if (out.glyphs.size() > line.glyph_begin && std::fabs(style.letter_spacing) > 1e-6F) {
        out.glyphs.back().advance_x = std::max(0.0F, out.glyphs.back().advance_x - style.letter_spacing);
      }
    }

    line.glyph_end = static_cast<std::uint32_t>(out.glyphs.size());
    line.ascent = ascent;
    line.descent = descent;
    line.height = (ascent + descent) * std::max(0.5F, style.line_height);
    line.y = pen_y;
    line.baseline_y = pen_y + std::max(0.0F, line.height - (ascent + descent)) * 0.5F + ascent;

    const float cap_pad_x =
        std::clamp(style.background_padding_x > 0.0F ? style.background_padding_x * 0.30F
                                                     : style.font_size * 0.18F,
                   4.0F, std::max(4.0F, style.font_size * 0.22F));

    float cursor_x = 0.0F;
    bool prev_has_bg = false;
    RgbaColor prev_bg{};
    bool prev_is_ws = true;
    for (std::uint32_t gi = line.glyph_begin; gi < line.glyph_end; ++gi) {
      auto& g = out.glyphs[gi];
      const bool has_bg = (g.background_color.a > 0);
      const bool is_ws =
          (g.grapheme_index < out.graphemes.size() && out.graphemes[g.grapheme_index].is_whitespace);
      if (prev_has_bg && (!has_bg || !(g.background_color == prev_bg))) {
        if (!is_ws) cursor_x += cap_pad_x + 2.0F;
      }
      if (has_bg && (!prev_has_bg || !(g.background_color == prev_bg))) {
        if (gi > line.glyph_begin && !prev_is_ws) cursor_x += cap_pad_x + 2.0F;
      }
      g.line_index = li;
      g.x += cursor_x;
      g.y += line.baseline_y;
      cursor_x += g.advance_x;
      prev_has_bg = has_bg;
      prev_bg = g.background_color;
      prev_is_ws = is_ws;
    }
    line.width = cursor_x;
    max_line_w = std::max(max_line_w, line.width);
    pen_y += line.height;
    out.lines.push_back(line);
  }

  out.width = max_line_w;
  out.height = pen_y;
  if (style.max_height_px > 0.0F && out.height > style.max_height_px) out.overflow_clipped = true;

  // 对齐基准取实际内容最大行宽 max_line_w（与 out.width 一致），避免 max_width_px > max_line_w 时
  // 把紧凑包围盒内的文字整体右推导致左右 inner padding 不对称甚至右侧裁切；整块在画布/安全区内的定位
  // 由外层 native_size 锚点或字幕九宫格锚点负责。
  const float align_width = max_line_w;
  const float cap_pad_x =
      std::clamp(style.background_padding_x > 0.0F ? style.background_padding_x * 0.30F
                                                   : style.font_size * 0.18F,
                 4.0F, std::max(4.0F, style.font_size * 0.22F));
  for (auto& line : out.lines) {
    float dx = 0.0F;
    if (style.align == TextAlignMode::center) dx = (align_width - line.width) * 0.5F;
    else if (style.align == TextAlignMode::right) dx = align_width - line.width;
    line.x = dx;

    std::optional<TextBackgroundCapsule> open_cap;
    float open_cap_max_fs = 0.0F;
    auto flush_cap = [&]() {
      if (!open_cap) return;
      const float fs = std::max(1.0F, open_cap_max_fs);
      const float pad_y = std::clamp(fs * 0.16F, 2.0F, 8.0F);
      const float top = std::max(line.y, line.baseline_y - 0.76F * fs - pad_y);
      const float bot = std::min(line.y + line.height, line.baseline_y + 0.24F * fs + pad_y);
      open_cap->x -= cap_pad_x;
      open_cap->width += 2.0F * cap_pad_x;
      open_cap->y = top;
      open_cap->height = std::max(1.0F, bot - top);
      out.span_capsules.push_back(*open_cap);
      open_cap.reset();
      open_cap_max_fs = 0.0F;
    };

    for (std::uint32_t gi = line.glyph_begin; gi < line.glyph_end; ++gi) {
      auto& g = out.glyphs[gi];
      g.x += dx;
      const float gx0 = g.x;
      const float gx1 = g.x + g.advance_x;

      auto& gu = out.graphemes[g.grapheme_index];
      gu.line_index = line.line_index;
      gu.is_rtl = g.is_rtl;
      if (gu.glyph_end == 0) {
        gu.glyph_begin = gi;
        gu.glyph_end = gi + 1;
        gu.x = gx0;
        gu.y = line.y;
        gu.width = g.advance_x;
        gu.height = line.height;
      } else {
        gu.glyph_begin = std::min(gu.glyph_begin, gi);
        gu.glyph_end = std::max(gu.glyph_end, gi + 1);
        const float nx0 = std::min(gu.x, gx0);
        const float nx1 = std::max(gu.x + gu.width, gx1);
        gu.x = nx0;
        gu.width = nx1 - nx0;
      }
      gu.pivot_x = gu.x + gu.width * 0.5F;
      gu.pivot_y = line.baseline_y - line.ascent * 0.5F;

      if (g.background_color.a > 0) {
        if (open_cap && open_cap->color == g.background_color &&
            std::fabs((open_cap->x + open_cap->width) - gx0) < 0.5F) {
          open_cap->width = gx1 - open_cap->x;
          open_cap_max_fs = std::max(open_cap_max_fs, g.font_size);
        } else {
          flush_cap();
          open_cap = TextBackgroundCapsule{line.line_index, gx0, line.y, g.advance_x, line.height,
                                           g.background_color};
          open_cap_max_fs = g.font_size;
        }
      } else {
        flush_cap();
      }
    }
    flush_cap();
  }
  return out;
}

}  // namespace

CachedTextLayout layout_text(std::string_view utf8_text, const TextLayoutStyle& style,
                             const std::vector<TextSpanOverride>& spans,
                             const FontRegistrySnapshot& fonts) {
  auto decoded = normalize_and_decode_utf32(utf8_text, UtfDecodeMode::replace_invalid);
  const std::u32string& cps = decoded.value().codepoints;
  if (cps.empty()) return CachedTextLayout{};

  CachedTextLayout best = layout_once(cps, style, spans, fonts, 1.0F);
  const bool has_box =
      style.max_width_px > 0.0F || style.max_height_px > 0.0F || style.max_lines > 0U;
  if (style.overflow != TextOverflowMode::shrink_to_fit || !has_box) return best;

  auto fits = [&](const CachedTextLayout& lay) -> bool {
    if (lay.overflow_clipped) return false;
    if (style.max_width_px > 0.0F && lay.width > style.max_width_px + 0.5F) return false;
    if (style.max_height_px > 0.0F && lay.height > style.max_height_px + 0.5F) return false;
    return true;
  };
  if (fits(best)) return best;

  const float base_size = std::max(1.0F, style.font_size);
  const float min_sz = std::min(base_size, std::max(1.0F, style.min_font_size));
  float lo = min_sz / base_size;
  float hi = 1.0F;
  CachedTextLayout min_lay = layout_once(cps, style, spans, fonts, lo);
  if (!fits(min_lay)) {
    min_lay.overflow_clipped = true;
    return min_lay;
  }

  best = std::move(min_lay);
  for (int iter = 0; iter < 12; ++iter) {
    if ((hi - lo) * base_size <= 0.5F) break;
    const float mid = 0.5F * (lo + hi);
    CachedTextLayout cand = layout_once(cps, style, spans, fonts, mid);
    if (fits(cand)) { best = std::move(cand); lo = mid; }
    else { hi = mid; }
  }
  return best;
}

TextBounds measure_text_bounds(std::string_view utf8_text, const TextLayoutStyle& style,
                               const std::vector<TextSpanOverride>& spans,
                               const FontRegistrySnapshot& fonts) {
  const auto lay = layout_text(utf8_text, style, spans, fonts);
  return TextBounds{lay.width, lay.height, static_cast<std::uint32_t>(lay.lines.size())};
}

}  // namespace yacut::text
