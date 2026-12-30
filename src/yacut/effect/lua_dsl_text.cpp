// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/effect/lua_dsl_text.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include "yacut/effect/lua_dsl_internal.hpp"
#include "yacut/text/font_registry.hpp"
#include "yacut/text/text_layout.hpp"
#include "yacut/text/utf_utils.hpp"
#include "yacut/vector/vector_text.hpp"

namespace yacut::effect::dsl {
namespace {

std::uint32_t float_to_bits(float v) noexcept {
  if (v == 0.0F) {
    v = 0.0F;
  }
  std::uint32_t bits = 0U;
  std::memcpy(&bits, &v, sizeof(bits));
  return bits;
}

const text::FontRegistrySnapshot& default_bundled_fonts() {
  static const text::FontRegistrySnapshot kBundled = [] {
    text::FontRegistry reg(text::FontDiscoveryMode::bundled_only);
    (void)reg.register_bundled_default_fonts();
    return reg.clone_snapshot();
  }();
  return kBundled;
}

void read_opt_str_field(lua_State* L, int tbl_idx, const char* key, std::string& dst) {
  if (lua_getfield(L, tbl_idx, key) == LUA_TSTRING) {
    std::size_t len = 0U;
    const char* s = lua_tolstring(L, -1, &len);
    if (s != nullptr) {
      dst.assign(s, len);
    }
  }
  lua_pop(L, 1);
}

int lua_text_measure(lua_State* L) {
  if (lua_type(L, 1) != LUA_TSTRING && lua_type(L, 1) != LUA_TNUMBER) {
    return luaL_error(L, "text.measure: 1st argument must be a UTF-8 string");
  }
  if (!lua_isnoneornil(L, 2) && lua_type(L, 2) != LUA_TTABLE) {
    return luaL_error(L, "text.measure: 2nd argument 'style' must be a table");
  }
  LuaDslEvalSession* sess = get_active_session(L);
  if (sess == nullptr) {
    return luaL_error(L, "text.measure: inactive evaluation session");
  }

  std::size_t tlen = 0U;
  const char* tptr = lua_tolstring(L, 1, &tlen);

  float width = 0.0F;
  float height = 0.0F;
  std::size_t line_count = 0U;
  float ascent = 0.0F;
  float descent = 0.0F;
  float baseline_y = 0.0F;
  float baseline_centered = 0.0F;
  {
    const text::TextLayoutStyle style =
        parse_dsl_text_style(L, 2, /*explicit_max_width=*/0.0F, /*default_auto_wrap=*/false);
    const auto layout = resolve_cached_text_layout(
        *sess, std::string_view(tptr != nullptr ? tptr : "", tlen), style);
    if (layout && !layout->lines.empty()) {
      width = layout->width;
      height = layout->height;
      line_count = layout->lines.size();
      ascent = layout->lines.front().ascent;
      descent = layout->lines.front().descent;
      baseline_y = layout->lines.front().baseline_y;
    } else {
      ascent = style.font_size * 0.8F;
      descent = style.font_size * 0.2F;
      baseline_y = ascent;
    }
    baseline_centered = (ascent - descent) * 0.5F;
  }

  lua_createtable(L, 0, 7);
  lua_pushnumber(L, static_cast<double>(width));
  lua_setfield(L, -2, "width");
  lua_pushnumber(L, static_cast<double>(height));
  lua_setfield(L, -2, "height");
  lua_pushinteger(L, static_cast<lua_Integer>(line_count));
  lua_setfield(L, -2, "line_count");
  lua_pushnumber(L, static_cast<double>(ascent));
  lua_setfield(L, -2, "ascent");
  lua_pushnumber(L, static_cast<double>(descent));
  lua_setfield(L, -2, "descent");
  lua_pushnumber(L, static_cast<double>(baseline_y));
  lua_setfield(L, -2, "baseline_y");
  lua_pushnumber(L, static_cast<double>(baseline_centered));
  lua_setfield(L, -2, "baseline_centered");
  return 1;
}

int lua_text_break_lines(lua_State* L) {
  if (lua_type(L, 1) != LUA_TSTRING && lua_type(L, 1) != LUA_TNUMBER) {
    return luaL_error(L, "text.break_lines: 1st argument must be a UTF-8 string");
  }
  float max_w = 0.0F;
  if (!read_finite_float(L, 2, max_w) || max_w <= 0.0F) {
    return luaL_error(L, "text.break_lines: 2nd argument 'max_width_px' must be a positive number");
  }
  if (!lua_isnoneornil(L, 3) && lua_type(L, 3) != LUA_TTABLE) {
    return luaL_error(L, "text.break_lines: 3rd argument 'style' must be a table");
  }
  LuaDslEvalSession* sess = get_active_session(L);
  if (sess == nullptr) {
    return luaL_error(L, "text.break_lines: inactive evaluation session");
  }

  std::size_t tlen = 0U;
  const char* tptr = lua_tolstring(L, 1, &tlen);

  struct LineOut {
    std::string text;
    float x = 0.0F;
    float y = 0.0F;
    float baseline_y = 0.0F;
    float width = 0.0F;
    float height = 0.0F;
    float ascent = 0.0F;
    float descent = 0.0F;
  };

  float total_w = 0.0F;
  float total_h = 0.0F;
  std::vector<LineOut> out_lines;
  {
    const text::TextLayoutStyle style =
        parse_dsl_text_style(L, 3, max_w, /*default_auto_wrap=*/true);
    const auto layout = resolve_cached_text_layout(
        *sess, std::string_view(tptr != nullptr ? tptr : "", tlen), style);
    if (layout) {
      total_w = layout->width;
      total_h = layout->height;
      out_lines.reserve(layout->lines.size());
      const std::u32string_view cps(layout->codepoints);
      for (const text::LayoutLine& ln : layout->lines) {
        const std::size_t s = std::min<std::size_t>(ln.cp_start, cps.size());
        const std::size_t e = std::clamp<std::size_t>(ln.cp_end, s, cps.size());
        LineOut item;
        item.text = text::encode_utf32_to_utf8(cps.substr(s, e - s));
        item.x = ln.x;
        item.y = ln.y;
        item.baseline_y = ln.baseline_y;
        item.width = ln.width;
        item.height = ln.height;
        item.ascent = ln.ascent;
        item.descent = ln.descent;
        out_lines.push_back(std::move(item));
      }
    }
  }

  lua_createtable(L, 0, 4);
  const int res_idx = lua_gettop(L);
  lua_pushnumber(L, static_cast<double>(total_w));
  lua_setfield(L, res_idx, "width");
  lua_pushnumber(L, static_cast<double>(total_h));
  lua_setfield(L, res_idx, "height");
  lua_pushinteger(L, static_cast<lua_Integer>(out_lines.size()));
  lua_setfield(L, res_idx, "line_count");

  lua_createtable(L, static_cast<int>(out_lines.size()), 0);
  const int lines_idx = lua_gettop(L);
  for (std::size_t i = 0U; i < out_lines.size(); ++i) {
    const LineOut& ln = out_lines[i];
    lua_createtable(L, 0, 8);
    lua_pushlstring(L, ln.text.data(), ln.text.size());
    lua_setfield(L, -2, "text");
    lua_pushnumber(L, static_cast<double>(ln.x));
    lua_setfield(L, -2, "x");
    lua_pushnumber(L, static_cast<double>(ln.y));
    lua_setfield(L, -2, "y");
    lua_pushnumber(L, static_cast<double>(ln.baseline_y));
    lua_setfield(L, -2, "baseline_y");
    lua_pushnumber(L, static_cast<double>(ln.width));
    lua_setfield(L, -2, "width");
    lua_pushnumber(L, static_cast<double>(ln.height));
    lua_setfield(L, -2, "height");
    lua_pushnumber(L, static_cast<double>(ln.ascent));
    lua_setfield(L, -2, "ascent");
    lua_pushnumber(L, static_cast<double>(ln.descent));
    lua_setfield(L, -2, "descent");
    lua_rawseti(L, lines_idx, static_cast<lua_Integer>(i) + 1);
  }
  lua_setfield(L, res_idx, "lines");
  return 1;
}

}  // namespace

const text::FontRegistrySnapshot& effective_font_snapshot(const LuaDslEvalSession& session) {
  if (session.caches != nullptr && session.caches->custom_fonts.has_value() &&
      session.caches->custom_fonts->valid()) {
    return *session.caches->custom_fonts;
  }
  return default_bundled_fonts();
}

text::TextLayoutStyle parse_dsl_text_style(lua_State* L, int style_idx, float explicit_max_width,
                                           bool default_auto_wrap) {
  text::TextLayoutStyle style;
  style.font_size = 32.0F;
  style.font_weight = 400U;
  style.italic = false;
  style.line_height = 1.2F;
  style.letter_spacing = 0.0F;
  style.align = text::TextAlignMode::left;
  style.wrap_mode =
      default_auto_wrap ? text::TextWrapMode::auto_wrap : text::TextWrapMode::no_wrap;
  style.max_width_px = std::max(0.0F, explicit_max_width);
  style.max_lines = 0U;
  style.language = "en";

  if (lua_isnoneornil(L, style_idx) || lua_type(L, style_idx) != LUA_TTABLE) {
    return style;
  }
  const int abs_idx = lua_absindex(L, style_idx);

  read_opt_str_field(L, abs_idx, "font_family", style.font_family);
  if (style.font_family.empty()) {
    read_opt_str_field(L, abs_idx, "family", style.font_family);
  }
  read_opt_str_field(L, abs_idx, "font_asset", style.font_asset_id);
  if (style.font_asset_id.empty()) {
    read_opt_str_field(L, abs_idx, "font_asset_id", style.font_asset_id);
  }
  read_opt_str_field(L, abs_idx, "language", style.language);

  auto read_f = [&](const char* key, float& out) -> bool {
    if (lua_getfield(L, abs_idx, key) == LUA_TNIL) {
      lua_pop(L, 1);
      return false;
    }
    float v = 0.0F;
    const bool ok = read_finite_float(L, -1, v);
    lua_pop(L, 1);
    if (ok) {
      out = v;
      return true;
    }
    return false;
  };

  float sz = style.font_size;
  if (read_f("font_size", sz) || read_f("size", sz)) {
    style.font_size = std::clamp(sz, 1.0F, 2048.0F);
  }

  auto parse_weight_key = [&](const char* key) -> bool {
    const int wt = lua_getfield(L, abs_idx, key);
    if (wt == LUA_TNIL) {
      lua_pop(L, 1);
      return false;
    }
    if (wt == LUA_TNUMBER) {
      double wd = 400.0;
      if (read_finite_number(L, -1, wd)) {
        style.font_weight =
            static_cast<std::uint16_t>(std::clamp(std::lround(wd), 100L, 950L));
      }
      lua_pop(L, 1);
      return true;
    }
    if (wt == LUA_TSTRING) {
      std::size_t slen = 0U;
      const char* s = lua_tolstring(L, -1, &slen);
      const std::string_view sv(s != nullptr ? s : "", slen);
      if (sv == "bold") {
        style.font_weight = 700U;
      } else if (sv == "semibold") {
        style.font_weight = 600U;
      } else if (sv == "medium") {
        style.font_weight = 500U;
      } else if (sv == "light") {
        style.font_weight = 300U;
      } else if (sv == "normal" || sv == "regular") {
        style.font_weight = 400U;
      }
      lua_pop(L, 1);
      return true;
    }
    lua_pop(L, 1);
    return false;
  };
  if (!parse_weight_key("font_weight")) {
    (void)parse_weight_key("weight");
  }

  if (lua_getfield(L, abs_idx, "italic") == LUA_TBOOLEAN) {
    style.italic = (lua_toboolean(L, -1) != 0);
  }
  lua_pop(L, 1);

  float lh = style.line_height;
  if (read_f("line_height", lh)) {
    style.line_height = std::max(0.5F, lh);
  }

  float ls = style.letter_spacing;
  if (read_f("letter_spacing", ls)) {
    style.letter_spacing = ls;
  }

  if (explicit_max_width <= 0.0F) {
    float mw = 0.0F;
    if (read_f("max_width", mw) && mw > 0.0F) {
      style.max_width_px = mw;
      style.wrap_mode = text::TextWrapMode::auto_wrap;
    }
  }

  if (lua_getfield(L, abs_idx, "align") == LUA_TSTRING) {
    std::size_t alen = 0U;
    const char* s = lua_tolstring(L, -1, &alen);
    const std::string_view sv(s != nullptr ? s : "", alen);
    if (sv == "center") {
      style.align = text::TextAlignMode::center;
    } else if (sv == "right") {
      style.align = text::TextAlignMode::right;
    } else {
      style.align = text::TextAlignMode::left;
    }
  }
  lua_pop(L, 1);

  if (lua_getfield(L, abs_idx, "direction") == LUA_TSTRING) {
    std::size_t dlen = 0U;
    const char* s = lua_tolstring(L, -1, &dlen);
    const std::string_view sv(s != nullptr ? s : "", dlen);
    if (sv == "ltr") {
      style.direction = text::TextDirectionMode::ltr;
    } else if (sv == "rtl") {
      style.direction = text::TextDirectionMode::rtl;
    } else {
      style.direction = text::TextDirectionMode::auto_detect;
    }
  }
  lua_pop(L, 1);

  double ml_d = 0.0;
  if (lua_getfield(L, abs_idx, "max_lines") == LUA_TNUMBER && read_finite_number(L, -1, ml_d) &&
      ml_d >= 0.0) {
    style.max_lines = static_cast<std::uint32_t>(std::min<double>(ml_d, 10000.0));
  }
  lua_pop(L, 1);

  return style;
}

std::shared_ptr<const text::CachedTextLayout> resolve_cached_text_layout(
    LuaDslEvalSession& session, std::string_view utf8_text, const text::TextLayoutStyle& style) {
  const text::FontRegistrySnapshot& fonts = effective_font_snapshot(session);

  TextLayoutCacheKey key;
  key.text.assign(utf8_text.data(), utf8_text.size());
  key.font_family = style.font_family;
  key.font_asset_id = style.font_asset_id;
  key.language = style.language;
  key.font_size_bits = float_to_bits(style.font_size);
  key.line_height_bits = float_to_bits(style.line_height);
  key.letter_spacing_bits = float_to_bits(style.letter_spacing);
  key.max_width_bits = float_to_bits(style.max_width_px);
  key.font_weight = style.font_weight;
  key.max_lines = style.max_lines;
  key.align = static_cast<std::uint8_t>(style.align);
  key.wrap_mode = static_cast<std::uint8_t>(style.wrap_mode);
  key.direction = static_cast<std::uint8_t>(style.direction);
  key.italic = style.italic;
  key.font_state_tag = &fonts;

  if (session.caches != nullptr) {
    if (auto hit = session.caches->find_text_layout(key)) {
      return hit;
    }
  }

  const std::vector<text::TextSpanOverride> empty_spans;
  auto computed = std::make_shared<const text::CachedTextLayout>(
      text::layout_text(utf8_text, style, empty_spans, fonts));
  if (session.caches != nullptr) {
    session.caches->put_text_layout(std::move(key), computed);
  }
  return computed;
}

void emit_text_layout_to_builder(const text::CachedTextLayout& layout,
                                 vector::VectorSceneBuilder& builder, float origin_x,
                                 float origin_y, bool origin_is_top_left,
                                 const vector::VectorPaint& paint) {
  if (layout.glyphs.empty() || layout.lines.empty()) {
    return;
  }

  const float y_base_shift =
      origin_is_top_left ? origin_y : (origin_y - layout.lines.front().baseline_y);

  std::vector<vector::VectorGlyphPos> batch_glyphs;
  std::vector<vector::ColrVarAxis> batch_axes;
  batch_glyphs.reserve(layout.glyphs.size());

  std::size_t i = 0U;
  while (i < layout.glyphs.size()) {
    const text::ShapedGlyph& head = layout.glyphs[i];
    if (!head.face.valid() || head.glyph_id > std::numeric_limits<std::uint16_t>::max()) {
      ++i;
      continue;
    }
    const auto font_buf = head.face.buffer();
    if (!font_buf || font_buf->empty()) {
      ++i;
      continue;
    }

    batch_glyphs.clear();
    batch_axes.clear();
    batch_axes.reserve(head.var_axes.size());
    for (const text::VarAxisCoord& ax : head.var_axes) {
      batch_axes.push_back(vector::ColrVarAxis{ax.tag, ax.value});
    }

    const std::uint64_t head_face_id = head.face.cache_key_id();
    std::size_t j = i;
    while (j < layout.glyphs.size()) {
      const text::ShapedGlyph& cur = layout.glyphs[j];
      if (!cur.face.valid() || cur.face.cache_key_id() != head_face_id ||
          std::fabs(cur.font_size - head.font_size) > 1e-4F ||
          cur.var_axes_hash != head.var_axes_hash ||
          cur.synthetic_bold != head.synthetic_bold ||
          cur.synthetic_italic != head.synthetic_italic) {
        break;
      }
      if (cur.glyph_id <= std::numeric_limits<std::uint16_t>::max()) {
        batch_glyphs.push_back(vector::VectorGlyphPos{
            static_cast<std::uint16_t>(cur.glyph_id),
            origin_x + cur.x,
            y_base_shift + cur.y,
        });
      }
      ++j;
    }

    if (!batch_glyphs.empty()) {
      const text::FontFaceMetadata& meta = head.face.metadata();
      vector::VectorGlyphRun run;
      run.face_cache_id = head_face_id;
      run.font_bytes = std::span<const std::uint8_t>(font_buf->data(), font_buf->size());
      run.face_index = meta.face_index;
      run.var_axes = batch_axes;
      run.font_size = head.font_size;
      run.synthetic_bold = head.synthetic_bold;
      run.synthetic_italic = head.synthetic_italic;
      run.has_color_table = meta.has_color_table;
      run.glyphs = batch_glyphs;
      builder.draw_glyph_run(run, paint);
    }

    i = j;
  }
}

void register_text_module(lua_State* L, int stdlib_idx) {
  const int abs_stdlib = lua_absindex(L, stdlib_idx);
  lua_createtable(L, 0, 2);
  const int text_idx = lua_gettop(L);

  lua_pushcfunction(L, &lua_text_measure);
  lua_setfield(L, text_idx, "measure");
  lua_pushcfunction(L, &lua_text_break_lines);
  lua_setfield(L, text_idx, "break_lines");

  push_readonly_proxy(L, text_idx);
  lua_setfield(L, abs_stdlib, "text");
  lua_pop(L, 1);  // pop raw text table
}

}  // namespace yacut::effect::dsl
