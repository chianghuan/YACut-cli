// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/text/text_layout_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <utility>

#include <hb.h>
#include <hb-ot.h>

extern "C" {
#include <graphemebreak.h>
#include <linebreak.h>
#include <wordbreak.h>
}

#include "yacut/text/utf_utils.hpp"

namespace yacut::text::detail {
namespace {

constexpr std::uint32_t kTagWght = HB_TAG('w', 'g', 'h', 't');
constexpr std::uint32_t kTagItal = HB_TAG('i', 't', 'a', 'l');
constexpr std::uint32_t kTagSlnt = HB_TAG('s', 'l', 'n', 't');
constexpr std::uint32_t kTagOpsz = HB_TAG('o', 'p', 's', 'z');

void ensure_unibreak_initialized() {
  static std::once_flag once;
  std::call_once(once, [] {
    init_linebreak();
    init_wordbreak();
    init_graphemebreak();
  });
}

bool is_cursive_script(hb_script_t script) noexcept {
  return script == HB_SCRIPT_ARABIC || script == HB_SCRIPT_SYRIAC || script == HB_SCRIPT_NKO ||
         script == HB_SCRIPT_MANDAIC;
}

std::uint64_t hash_var_axes(const std::vector<VarAxisCoord>& axes, bool syn_bold,
                            bool syn_italic) noexcept {
  std::uint64_t h = 14695981039346656037ULL;
  auto mix = [&](std::uint64_t v) {
    h ^= v;
    h *= 1099511628211ULL;
  };
  mix(static_cast<std::uint64_t>(syn_bold ? 1U : 0U) |
      (static_cast<std::uint64_t>(syn_italic ? 2U : 0U)));
  for (const auto& ax : axes) {
    mix(ax.tag);
    std::uint32_t bits = 0;
    std::memcpy(&bits, &ax.value, sizeof(bits));
    mix(bits);
  }
  return h;
}

void resolve_variation_and_synthetic(const FontFaceHandle& face, std::uint16_t req_weight,
                                     bool req_italic, float eff_size,
                                     std::vector<VarAxisCoord>& out_axes, bool& out_syn_bold,
                                     bool& out_syn_italic) {
  out_axes.clear();
  out_syn_bold = false;
  out_syn_italic = false;
  if (!face) return;

  const auto& meta = face.metadata();
  bool has_wght = false;
  bool has_ital_or_slnt = false;
  for (const auto& ax : meta.var_axes) {
    if (ax.tag == kTagWght) {
      has_wght = true;
      out_axes.push_back(VarAxisCoord{
          ax.tag, std::clamp(static_cast<float>(req_weight), ax.min_value, ax.max_value)});
    } else if (ax.tag == kTagItal) {
      has_ital_or_slnt = true;
      out_axes.push_back(
          VarAxisCoord{ax.tag, std::clamp(req_italic ? 1.0F : 0.0F, ax.min_value, ax.max_value)});
    } else if (ax.tag == kTagSlnt) {
      has_ital_or_slnt = true;
      out_axes.push_back(VarAxisCoord{
          ax.tag, std::clamp(req_italic ? -12.0F : 0.0F, ax.min_value, ax.max_value)});
    } else if (ax.tag == kTagOpsz) {
      out_axes.push_back(VarAxisCoord{ax.tag, std::clamp(eff_size, ax.min_value, ax.max_value)});
    }
  }
  if (!has_wght && req_weight >= 600U && meta.weight < 600U) out_syn_bold = true;
  if (!has_ital_or_slnt && req_italic && !meta.italic) out_syn_italic = true;
}

struct ShapingRunKey {
  std::uint64_t face_id = 0;
  float font_size = 0.0F;
  std::uint16_t font_weight = 400;
  bool italic = false;
  bool is_rtl = false;
  hb_script_t script = HB_SCRIPT_COMMON;

  bool operator==(const ShapingRunKey& o) const noexcept {
    return face_id == o.face_id && std::fabs(font_size - o.font_size) < 1e-4F &&
           font_weight == o.font_weight && italic == o.italic && is_rtl == o.is_rtl &&
           script == o.script;
  }
};

}  // namespace

std::vector<ResolvedCharStyle> build_char_styles(std::size_t cp_count,
                                                 const TextLayoutStyle& base,
                                                 const std::vector<TextSpanOverride>& spans,
                                                 float shrink_factor) {
  struct Work {
    ResolvedCharStyle r;
    std::optional<float> explicit_size;
    float size_scale = 1.0F;
  };
  Work def;
  def.r.font_asset_id = base.font_asset_id;
  def.r.font_family = base.font_family;
  def.r.font_weight = base.font_weight;
  def.r.italic = base.italic;
  def.r.underline = base.underline;
  def.r.strikethrough = base.strikethrough;
  def.r.color = base.color;
  def.r.stroke_color = base.stroke_color;
  def.r.stroke_width = base.stroke_width;

  std::vector<Work> work(cp_count, def);
  const auto max_cp = static_cast<std::uint32_t>(cp_count);
  for (const auto& sp : spans) {
    const std::uint32_t s = std::min(sp.start, max_cp);
    const std::uint32_t e = std::min(sp.end, max_cp);
    for (std::uint32_t i = s; i < e; ++i) {
      auto& w = work[i];
      if (sp.font_asset_id.has_value()) {
        w.r.font_asset_id = sp.font_asset_id.value_or(std::string{});
      }
      if (sp.font_family.has_value()) {
        w.r.font_family = sp.font_family.value_or(std::string{});
      }
      w.r.font_weight = sp.font_weight.value_or(w.r.font_weight);
      w.r.italic = sp.italic.value_or(w.r.italic);
      w.r.underline = sp.underline.value_or(w.r.underline);
      w.r.strikethrough = sp.strikethrough.value_or(w.r.strikethrough);
      if (sp.font_size.has_value()) {
        w.explicit_size = sp.font_size;
      }
      w.size_scale = sp.font_size_scale.value_or(w.size_scale);
      w.r.color = sp.color.value_or(w.r.color);
      w.r.stroke_color = sp.stroke_color.value_or(w.r.stroke_color);
      w.r.stroke_width = sp.stroke_width.value_or(w.r.stroke_width);
      w.r.background_color = sp.background_color.value_or(w.r.background_color);
      w.r.baseline_offset = sp.baseline_offset.value_or(w.r.baseline_offset);
      w.r.effect_port = sp.effect_port.value_or(w.r.effect_port);
    }
  }

  std::vector<ResolvedCharStyle> out;
  out.reserve(cp_count);
  for (auto& w : work) {
    w.r.font_size =
        std::max(1.0F, w.explicit_size.value_or(base.font_size) * w.size_scale * shrink_factor);
    out.push_back(std::move(w.r));
  }
  return out;
}

void segment_graphemes_and_words(const std::u32string& cps, const std::string& lang,
                                 std::vector<GraphemeSpan>& graphemes,
                                 std::vector<std::uint32_t>& cp_to_grapheme,
                                 std::vector<char>& line_breaks) {
  ensure_unibreak_initialized();
  const std::size_t n = cps.size();
  graphemes.clear();
  cp_to_grapheme.assign(n, 0U);
  line_breaks.assign(n, static_cast<char>(LINEBREAK_NOBREAK));
  if (n == 0) return;

  std::vector<utf32_t> u32(n);
  for (std::size_t i = 0; i < n; ++i) u32[i] = static_cast<utf32_t>(cps[i]);
  std::vector<char> g_brks(n, 0);
  std::vector<char> w_brks(n, 0);
  set_graphemebreaks_utf32(u32.data(), n, lang.c_str(), g_brks.data());
  set_wordbreaks_utf32(u32.data(), n, lang.c_str(), w_brks.data());
  set_linebreaks_utf32(u32.data(), n, lang.c_str(), line_breaks.data());

  std::uint32_t word_idx = 0;
  std::uint32_t g_start = 0;
  for (std::size_t i = 0; i < n; ++i) {
    if (g_brks[i] == GRAPHEMEBREAK_BREAK || i + 1 == n) {
      const auto g_end = static_cast<std::uint32_t>(i + 1);
      bool all_ws = true;
      for (std::uint32_t c = g_start; c < g_end; ++c) {
        if (!is_unicode_whitespace(cps[c])) { all_ws = false; break; }
      }
      const auto g_idx = static_cast<std::uint32_t>(graphemes.size());
      graphemes.push_back(GraphemeSpan{g_start, g_end, word_idx, all_ws});
      for (std::uint32_t c = g_start; c < g_end; ++c) cp_to_grapheme[c] = g_idx;
      if (w_brks[i] == WORDBREAK_BREAK) ++word_idx;
      g_start = g_end;
    }
  }
}

void shape_visual_run(const std::u32string& cps, std::uint32_t run_start, std::uint32_t run_end,
                      bool is_rtl, const std::vector<ResolvedCharStyle>& char_styles,
                      const std::vector<FontFaceHandle>& cp_faces,
                      const std::vector<std::uint32_t>& cp_to_grapheme,
                      const TextLayoutStyle& style, float letter_spacing,
                      std::vector<ShapedGlyph>& out_glyphs, float& out_ascent, float& out_descent) {
  hb_unicode_funcs_t* ufuncs = hb_unicode_funcs_get_default();
  auto script_of = [&](char32_t cp) -> hb_script_t {
    hb_script_t sc = hb_unicode_script(ufuncs, static_cast<hb_codepoint_t>(cp));
    if (sc == HB_SCRIPT_COMMON || sc == HB_SCRIPT_INHERITED || sc == HB_SCRIPT_UNKNOWN) {
      return HB_SCRIPT_LATIN;
    }
    return sc;
  };

  struct SubRun {
    std::uint32_t start = 0;
    std::uint32_t end = 0;
    FontFaceHandle face;
    ShapingRunKey key;
  };
  std::vector<SubRun> subruns;
  for (std::uint32_t i = run_start; i < run_end; ++i) {
    const auto& cs = char_styles[i];
    ShapingRunKey k{cp_faces[i].cache_key_id(), cs.font_size, cs.font_weight, cs.italic, is_rtl,
                    script_of(cps[i])};
    if (!subruns.empty() && subruns.back().key == k) subruns.back().end = i + 1;
    else subruns.push_back(SubRun{i, i + 1, cp_faces[i], k});
  }
  if (is_rtl) std::reverse(subruns.begin(), subruns.end());

  hb_buffer_t* buf = hb_buffer_create();
  for (const auto& sr : subruns) {
    const auto& first_style = char_styles[sr.start];
    const float font_size = first_style.font_size;
    std::vector<VarAxisCoord> var_axes;
    bool syn_bold = false;
    bool syn_italic = false;
    resolve_variation_and_synthetic(sr.face, first_style.font_weight, first_style.italic,
                                    font_size, var_axes, syn_bold, syn_italic);
    const std::uint64_t var_hash = hash_var_axes(var_axes, syn_bold, syn_italic);

    if (!sr.face || sr.face.raw_hb_font() == nullptr) {
      out_ascent = std::max(out_ascent, font_size * 0.8F);
      out_descent = std::max(out_descent, font_size * 0.2F);
      for (std::uint32_t c = sr.start; c < sr.end; ++c) {
        const auto& cs = char_styles[c];
        ShapedGlyph g;
        g.cluster = c;
        g.grapheme_index = cp_to_grapheme[c];
        g.advance_x = font_size * 0.6F;
        g.font_size = cs.font_size;
        g.is_rtl = is_rtl;
        g.color = cs.color;
        g.stroke_color = cs.stroke_color;
        g.stroke_width = cs.stroke_width;
        g.background_color = cs.background_color;
        g.underline = cs.underline;
        g.strikethrough = cs.strikethrough;
        g.effect_port = cs.effect_port;
        out_glyphs.push_back(std::move(g));
      }
      continue;
    }

    auto* base_hb = const_cast<hb_font_t*>(static_cast<const hb_font_t*>(sr.face.raw_hb_font()));
    hb_font_t* sub_font = base_hb;
    bool owns_sub = false;
    if (!var_axes.empty()) {
      sub_font = hb_font_create_sub_font(base_hb);
      // 关键：hb_font_create_sub_font 默认使用委托给 parent (base_hb) 的方法表；
      // 若不显式重新绑定 hb_ot_font_set_funcs(sub_font)，get_glyph_h_advances 会按 base_hb
      // 默认字重（如 wght=400）查询字宽，导致 wght=700/900 可变字体字形变粗但字距仍按 400 挤压重叠。
      hb_ot_font_set_funcs(sub_font);
      owns_sub = true;
      std::vector<hb_variation_t> hb_vars;
      hb_vars.reserve(var_axes.size());
      for (const auto& ax : var_axes) hb_vars.push_back(hb_variation_t{ax.tag, ax.value});
      hb_font_set_variations(sub_font, hb_vars.data(), static_cast<unsigned int>(hb_vars.size()));
    }

    const float scale = font_size / static_cast<float>(std::max<std::uint16_t>(1U, sr.face.metadata().units_per_em));
    hb_font_extents_t ext{};
    if (hb_font_get_h_extents(sub_font, &ext) != 0 && (ext.ascender > 0 || ext.descender < 0)) {
      out_ascent = std::max(out_ascent, static_cast<float>(ext.ascender) * scale);
      out_descent = std::max(out_descent, static_cast<float>(-ext.descender) * scale);
    } else {
      out_ascent = std::max(out_ascent, font_size * 0.8F);
      out_descent = std::max(out_descent, font_size * 0.2F);
    }

    hb_buffer_reset(buf);
    hb_buffer_set_direction(buf, is_rtl ? HB_DIRECTION_RTL : HB_DIRECTION_LTR);
    hb_buffer_set_script(buf, sr.key.script);
    if (!style.language.empty()) {
      hb_buffer_set_language(buf, hb_language_from_string(style.language.c_str(), -1));
    }
    hb_buffer_add_utf32(buf, reinterpret_cast<const std::uint32_t*>(cps.data()),
                        static_cast<int>(cps.size()), sr.start,
                        static_cast<int>(sr.end - sr.start));
    hb_shape(sub_font, buf, nullptr, 0);

    unsigned int count = 0;
    const hb_glyph_info_t* infos = hb_buffer_get_glyph_infos(buf, &count);
    const hb_glyph_position_t* pos = hb_buffer_get_glyph_positions(buf, &count);
    const bool allow_tracking = !is_cursive_script(sr.key.script);
    const float syn_bold_extra = syn_bold ? font_size * 0.04F : 0.0F;

    for (unsigned int gi = 0; gi < count; ++gi) {
      const std::uint32_t cluster =
          std::min<std::uint32_t>(infos[gi].cluster, static_cast<std::uint32_t>(cps.size() - 1));
      const auto& cs = char_styles[cluster];
      ShapedGlyph g;
      g.face = sr.face;
      g.glyph_id = infos[gi].codepoint;
      g.cluster = cluster;
      g.grapheme_index = cp_to_grapheme[cluster];
      g.x = static_cast<float>(pos[gi].x_offset) * scale;
      g.y = -static_cast<float>(pos[gi].y_offset) * scale + cs.baseline_offset;
      g.advance_x = static_cast<float>(pos[gi].x_advance) * scale + syn_bold_extra +
                    (allow_tracking ? letter_spacing : 0.0F);
      g.font_size = font_size;
      g.var_axes = var_axes;
      g.var_axes_hash = var_hash;
      g.synthetic_bold = syn_bold;
      g.synthetic_italic = syn_italic;
      g.is_rtl = is_rtl;
      g.color = cs.color;
      g.stroke_color = cs.stroke_color;
      g.stroke_width = cs.stroke_width;
      g.background_color = cs.background_color;
      g.underline = cs.underline;
      g.strikethrough = cs.strikethrough;
      g.effect_port = cs.effect_port;
      out_glyphs.push_back(std::move(g));
    }
    if (owns_sub) hb_font_destroy(sub_font);
  }
  hb_buffer_destroy(buf);
}

}  // namespace yacut::text::detail
