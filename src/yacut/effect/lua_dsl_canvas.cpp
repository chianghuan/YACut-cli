// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/effect/lua_dsl_canvas.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include "yacut/core/color_math.hpp"
#include "yacut/core/numeric_cast.hpp"
#include "yacut/effect/lua_dsl_internal.hpp"
#include "yacut/effect/lua_dsl_svg.hpp"
#include "yacut/effect/lua_dsl_text.hpp"
#include "yacut/vector/svg_document.hpp"
#include "yacut/vector/vector_path.hpp"
#include "yacut/vector/vector_scene.hpp"
#include "yacut/vector/vector_shader.hpp"

namespace yacut::effect::dsl {
namespace {

constexpr float kDegToRad = 3.14159265358979323846F / 180.0F;
constexpr float kMaxCanvasDim = 16384.0F;

struct VectorSceneUd {
  vector::VectorScene scene;
};

struct VectorPathUd {
  vector::VectorPath path;
};

struct VectorShaderUd {
  vector::VectorShader shader;
};

struct CanvasCtxUd {
  std::uint64_t session_token = 0;
  std::size_t slot_index = 0;
};

int hex_nibble(char ch) noexcept {
  if (ch >= '0' && ch <= '9') return ch - '0';
  if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
  if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
  return -1;
}

bool parse_hex_color_srgb(std::string_view sv, vector::VectorColor4f& out) noexcept {
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front())) != 0) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back())) != 0) {
    sv.remove_suffix(1);
  }
  if (sv.empty() || sv.front() != '#') {
    return false;
  }
  sv.remove_prefix(1);
  if (sv.size() == 3U || sv.size() == 4U) {
    const int r = hex_nibble(sv[0]);
    const int g = hex_nibble(sv[1]);
    const int b = hex_nibble(sv[2]);
    const int a = (sv.size() == 4U) ? hex_nibble(sv[3]) : 15;
    if (r < 0 || g < 0 || b < 0 || a < 0) return false;
    out.r = static_cast<float>(r * 17) / 255.0F;
    out.g = static_cast<float>(g * 17) / 255.0F;
    out.b = static_cast<float>(b * 17) / 255.0F;
    out.a = static_cast<float>(a * 17) / 255.0F;
    return true;
  }
  if (sv.size() == 6U || sv.size() == 8U) {
    int nibs[8]{15, 15, 15, 15, 15, 15, 15, 15};
    for (std::size_t i = 0U; i < sv.size(); ++i) {
      nibs[i] = hex_nibble(sv[i]);
      if (nibs[i] < 0) return false;
    }
    out.r = static_cast<float>(nibs[0] * 16 + nibs[1]) / 255.0F;
    out.g = static_cast<float>(nibs[2] * 16 + nibs[3]) / 255.0F;
    out.b = static_cast<float>(nibs[4] * 16 + nibs[5]) / 255.0F;
    out.a = static_cast<float>(nibs[6] * 16 + nibs[7]) / 255.0F;
    return true;
  }
  return false;
}

// Pushes the underlying target table if `tbl_idx` is a frozen read-only proxy, or duplicates
// `tbl_idx` otherwise, enabling C++ `lua_next` iteration over both normal and proxy tables.
void push_iterable_table_view(lua_State* L, int tbl_idx) {
  const int abs_idx = lua_absindex(L, tbl_idx);
  if (lua_getmetatable(L, abs_idx) != 0) {
    lua_pushliteral(L, "__index");
    if (lua_rawget(L, -2) == LUA_TTABLE) {
      lua_remove(L, -2);  // remove metatable, keep underlying target table
      return;
    }
    lua_pop(L, 2);  // pop non-table __index and metatable
  }
  lua_pushvalue(L, abs_idx);
}

bool read_dsl_rect(lua_State* L, int idx, vector::VectorRect& out) {
  if (lua_type(L, idx) != LUA_TTABLE) {
    return false;
  }
  const int abs_idx = lua_absindex(L, idx);

  // 1) Positional {x, y, w, h}
  if (lua_geti(L, abs_idx, 1) != LUA_TNIL) {
    float vals[4]{};
    const bool ok0 = read_finite_float(L, -1, vals[0]);
    lua_pop(L, 1);
    if (!ok0) return false;
    for (int i = 2; i <= 4; ++i) {
      lua_geti(L, abs_idx, i);
      const bool oki = read_finite_float(L, -1, vals[i - 1]);
      lua_pop(L, 1);
      if (!oki) return false;
    }
    out = vector::VectorRect{vals[0], vals[1], vals[2], vals[3]};
    return true;
  }
  lua_pop(L, 1);

  // 2) Named {x = ..., y = ..., w|width = ..., h|height = ...}
  float x = 0.0F;
  float y = 0.0F;
  float w = 0.0F;
  float h = 0.0F;
  auto read_named = [&](const char* k1, const char* k2, float& dst, bool required) -> bool {
    if (lua_getfield(L, abs_idx, k1) != LUA_TNIL) {
      const bool ok = read_finite_float(L, -1, dst);
      lua_pop(L, 1);
      return ok;
    }
    lua_pop(L, 1);
    if (k2 != nullptr && lua_getfield(L, abs_idx, k2) != LUA_TNIL) {
      const bool ok = read_finite_float(L, -1, dst);
      lua_pop(L, 1);
      return ok;
    }
    if (k2 != nullptr) {
      lua_pop(L, 1);
    }
    return !required;
  };

  if (!read_named("x", nullptr, x, false) || !read_named("y", nullptr, y, false) ||
      !read_named("w", "width", w, true) || !read_named("h", "height", h, true)) {
    return false;
  }
  out = vector::VectorRect{x, y, w, h};
  return true;
}

bool parse_blend_mode_str(std::string_view sv, core::BlendMode& out) noexcept {
  if (sv == "normal" || sv == "source_over" || sv == "src_over") {
    out = core::BlendMode::source_over;
    return true;
  }
  if (sv == "add" || sv == "plus") {
    out = core::BlendMode::add;
    return true;
  }
  if (sv == "multiply") {
    out = core::BlendMode::multiply;
    return true;
  }
  if (sv == "screen") {
    out = core::BlendMode::screen;
    return true;
  }
  if (sv == "overlay") {
    out = core::BlendMode::overlay;
    return true;
  }
  if (sv == "soft_light") {
    out = core::BlendMode::soft_light;
    return true;
  }
  return false;
}

bool parse_tile_mode_str(std::string_view sv, vector::VectorTileMode& out) noexcept {
  if (sv == "clamp" || sv == "clamp_to_edge") {
    out = vector::VectorTileMode::clamp;
    return true;
  }
  if (sv == "repeat") {
    out = vector::VectorTileMode::repeat;
    return true;
  }
  if (sv == "mirror" || sv == "mirrored_repeat") {
    out = vector::VectorTileMode::mirror;
    return true;
  }
  if (sv == "decal") {
    out = vector::VectorTileMode::decal;
    return true;
  }
  return false;
}

struct ParsedDrawStyle {
  bool has_fill = false;
  vector::VectorPaint fill_paint;
  bool has_stroke = false;
  vector::VectorPaint stroke_paint;
  // 当同时绘制 fill 与 stroke 且带有投影时，统一在包裹 saveLayer 上投射阴影，避免描边阴影叠脏填充内部。
  std::optional<vector::VectorDropShadow> unified_layer_shadow;
};

bool parse_canvas_draw_style(lua_State* L, int style_idx, bool working_color_is_linear,
                             bool default_fill_if_unspecified, bool is_line_primitive,
                             ParsedDrawStyle& out, char* err_buf, std::size_t err_cap) {
  out = ParsedDrawStyle{};
  out.fill_paint.stroke = false;
  out.fill_paint.color_is_linear = true;
  out.stroke_paint.stroke = true;
  out.stroke_paint.color_is_linear = true;
  out.stroke_paint.stroke_width = 1.0F;

  if (lua_isnoneornil(L, style_idx)) {
    if (is_line_primitive) {
      out.has_stroke = true;
      out.stroke_paint.color = vector::VectorColor4f{1.0F, 1.0F, 1.0F, 1.0F};
    } else if (default_fill_if_unspecified) {
      out.has_fill = true;
      out.fill_paint.color = vector::VectorColor4f{1.0F, 1.0F, 1.0F, 1.0F};
    }
    return true;
  }

  if (lua_type(L, style_idx) != LUA_TTABLE) {
    std::snprintf(err_buf, err_cap, "draw style must be a table");
    return false;
  }
  const int abs_idx = lua_absindex(L, style_idx);

  bool explicit_fill_none = false;
  bool explicit_stroke_none = false;
  bool has_fill_color = false;
  bool has_stroke_color = false;
  bool has_explicit_stroke_width = false;

  vector::VectorColor4f fill_col{1.0F, 1.0F, 1.0F, 1.0F};
  vector::VectorColor4f stroke_col{1.0F, 1.0F, 1.0F, 1.0F};
  vector::VectorShader generic_shader;
  vector::VectorShader fill_shader;
  vector::VectorShader stroke_shader;

  // fill / color
  for (const char* fkey : {"fill", "color"}) {
    if (lua_getfield(L, abs_idx, fkey) != LUA_TNIL) {
      bool is_none = false;
      if (const auto* sh = try_get_vector_shader(L, -1)) {
        fill_shader = *sh;
      } else if (!parse_dsl_color(L, -1, working_color_is_linear, fill_col, nullptr, &is_none)) {
        lua_pop(L, 1);
        std::snprintf(err_buf, err_cap, "invalid '%s' color in style", fkey);
        return false;
      } else if (is_none) {
        explicit_fill_none = true;
      } else {
        has_fill_color = true;
      }
      lua_pop(L, 1);
      break;
    }
    lua_pop(L, 1);
  }

  // stroke
  if (lua_getfield(L, abs_idx, "stroke") != LUA_TNIL) {
    bool is_none = false;
    if (const auto* sh = try_get_vector_shader(L, -1)) {
      stroke_shader = *sh;
    } else if (!parse_dsl_color(L, -1, working_color_is_linear, stroke_col, nullptr, &is_none)) {
      lua_pop(L, 1);
      std::snprintf(err_buf, err_cap, "invalid 'stroke' color in style");
      return false;
    } else if (is_none) {
      explicit_stroke_none = true;
    } else {
      has_stroke_color = true;
    }
  }
  lua_pop(L, 1);

  // shader / fill_shader / stroke_shader
  if (lua_getfield(L, abs_idx, "shader") != LUA_TNIL) {
    const auto* sh = try_get_vector_shader(L, -1);
    lua_pop(L, 1);
    if (sh == nullptr || !sh->valid()) {
      std::snprintf(err_buf, err_cap, "'shader' must be a valid canvas shader brush");
      return false;
    }
    generic_shader = *sh;
  } else {
    lua_pop(L, 1);
  }

  if (lua_getfield(L, abs_idx, "fill_shader") != LUA_TNIL) {
    const auto* sh = try_get_vector_shader(L, -1);
    lua_pop(L, 1);
    if (sh == nullptr || !sh->valid()) {
      std::snprintf(err_buf, err_cap, "'fill_shader' must be a valid canvas shader brush");
      return false;
    }
    fill_shader = *sh;
  } else {
    lua_pop(L, 1);
  }

  if (lua_getfield(L, abs_idx, "stroke_shader") != LUA_TNIL) {
    const auto* sh = try_get_vector_shader(L, -1);
    lua_pop(L, 1);
    if (sh == nullptr || !sh->valid()) {
      std::snprintf(err_buf, err_cap, "'stroke_shader' must be a valid canvas shader brush");
      return false;
    }
    stroke_shader = *sh;
  } else {
    lua_pop(L, 1);
  }

  auto read_num_alias = [&](const char* k1, const char* k2, const char* k3, float& dst,
                            bool& was_set) -> bool {
    const char* keys[3] = {k1, k2, k3};
    for (const char* k : keys) {
      if (k == nullptr) continue;
      if (lua_getfield(L, abs_idx, k) != LUA_TNIL) {
        const bool ok = read_finite_float(L, -1, dst);
        lua_pop(L, 1);
        if (!ok) {
          std::snprintf(err_buf, err_cap, "style '%s' must be a finite number", k);
          return false;
        }
        was_set = true;
        return true;
      }
      lua_pop(L, 1);
    }
    return true;
  };

  float stroke_width = 1.0F;
  if (!read_num_alias("stroke_width", "width", "stroke-width", stroke_width,
                      has_explicit_stroke_width)) {
    return false;
  }
  stroke_width = std::max(0.0F, stroke_width);

  float miter_limit = 4.0F;
  bool dummy_set = false;
  if (!read_num_alias("stroke_miterlimit", "miter_limit", "stroke-miterlimit", miter_limit,
                      dummy_set)) {
    return false;
  }

  float opacity = 1.0F;
  float fill_opacity = 1.0F;
  float stroke_opacity = 1.0F;
  if (!read_num_alias("opacity", nullptr, nullptr, opacity, dummy_set) ||
      !read_num_alias("fill_opacity", "fill-opacity", nullptr, fill_opacity, dummy_set) ||
      !read_num_alias("stroke_opacity", "stroke-opacity", nullptr, stroke_opacity, dummy_set)) {
    return false;
  }
  opacity = std::clamp(opacity, 0.0F, 1.0F);
  fill_opacity = std::clamp(fill_opacity, 0.0F, 1.0F);
  stroke_opacity = std::clamp(stroke_opacity, 0.0F, 1.0F);

  // stroke_linecap / cap
  vector::VectorStrokeCap stroke_cap = vector::VectorStrokeCap::butt;
  for (const char* ckey : {"stroke_linecap", "cap", "stroke-linecap"}) {
    if (lua_getfield(L, abs_idx, ckey) != LUA_TNIL) {
      if (lua_type(L, -1) != LUA_TSTRING) {
        lua_pop(L, 1);
        std::snprintf(err_buf, err_cap, "'%s' must be a string", ckey);
        return false;
      }
      std::size_t slen = 0U;
      const char* s = lua_tolstring(L, -1, &slen);
      const std::string_view sv(s != nullptr ? s : "", slen);
      lua_pop(L, 1);
      if (sv == "round") {
        stroke_cap = vector::VectorStrokeCap::round;
      } else if (sv == "square") {
        stroke_cap = vector::VectorStrokeCap::square;
      } else if (sv == "butt") {
        stroke_cap = vector::VectorStrokeCap::butt;
      } else {
        std::snprintf(err_buf, err_cap, "invalid stroke linecap");
        return false;
      }
      break;
    }
    lua_pop(L, 1);
  }

  // stroke_linejoin / join
  vector::VectorStrokeJoin stroke_join = vector::VectorStrokeJoin::miter;
  for (const char* jkey : {"stroke_linejoin", "join", "stroke-linejoin"}) {
    if (lua_getfield(L, abs_idx, jkey) != LUA_TNIL) {
      if (lua_type(L, -1) != LUA_TSTRING) {
        lua_pop(L, 1);
        std::snprintf(err_buf, err_cap, "'%s' must be a string", jkey);
        return false;
      }
      std::size_t slen = 0U;
      const char* s = lua_tolstring(L, -1, &slen);
      const std::string_view sv(s != nullptr ? s : "", slen);
      lua_pop(L, 1);
      if (sv == "round") {
        stroke_join = vector::VectorStrokeJoin::round;
      } else if (sv == "bevel") {
        stroke_join = vector::VectorStrokeJoin::bevel;
      } else if (sv == "miter") {
        stroke_join = vector::VectorStrokeJoin::miter;
      } else {
        std::snprintf(err_buf, err_cap, "invalid stroke linejoin");
        return false;
      }
      break;
    }
    lua_pop(L, 1);
  }

  // stroke_dasharray / dash + stroke_dashoffset / dash_offset
  std::vector<float> dash_array;
  for (const char* dkey : {"stroke_dasharray", "dash", "stroke-dasharray"}) {
    if (lua_getfield(L, abs_idx, dkey) != LUA_TNIL) {
      if (lua_type(L, -1) != LUA_TTABLE) {
        lua_pop(L, 1);
        std::snprintf(err_buf, err_cap, "'%s' must be an array table", dkey);
        return false;
      }
      const int d_idx = lua_gettop(L);
      const lua_Integer dlen = luaL_len(L, d_idx);
      if (dlen > 256) {
        lua_pop(L, 1);
        std::snprintf(err_buf, err_cap, "'%s' has too many intervals", dkey);
        return false;
      }
      dash_array.reserve(static_cast<std::size_t>(std::max<lua_Integer>(0, dlen)));
      for (lua_Integer i = 1; i <= dlen; ++i) {
        lua_geti(L, d_idx, i);
        float dv = 0.0F;
        const bool ok = read_finite_float(L, -1, dv) && dv >= 0.0F;
        lua_pop(L, 1);
        if (!ok) {
          lua_pop(L, 1);
          std::snprintf(err_buf, err_cap, "'%s' intervals must be non-negative numbers", dkey);
          return false;
        }
        dash_array.push_back(dv);
      }
      lua_pop(L, 1);
      break;
    }
    lua_pop(L, 1);
  }

  float dash_offset = 0.0F;
  if (!read_num_alias("stroke_dashoffset", "dash_offset", "stroke-dashoffset", dash_offset,
                      dummy_set)) {
    return false;
  }

  // trim = {start, end [, offset]} or {start = ..., end = ..., offset = ...}
  std::optional<vector::VectorTrimSpec> trim_spec;
  if (lua_getfield(L, abs_idx, "trim") != LUA_TNIL) {
    if (lua_type(L, -1) != LUA_TTABLE) {
      lua_pop(L, 1);
      std::snprintf(err_buf, err_cap, "'trim' must be a table");
      return false;
    }
    const int tr_idx = lua_gettop(L);
    vector::VectorTrimSpec ts;
    if (lua_geti(L, tr_idx, 1) != LUA_TNIL) {
      const bool ok1 = read_finite_float(L, -1, ts.start);
      lua_pop(L, 1);
      lua_geti(L, tr_idx, 2);
      const bool ok2 = read_finite_float(L, -1, ts.end);
      lua_pop(L, 1);
      if (!ok1 || !ok2) {
        lua_pop(L, 1);
        std::snprintf(err_buf, err_cap, "invalid 'trim' start/end values");
        return false;
      }
      if (lua_geti(L, tr_idx, 3) != LUA_TNIL) {
        if (!read_finite_float(L, -1, ts.offset)) {
          lua_pop(L, 2);
          std::snprintf(err_buf, err_cap, "invalid 'trim' offset value");
          return false;
        }
      }
      lua_pop(L, 1);
    } else {
      lua_pop(L, 1);
      if (lua_getfield(L, tr_idx, "start") != LUA_TNIL) {
        if (!read_finite_float(L, -1, ts.start)) {
          lua_pop(L, 2);
          std::snprintf(err_buf, err_cap, "invalid 'trim.start'");
          return false;
        }
      }
      lua_pop(L, 1);
      if (lua_getfield(L, tr_idx, "end") != LUA_TNIL) {
        if (!read_finite_float(L, -1, ts.end)) {
          lua_pop(L, 2);
          std::snprintf(err_buf, err_cap, "invalid 'trim.end'");
          return false;
        }
      }
      lua_pop(L, 1);
      if (lua_getfield(L, tr_idx, "offset") != LUA_TNIL) {
        if (!read_finite_float(L, -1, ts.offset)) {
          lua_pop(L, 2);
          std::snprintf(err_buf, err_cap, "invalid 'trim.offset'");
          return false;
        }
      }
      lua_pop(L, 1);
    }
    trim_spec = ts;
  }
  lua_pop(L, 1);

  // blur
  float blur_sigma = 0.0F;
  if (!read_num_alias("blur", nullptr, nullptr, blur_sigma, dummy_set)) {
    return false;
  }
  blur_sigma = std::max(0.0F, blur_sigma);

  // shadow = { dx = ..., dy = ..., blur = ..., color = ... } or { dx, dy, blur, color }
  std::optional<vector::VectorDropShadow> shadow_spec;
  if (lua_getfield(L, abs_idx, "shadow") != LUA_TNIL) {
    if (lua_type(L, -1) != LUA_TTABLE) {
      lua_pop(L, 1);
      std::snprintf(err_buf, err_cap, "'shadow' must be a table");
      return false;
    }
    const int sh_idx = lua_gettop(L);
    vector::VectorDropShadow sh;
    sh.color_is_linear = true;
    auto read_sh_num = [&](const char* key, int pos_i, float& dst) -> bool {
      if (lua_getfield(L, sh_idx, key) != LUA_TNIL) {
        const bool ok = read_finite_float(L, -1, dst);
        lua_pop(L, 1);
        return ok;
      }
      lua_pop(L, 1);
      if (lua_geti(L, sh_idx, pos_i) != LUA_TNIL) {
        const bool ok = read_finite_float(L, -1, dst);
        lua_pop(L, 1);
        return ok;
      }
      lua_pop(L, 1);
      return true;
    };
    if (!read_sh_num("dx", 1, sh.dx) || !read_sh_num("dy", 2, sh.dy) ||
        !read_sh_num("blur", 3, sh.blur_sigma)) {
      lua_pop(L, 1);
      std::snprintf(err_buf, err_cap, "invalid 'shadow' numeric field");
      return false;
    }
    sh.blur_sigma = std::max(0.0F, sh.blur_sigma);

    int col_t = lua_getfield(L, sh_idx, "color");
    if (col_t == LUA_TNIL) {
      lua_pop(L, 1);
      col_t = lua_geti(L, sh_idx, 4);
    }
    if (col_t != LUA_TNIL) {
      bool is_none = false;
      if (!parse_dsl_color(L, -1, working_color_is_linear, sh.color, nullptr, &is_none)) {
        lua_pop(L, 2);
        std::snprintf(err_buf, err_cap, "invalid 'shadow.color'");
        return false;
      }
      if (is_none) {
        sh.color = vector::VectorColor4f{0.0F, 0.0F, 0.0F, 0.0F};
      }
    }
    lua_pop(L, 1);  // pop color
    shadow_spec = sh;
  }
  lua_pop(L, 1);

  // blend
  core::BlendMode blend_mode = core::BlendMode::source_over;
  if (lua_getfield(L, abs_idx, "blend") != LUA_TNIL) {
    if (lua_type(L, -1) != LUA_TSTRING) {
      lua_pop(L, 1);
      std::snprintf(err_buf, err_cap, "'blend' must be a string");
      return false;
    }
    std::size_t blen = 0U;
    const char* s = lua_tolstring(L, -1, &blen);
    const bool ok = parse_blend_mode_str(std::string_view(s != nullptr ? s : "", blen), blend_mode);
    lua_pop(L, 1);
    if (!ok) {
      std::snprintf(err_buf, err_cap, "unsupported 'blend' mode");
      return false;
    }
  } else {
    lua_pop(L, 1);
  }

  // Assign generic `shader` according to §3.4 rule:
  // "若仅提供 shader：存在 stroke_width 且无 fill 时作用于描边，否则作用于填充"
  if (generic_shader.valid()) {
    if (is_line_primitive ||
        ((has_explicit_stroke_width || has_stroke_color) && !has_fill_color && !fill_shader.valid())) {
      if (!stroke_shader.valid()) {
        stroke_shader = std::move(generic_shader);
      }
    } else if (!fill_shader.valid()) {
      fill_shader = std::move(generic_shader);
    }
  }

  if (is_line_primitive && !has_stroke_color && !stroke_shader.valid() &&
      (has_fill_color || fill_shader.valid()) && !explicit_stroke_none) {
    has_stroke_color = has_fill_color;
    stroke_col = fill_col;
    if (fill_shader.valid()) {
      stroke_shader = fill_shader;
    }
    has_fill_color = false;
    fill_shader = vector::VectorShader{};
  }

  bool active_fill = !is_line_primitive && !explicit_fill_none &&
                     (has_fill_color || fill_shader.valid());
  bool active_stroke = !explicit_stroke_none && stroke_width > 0.0F &&
                       (has_stroke_color || stroke_shader.valid());

  if (!active_fill && !active_stroke && default_fill_if_unspecified && !explicit_fill_none &&
      !explicit_stroke_none) {
    if (is_line_primitive) {
      active_stroke = true;
    } else {
      active_fill = true;
    }
  }

  if (active_fill) {
    out.has_fill = true;
    out.fill_paint.stroke = false;
    out.fill_paint.color = fill_col;
    out.fill_paint.color.a = std::clamp(out.fill_paint.color.a * opacity * fill_opacity, 0.0F, 1.0F);
    out.fill_paint.shader = std::move(fill_shader);
    out.fill_paint.blend_mode = blend_mode;
    out.fill_paint.blur_sigma = blur_sigma;
  }

  if (active_stroke) {
    out.has_stroke = true;
    out.stroke_paint.stroke = true;
    out.stroke_paint.color = stroke_col;
    out.stroke_paint.color.a =
        std::clamp(out.stroke_paint.color.a * opacity * stroke_opacity, 0.0F, 1.0F);
    out.stroke_paint.stroke_width = stroke_width;
    out.stroke_paint.stroke_cap = stroke_cap;
    out.stroke_paint.stroke_join = stroke_join;
    out.stroke_paint.miter_limit = miter_limit;
    out.stroke_paint.stroke_dasharray = std::move(dash_array);
    out.stroke_paint.stroke_dashoffset = dash_offset;
    out.stroke_paint.trim = trim_spec;
    out.stroke_paint.shader = std::move(stroke_shader);
    out.stroke_paint.blend_mode = blend_mode;
    out.stroke_paint.blur_sigma = blur_sigma;
  }

  if (shadow_spec.has_value()) {
    if (out.has_fill && out.has_stroke) {
      out.unified_layer_shadow = shadow_spec;
    } else if (out.has_fill) {
      out.fill_paint.shadow = shadow_spec;
    } else if (out.has_stroke) {
      out.stroke_paint.shadow = shadow_spec;
    }
  }

  return true;
}

template <typename DrawFn>
void execute_styled_draw(const ParsedDrawStyle& st, DrawFn&& draw_fn) {
  if (!st.has_fill && !st.has_stroke) {
    return;
  }
  if (st.unified_layer_shadow.has_value()) {
    // 组合填充+描边统一阴影：先以 Fill+Stroke 各自无阴影绘制，但同时在底层先画一层仅带阴影的轮廓，
    // 或直接给底层 Fill 带阴影、上层 Stroke 不重复画内部阴影。
    vector::VectorPaint base_fill = st.fill_paint;
    base_fill.shadow = st.unified_layer_shadow;
    draw_fn(base_fill);
    draw_fn(st.stroke_paint);
    return;
  }
  if (st.has_fill) {
    draw_fn(st.fill_paint);
  }
  if (st.has_stroke) {
    draw_fn(st.stroke_paint);
  }
}

vector::VectorSceneBuilder* check_active_builder(lua_State* L, int idx,
                                                 LuaDslEvalSession*& out_sess,
                                                 std::size_t& out_slot_idx) {
  auto* ud = static_cast<CanvasCtxUd*>(luaL_testudata(L, idx, kMtCanvasCtx));
  if (ud == nullptr) {
    luaL_error(L, "expected active canvas context 'c' (use ':' method call syntax, e.g. c:draw_rect(...))");
    return nullptr;
  }
  LuaDslEvalSession* sess = get_active_session(L);
  if (sess == nullptr || sess->session_token != ud->session_token ||
      ud->slot_index >= sess->builders.size() || !sess->builders[ud->slot_index].active ||
      sess->builders[ud->slot_index].builder == nullptr) {
    luaL_error(L, "canvas context 'c' cannot be used outside its canvas.render callback");
    return nullptr;
  }
  out_sess = sess;
  out_slot_idx = ud->slot_index;
  return sess->builders[ud->slot_index].builder.get();
}

// ---- Canvas context `c:*` methods ----------------------------------------

int lua_ctx_clear(lua_State* L) {
  LuaDslEvalSession* sess = nullptr;
  std::size_t slot_idx = 0U;
  vector::VectorSceneBuilder* builder = check_active_builder(L, 1, sess, slot_idx);
  vector::VectorColor4f col{0.0F, 0.0F, 0.0F, 0.0F};
  if (!lua_isnoneornil(L, 2)) {
    bool is_none = false;
    if (!parse_dsl_color(L, 2, sess->working_color_is_linear, col, nullptr, &is_none)) {
      return luaL_error(L, "c:clear: invalid color argument");
    }
    if (is_none) {
      col = vector::VectorColor4f{0.0F, 0.0F, 0.0F, 0.0F};
    }
  }
  builder->clear(col);
  return 0;
}

int lua_ctx_draw_rect(lua_State* L) {
  LuaDslEvalSession* sess = nullptr;
  std::size_t slot_idx = 0U;
  vector::VectorSceneBuilder* builder = check_active_builder(L, 1, sess, slot_idx);

  vector::VectorRect rect{};
  int style_arg = 3;
  if (lua_type(L, 2) == LUA_TTABLE) {
    if (!read_dsl_rect(L, 2, rect)) {
      return luaL_error(L, "c:draw_rect: invalid rect table (expected {x, y, w, h})");
    }
  } else {
    if (!read_finite_float(L, 2, rect.x) || !read_finite_float(L, 3, rect.y) ||
        !read_finite_float(L, 4, rect.width) || !read_finite_float(L, 5, rect.height)) {
      return luaL_error(L, "c:draw_rect: expected ({x, y, w, h}, style)");
    }
    style_arg = 6;
  }

  char err_buf[160]{};
  bool ok = false;
  {
    ParsedDrawStyle st;
    ok = parse_canvas_draw_style(L, style_arg, sess->working_color_is_linear,
                                 /*default_fill_if_unspecified=*/true,
                                 /*is_line_primitive=*/false, st, err_buf, sizeof(err_buf));
    if (ok) {
      execute_styled_draw(st, [&](const vector::VectorPaint& p) { builder->draw_rect(rect, p); });
    }
  }
  if (!ok) {
    return luaL_error(L, "c:draw_rect: %s", err_buf);
  }
  return 0;
}

int lua_ctx_draw_rrect(lua_State* L) {
  LuaDslEvalSession* sess = nullptr;
  std::size_t slot_idx = 0U;
  vector::VectorSceneBuilder* builder = check_active_builder(L, 1, sess, slot_idx);

  vector::VectorRect rect{};
  if (!read_dsl_rect(L, 2, rect)) {
    return luaL_error(L, "c:draw_rrect: 1st argument must be a rect table {x, y, w, h}");
  }

  float rx = 0.0F;
  float ry = 0.0F;
  if (lua_type(L, 3) == LUA_TNUMBER) {
    if (!read_finite_float(L, 3, rx)) {
      return luaL_error(L, "c:draw_rrect: radius must be a finite number");
    }
    rx = std::max(0.0F, rx);
    ry = rx;
  } else if (lua_type(L, 3) == LUA_TTABLE) {
    if (lua_geti(L, 3, 1) != LUA_TNIL) {
      const bool ok1 = read_finite_float(L, -1, rx);
      lua_pop(L, 1);
      lua_geti(L, 3, 2);
      const bool ok2 = read_finite_float(L, -1, ry);
      lua_pop(L, 1);
      if (!ok1 || !ok2) {
        return luaL_error(L, "c:draw_rrect: radius table must contain finite {rx, ry}");
      }
    } else {
      lua_pop(L, 1);
      lua_getfield(L, 3, "rx");
      const bool ok1 = read_finite_float(L, -1, rx);
      lua_pop(L, 1);
      lua_getfield(L, 3, "ry");
      const bool ok2 = read_finite_float(L, -1, ry);
      lua_pop(L, 1);
      if (!ok1 || !ok2) {
        return luaL_error(L, "c:draw_rrect: radius table must contain finite rx, ry");
      }
    }
    rx = std::max(0.0F, rx);
    ry = std::max(0.0F, ry);
  } else {
    return luaL_error(L, "c:draw_rrect: 2nd argument must be radius or {rx, ry}");
  }

  char err_buf[160]{};
  bool ok = false;
  {
    ParsedDrawStyle st;
    ok = parse_canvas_draw_style(L, 4, sess->working_color_is_linear, true, false, st, err_buf,
                                 sizeof(err_buf));
    if (ok) {
      execute_styled_draw(st, [&](const vector::VectorPaint& p) {
        builder->draw_round_rect(rect, rx, ry, p);
      });
    }
  }
  if (!ok) {
    return luaL_error(L, "c:draw_rrect: %s", err_buf);
  }
  return 0;
}

int lua_ctx_draw_circle(lua_State* L) {
  LuaDslEvalSession* sess = nullptr;
  std::size_t slot_idx = 0U;
  vector::VectorSceneBuilder* builder = check_active_builder(L, 1, sess, slot_idx);

  float cx = 0.0F;
  float cy = 0.0F;
  float r = 0.0F;
  if (!read_finite_float(L, 2, cx) || !read_finite_float(L, 3, cy) ||
      !read_finite_float(L, 4, r)) {
    return luaL_error(L, "c:draw_circle: expected finite (cx, cy, r [, style])");
  }
  if (r <= 0.0F) {
    return 0;
  }

  char err_buf[160]{};
  bool ok = false;
  {
    ParsedDrawStyle st;
    ok = parse_canvas_draw_style(L, 5, sess->working_color_is_linear, true, false, st, err_buf,
                                 sizeof(err_buf));
    if (ok) {
      execute_styled_draw(st,
                          [&](const vector::VectorPaint& p) { builder->draw_circle(cx, cy, r, p); });
    }
  }
  if (!ok) {
    return luaL_error(L, "c:draw_circle: %s", err_buf);
  }
  return 0;
}

int lua_ctx_draw_oval(lua_State* L) {
  LuaDslEvalSession* sess = nullptr;
  std::size_t slot_idx = 0U;
  vector::VectorSceneBuilder* builder = check_active_builder(L, 1, sess, slot_idx);

  vector::VectorRect rect{};
  if (!read_dsl_rect(L, 2, rect)) {
    return luaL_error(L, "c:draw_oval: 1st argument must be a rect table {x, y, w, h}");
  }

  char err_buf[160]{};
  bool ok = false;
  {
    ParsedDrawStyle st;
    ok = parse_canvas_draw_style(L, 3, sess->working_color_is_linear, true, false, st, err_buf,
                                 sizeof(err_buf));
    if (ok) {
      execute_styled_draw(st, [&](const vector::VectorPaint& p) { builder->draw_oval(rect, p); });
    }
  }
  if (!ok) {
    return luaL_error(L, "c:draw_oval: %s", err_buf);
  }
  return 0;
}

int lua_ctx_draw_line(lua_State* L) {
  LuaDslEvalSession* sess = nullptr;
  std::size_t slot_idx = 0U;
  vector::VectorSceneBuilder* builder = check_active_builder(L, 1, sess, slot_idx);

  float x0 = 0.0F;
  float y0 = 0.0F;
  float x1 = 0.0F;
  float y1 = 0.0F;
  if (!read_finite_float(L, 2, x0) || !read_finite_float(L, 3, y0) ||
      !read_finite_float(L, 4, x1) || !read_finite_float(L, 5, y1)) {
    return luaL_error(L, "c:draw_line: expected finite (x0, y0, x1, y1 [, style])");
  }

  char err_buf[160]{};
  bool ok = false;
  {
    ParsedDrawStyle st;
    ok = parse_canvas_draw_style(L, 6, sess->working_color_is_linear, true,
                                 /*is_line_primitive=*/true, st, err_buf, sizeof(err_buf));
    if (ok) {
      execute_styled_draw(st, [&](const vector::VectorPaint& p) {
        builder->draw_line(x0, y0, x1, y1, p);
      });
    }
  }
  if (!ok) {
    return luaL_error(L, "c:draw_line: %s", err_buf);
  }
  return 0;
}

int lua_ctx_draw_path(lua_State* L) {
  LuaDslEvalSession* sess = nullptr;
  std::size_t slot_idx = 0U;
  vector::VectorSceneBuilder* builder = check_active_builder(L, 1, sess, slot_idx);

  const vector::VectorPath* path_ud = try_get_vector_path(L, 2);
  std::size_t d_len = 0U;
  const char* d_ptr = nullptr;
  if (path_ud == nullptr) {
    if (lua_type(L, 2) != LUA_TSTRING) {
      return luaL_error(L, "c:draw_path: 1st argument must be a canvas.path or SVG path string");
    }
    d_ptr = lua_tolstring(L, 2, &d_len);
  }

  char err_buf[160]{};
  bool ok = false;
  {
    vector::VectorPath temp_path;
    const vector::VectorPath* target_path = path_ud;
    if (target_path == nullptr) {
      auto parsed =
          vector::VectorPath::from_svg_string(std::string_view(d_ptr != nullptr ? d_ptr : "", d_len));
      if (!parsed.has_value()) {
        std::snprintf(err_buf, sizeof(err_buf), "invalid SVG path string");
      } else {
        temp_path = std::move(parsed.value());
        target_path = &temp_path;
      }
    }

    if (target_path != nullptr) {
      ParsedDrawStyle st;
      ok = parse_canvas_draw_style(L, 3, sess->working_color_is_linear, true, false, st, err_buf,
                                   sizeof(err_buf));
      if (ok) {
        execute_styled_draw(st, [&](const vector::VectorPaint& p) {
          builder->draw_path(*target_path, p);
        });
      }
    }
  }
  if (!ok) {
    return luaL_error(L, "c:draw_path: %s", err_buf);
  }
  return 0;
}

int lua_ctx_draw_text(lua_State* L) {
  LuaDslEvalSession* sess = nullptr;
  std::size_t slot_idx = 0U;
  vector::VectorSceneBuilder* builder = check_active_builder(L, 1, sess, slot_idx);

  if (lua_type(L, 2) != LUA_TSTRING && lua_type(L, 2) != LUA_TNUMBER) {
    return luaL_error(L, "c:draw_text: 1st argument must be a UTF-8 string");
  }
  float x = 0.0F;
  float y = 0.0F;
  if (!read_finite_float(L, 3, x) || !read_finite_float(L, 4, y)) {
    return luaL_error(L, "c:draw_text: expected finite (text, x, y [, style])");
  }
  if (!lua_isnoneornil(L, 5) && lua_type(L, 5) != LUA_TTABLE) {
    return luaL_error(L, "c:draw_text: 4th argument 'style' must be a table");
  }

  std::size_t tlen = 0U;
  const char* tptr = lua_tolstring(L, 2, &tlen);

  bool origin_top_left = false;
  if (lua_type(L, 5) == LUA_TTABLE) {
    if (lua_getfield(L, 5, "origin") == LUA_TSTRING) {
      std::size_t olen = 0U;
      const char* s = lua_tolstring(L, -1, &olen);
      if (std::string_view(s != nullptr ? s : "", olen) == "top_left") {
        origin_top_left = true;
      }
    }
    lua_pop(L, 1);
  }

  char err_buf[160]{};
  bool ok = false;
  {
    ParsedDrawStyle st;
    ok = parse_canvas_draw_style(L, 5, sess->working_color_is_linear,
                                 /*default_fill_if_unspecified=*/true,
                                 /*is_line_primitive=*/false, st, err_buf, sizeof(err_buf));
    if (ok && (st.has_fill || st.has_stroke)) {
      const text::TextLayoutStyle tstyle =
          parse_dsl_text_style(L, 5, /*explicit_max_width=*/0.0F, /*default_auto_wrap=*/false);
      const auto layout = resolve_cached_text_layout(
          *sess, std::string_view(tptr != nullptr ? tptr : "", tlen), tstyle);
      if (layout) {
        execute_styled_draw(st, [&](const vector::VectorPaint& p) {
          emit_text_layout_to_builder(*layout, *builder, x, y, origin_top_left, p);
        });
      }
    }
  }
  if (!ok) {
    return luaL_error(L, "c:draw_text: %s", err_buf);
  }
  return 0;
}

void draw_scene_into_optional_rect(vector::VectorSceneBuilder& builder,
                                   const vector::VectorScene& scene,
                                   const std::optional<vector::VectorRect>& dst_rect) {
  if (!scene.valid()) {
    return;
  }
  if (!dst_rect.has_value()) {
    builder.draw_scene(scene, 0.0F, 0.0F);
    return;
  }
  const vector::VectorRect& r = *dst_rect;
  if (r.width <= 0.0F || r.height <= 0.0F || scene.width() <= 0.0F || scene.height() <= 0.0F) {
    return;
  }
  builder.save();
  builder.translate(r.x, r.y);
  builder.scale(r.width / scene.width(), r.height / scene.height());
  builder.draw_scene(scene, 0.0F, 0.0F);
  builder.restore();
}

int lua_ctx_draw_svg(lua_State* L) {
  LuaDslEvalSession* sess = nullptr;
  std::size_t slot_idx = 0U;
  vector::VectorSceneBuilder* builder = check_active_builder(L, 1, sess, slot_idx);

  std::optional<vector::VectorRect> dst_rect;
  if (!lua_isnoneornil(L, 3)) {
    vector::VectorRect r{};
    if (!read_dsl_rect(L, 3, r)) {
      return luaL_error(L, "c:draw_svg: 2nd argument must be a rect table {x, y, w, h}");
    }
    dst_rect = r;
  }

  if (const vector::VectorScene* ud_scene = try_get_vector_scene(L, 2); ud_scene != nullptr) {
    draw_scene_into_optional_rect(*builder, *ud_scene, dst_rect);
    return 0;
  }

  if (lua_type(L, 2) != LUA_TSTRING) {
    return luaL_error(L, "c:draw_svg: 1st argument must be a VectorScene or SVG XML string");
  }
  std::size_t xlen = 0U;
  const char* xptr = lua_tolstring(L, 2, &xlen);

  bool ok = false;
  {
    auto doc = vector::SvgDocument::parse(std::string_view(xptr != nullptr ? xptr : "", xlen));
    if (doc.has_value() && doc.value().valid()) {
      const vector::VectorRect eff_rect =
          dst_rect.value_or(vector::VectorRect{0.0F, 0.0F, doc.value().intrinsic_width(),
                                               doc.value().intrinsic_height()});
      builder->draw_svg(doc.value(), eff_rect);
      ok = true;
    }
  }
  if (!ok) {
    return luaL_error(L, "c:draw_svg: invalid SVG XML");
  }
  return 0;
}

int lua_ctx_draw_svg_asset(lua_State* L) {
  LuaDslEvalSession* sess = nullptr;
  std::size_t slot_idx = 0U;
  vector::VectorSceneBuilder* builder = check_active_builder(L, 1, sess, slot_idx);

  if (lua_type(L, 2) != LUA_TSTRING) {
    return luaL_error(L, "c:draw_svg_asset: 1st argument must be an asset relative path");
  }
  std::optional<vector::VectorRect> dst_rect;
  if (!lua_isnoneornil(L, 3)) {
    vector::VectorRect r{};
    if (!read_dsl_rect(L, 3, r)) {
      return luaL_error(L, "c:draw_svg_asset: 2nd argument must be a rect table {x, y, w, h}");
    }
    dst_rect = r;
  }

  std::size_t plen = 0U;
  const char* pptr = lua_tolstring(L, 2, &plen);
  char err_buf[256]{};
  bool ok = false;
  {
    std::string err;
    auto scene = load_package_svg_asset_scene(
        *sess, std::string_view(pptr != nullptr ? pptr : "", plen), &err);
    if (scene.has_value()) {
      draw_scene_into_optional_rect(*builder, scene.value(), dst_rect);
      ok = true;
    } else {
      std::snprintf(err_buf, sizeof(err_buf), "%s", err.c_str());
    }
  }
  if (!ok) {
    return luaL_error(L, "c:draw_svg_asset: %s", err_buf);
  }
  return 0;
}

int lua_ctx_draw_scene(lua_State* L) {
  LuaDslEvalSession* sess = nullptr;
  std::size_t slot_idx = 0U;
  vector::VectorSceneBuilder* builder = check_active_builder(L, 1, sess, slot_idx);

  const vector::VectorScene* sc = try_get_vector_scene(L, 2);
  if (sc == nullptr || !sc->valid()) {
    return luaL_error(L, "c:draw_scene: 1st argument must be a valid VectorScene");
  }

  if (lua_type(L, 3) == LUA_TTABLE) {
    vector::VectorRect r{};
    if (!read_dsl_rect(L, 3, r)) {
      return luaL_error(L, "c:draw_scene: invalid destination rect table");
    }
    draw_scene_into_optional_rect(*builder, *sc, r);
    return 0;
  }

  float x = 0.0F;
  float y = 0.0F;
  if (!lua_isnoneornil(L, 3) && !read_finite_float(L, 3, x)) {
    return luaL_error(L, "c:draw_scene: x must be a finite number");
  }
  if (!lua_isnoneornil(L, 4) && !read_finite_float(L, 4, y)) {
    return luaL_error(L, "c:draw_scene: y must be a finite number");
  }
  builder->draw_scene(*sc, x, y);
  return 0;
}

int lua_ctx_with_transform(lua_State* L) {
  LuaDslEvalSession* sess = nullptr;
  std::size_t slot_idx = 0U;
  vector::VectorSceneBuilder* builder = check_active_builder(L, 1, sess, slot_idx);

  if (lua_type(L, 2) != LUA_TTABLE || lua_type(L, 3) != LUA_TFUNCTION) {
    return luaL_error(L, "c:with_transform: expected (transform_table, callback_fn)");
  }

  auto read_opt_f = [&](const char* key, float& dst) -> bool {
    if (lua_getfield(L, 2, key) == LUA_TNIL) {
      lua_pop(L, 1);
      return true;
    }
    const bool ok = read_finite_float(L, -1, dst);
    lua_pop(L, 1);
    return ok;
  };

  float tx = 0.0F;
  float ty = 0.0F;
  float uniform_scale = 1.0F;
  if (!read_opt_f("x", tx) || !read_opt_f("y", ty) || !read_opt_f("scale", uniform_scale)) {
    return luaL_error(L, "c:with_transform: invalid x/y/scale");
  }
  float sx = uniform_scale;
  float sy = uniform_scale;
  float rot_deg = 0.0F;
  float skew_x_deg = 0.0F;
  float skew_y_deg = 0.0F;
  if (!read_opt_f("scale_x", sx) || !read_opt_f("scale_y", sy) || !read_opt_f("rotate", rot_deg) ||
      !read_opt_f("skew_x", skew_x_deg) || !read_opt_f("skew_y", skew_y_deg)) {
    return luaL_error(L, "c:with_transform: invalid scale_x/scale_y/rotate/skew");
  }

  float ax = 0.0F;
  float ay = 0.0F;
  if (lua_getfield(L, 2, "anchor") != LUA_TNIL) {
    if (lua_type(L, -1) != LUA_TTABLE) {
      lua_pop(L, 1);
      return luaL_error(L, "c:with_transform: 'anchor' must be {ax, ay}");
    }
    const int anc_idx = lua_gettop(L);
    if (lua_geti(L, anc_idx, 1) != LUA_TNIL) {
      const bool ok1 = read_finite_float(L, -1, ax);
      lua_pop(L, 1);
      lua_geti(L, anc_idx, 2);
      const bool ok2 = read_finite_float(L, -1, ay);
      lua_pop(L, 1);
      if (!ok1 || !ok2) {
        lua_pop(L, 1);
        return luaL_error(L, "c:with_transform: 'anchor' values must be finite numbers");
      }
    } else {
      lua_pop(L, 1);
      lua_getfield(L, anc_idx, "x");
      const bool ok1 = read_finite_float(L, -1, ax);
      lua_pop(L, 1);
      lua_getfield(L, anc_idx, "y");
      const bool ok2 = read_finite_float(L, -1, ay);
      lua_pop(L, 1);
      if (!ok1 || !ok2) {
        lua_pop(L, 1);
        return luaL_error(L, "c:with_transform: 'anchor' x/y must be finite numbers");
      }
    }
  }
  lua_pop(L, 1);

  builder->save();
  if (std::fabs(tx) > 1e-6F || std::fabs(ty) > 1e-6F) {
    builder->translate(tx, ty);
  }
  const bool has_anchor = (std::fabs(ax) > 1e-6F || std::fabs(ay) > 1e-6F);
  if (has_anchor) {
    builder->translate(ax, ay);
  }
  if (std::fabs(rot_deg) > 1e-6F) {
    builder->rotate_degrees(rot_deg);
  }
  if (std::fabs(skew_x_deg) > 1e-6F || std::fabs(skew_y_deg) > 1e-6F) {
    builder->skew(std::tan(skew_x_deg * kDegToRad), std::tan(skew_y_deg * kDegToRad));
  }
  if (std::fabs(sx - 1.0F) > 1e-6F || std::fabs(sy - 1.0F) > 1e-6F) {
    builder->scale(sx, sy);
  }
  if (has_anchor) {
    builder->translate(-ax, -ay);
  }

  lua_pushvalue(L, 3);
  const int rc = lua_pcall(L, 0, 0, 0);
  builder->restore();
  if (rc != LUA_OK) {
    return lua_error(L);
  }
  return 0;
}

int lua_ctx_with_clip(lua_State* L) {
  LuaDslEvalSession* sess = nullptr;
  std::size_t slot_idx = 0U;
  vector::VectorSceneBuilder* builder = check_active_builder(L, 1, sess, slot_idx);

  if (lua_type(L, 3) != LUA_TFUNCTION) {
    return luaL_error(L, "c:with_clip: 2nd argument must be a callback function");
  }

  bool anti_alias = true;
  if (lua_type(L, 4) == LUA_TBOOLEAN) {
    anti_alias = (lua_toboolean(L, 4) != 0);
  } else if (lua_type(L, 4) == LUA_TTABLE) {
    if (lua_getfield(L, 4, "anti_alias") == LUA_TBOOLEAN) {
      anti_alias = (lua_toboolean(L, -1) != 0);
    }
    lua_pop(L, 1);
  }

  if (const vector::VectorPath* clip_p = try_get_vector_path(L, 2); clip_p != nullptr) {
    builder->save();
    builder->clip_path(*clip_p, anti_alias);
  } else if (lua_type(L, 2) == LUA_TSTRING) {
    std::size_t plen = 0U;
    const char* pptr = lua_tolstring(L, 2, &plen);
    bool path_ok = false;
    {
      auto parsed = vector::VectorPath::from_svg_string(
          std::string_view(pptr != nullptr ? pptr : "", plen));
      if (parsed.has_value()) {
        builder->save();
        builder->clip_path(parsed.value(), anti_alias);
        path_ok = true;
      }
    }
    if (!path_ok) {
      return luaL_error(L, "c:with_clip: invalid SVG clip path string");
    }
  } else if (lua_type(L, 2) == LUA_TTABLE) {
    vector::VectorRect r{};
    if (!read_dsl_rect(L, 2, r)) {
      return luaL_error(L, "c:with_clip: invalid clip rect table");
    }
    float rx = 0.0F;
    float ry = 0.0F;
    bool has_rx = false;
    bool has_ry = false;
    if (lua_getfield(L, 2, "rx") != LUA_TNIL) {
      if (!read_finite_float(L, -1, rx)) {
        lua_pop(L, 1);
        return luaL_error(L, "c:with_clip: invalid 'rx'");
      }
      has_rx = true;
    }
    lua_pop(L, 1);
    if (lua_getfield(L, 2, "ry") != LUA_TNIL) {
      if (!read_finite_float(L, -1, ry)) {
        lua_pop(L, 1);
        return luaL_error(L, "c:with_clip: invalid 'ry'");
      }
      has_ry = true;
    }
    lua_pop(L, 1);
    if (!has_rx && !has_ry && lua_getfield(L, 2, "r") != LUA_TNIL) {
      if (!read_finite_float(L, -1, rx)) {
        lua_pop(L, 1);
        return luaL_error(L, "c:with_clip: invalid 'r'");
      }
      ry = rx;
      has_rx = has_ry = true;
    } else if (!has_rx && !has_ry) {
      lua_pop(L, 1);
    }
    if (has_rx && !has_ry) ry = rx;
    if (has_ry && !has_rx) rx = ry;

    builder->save();
    if (rx > 0.0F || ry > 0.0F) {
      builder->clip_round_rect(r, std::max(0.0F, rx), std::max(0.0F, ry), anti_alias);
    } else {
      builder->clip_rect(r, anti_alias);
    }
  } else {
    return luaL_error(L, "c:with_clip: 1st argument must be a rect table or canvas.path");
  }

  lua_pushvalue(L, 3);
  const int rc = lua_pcall(L, 0, 0, 0);
  builder->restore();
  if (rc != LUA_OK) {
    return lua_error(L);
  }
  return 0;
}

int lua_ctx_with_layer(lua_State* L) {
  LuaDslEvalSession* sess = nullptr;
  std::size_t slot_idx = 0U;
  vector::VectorSceneBuilder* builder = check_active_builder(L, 1, sess, slot_idx);

  if (lua_type(L, 2) != LUA_TTABLE || lua_type(L, 3) != LUA_TFUNCTION) {
    return luaL_error(L, "c:with_layer: expected (layer_opts_table, callback_fn)");
  }

  float opacity = 1.0F;
  if (lua_getfield(L, 2, "opacity") != LUA_TNIL) {
    if (!read_finite_float(L, -1, opacity)) {
      lua_pop(L, 1);
      return luaL_error(L, "c:with_layer: 'opacity' must be a finite number");
    }
  }
  lua_pop(L, 1);

  float blur = 0.0F;
  if (lua_getfield(L, 2, "blur") != LUA_TNIL) {
    if (!read_finite_float(L, -1, blur) || blur < 0.0F) {
      lua_pop(L, 1);
      return luaL_error(L, "c:with_layer: 'blur' must be a non-negative number");
    }
  }
  lua_pop(L, 1);

  core::BlendMode blend = core::BlendMode::source_over;
  if (lua_getfield(L, 2, "blend") != LUA_TNIL) {
    if (lua_type(L, -1) != LUA_TSTRING) {
      lua_pop(L, 1);
      return luaL_error(L, "c:with_layer: 'blend' must be a string");
    }
    std::size_t blen = 0U;
    const char* s = lua_tolstring(L, -1, &blen);
    const bool ok = parse_blend_mode_str(std::string_view(s != nullptr ? s : "", blen), blend);
    lua_pop(L, 1);
    if (!ok) {
      return luaL_error(L, "c:with_layer: unsupported blend mode");
    }
  } else {
    lua_pop(L, 1);
  }

  builder->save_layer(std::clamp(opacity, 0.0F, 1.0F), blend, blur);
  lua_pushvalue(L, 3);
  const int rc = lua_pcall(L, 0, 0, 0);
  builder->restore();
  if (rc != LUA_OK) {
    return lua_error(L);
  }
  return 0;
}

// ---- Userdata metatables & methods ---------------------------------------

int lua_vector_scene_gc(lua_State* L) {
  if (auto* ud = static_cast<VectorSceneUd*>(luaL_testudata(L, 1, kMtVectorScene))) {
    ud->~VectorSceneUd();
  }
  return 0;
}

int lua_vector_scene_width(lua_State* L) {
  auto* ud = static_cast<VectorSceneUd*>(luaL_checkudata(L, 1, kMtVectorScene));
  lua_pushnumber(L, static_cast<double>(ud->scene.width()));
  return 1;
}

int lua_vector_scene_height(lua_State* L) {
  auto* ud = static_cast<VectorSceneUd*>(luaL_checkudata(L, 1, kMtVectorScene));
  lua_pushnumber(L, static_cast<double>(ud->scene.height()));
  return 1;
}

int lua_vector_path_gc(lua_State* L) {
  if (auto* ud = static_cast<VectorPathUd*>(luaL_testudata(L, 1, kMtVectorPath))) {
    ud->~VectorPathUd();
  }
  return 0;
}

int lua_vector_path_length(lua_State* L) {
  auto* ud = static_cast<VectorPathUd*>(luaL_checkudata(L, 1, kMtVectorPath));
  lua_pushnumber(L, static_cast<double>(ud->path.total_length()));
  return 1;
}

int lua_vector_path_pos_tan(lua_State* L) {
  auto* ud = static_cast<VectorPathUd*>(luaL_checkudata(L, 1, kMtVectorPath));
  float p = 0.0F;
  if (!read_finite_float(L, 2, p)) {
    return luaL_error(L, "path:pos_tan: progress must be a finite number");
  }
  const auto pt = ud->path.pos_tan(p);
  if (!pt.has_value()) {
    lua_pushnumber(L, 0.0);
    lua_pushnumber(L, 0.0);
    lua_pushnumber(L, 0.0);
    return 3;
  }
  lua_pushnumber(L, static_cast<double>(pt->x));
  lua_pushnumber(L, static_cast<double>(pt->y));
  lua_pushnumber(L, static_cast<double>(pt->degrees));
  return 3;
}

int lua_vector_path_bounds(lua_State* L) {
  auto* ud = static_cast<VectorPathUd*>(luaL_checkudata(L, 1, kMtVectorPath));
  const vector::VectorRect b = ud->path.tight_bounds();
  lua_createtable(L, 0, 4);
  lua_pushnumber(L, static_cast<double>(b.x));
  lua_setfield(L, -2, "x");
  lua_pushnumber(L, static_cast<double>(b.y));
  lua_setfield(L, -2, "y");
  lua_pushnumber(L, static_cast<double>(b.width));
  lua_setfield(L, -2, "width");
  lua_pushnumber(L, static_cast<double>(b.height));
  lua_setfield(L, -2, "height");
  return 1;
}

int lua_vector_shader_gc(lua_State* L) {
  if (auto* ud = static_cast<VectorShaderUd*>(luaL_testudata(L, 1, kMtVectorShader))) {
    ud->~VectorShaderUd();
  }
  return 0;
}

int lua_vector_shader_with_transform(lua_State* L) {
  auto* ud = static_cast<VectorShaderUd*>(luaL_checkudata(L, 1, kMtVectorShader));
  if (lua_type(L, 2) != LUA_TTABLE) {
    return luaL_error(L, "shader:with_transform: expected transform table");
  }
  auto read_opt_f = [&](const char* key, float& dst) -> bool {
    if (lua_getfield(L, 2, key) == LUA_TNIL) {
      lua_pop(L, 1);
      return true;
    }
    const bool ok = read_finite_float(L, -1, dst);
    lua_pop(L, 1);
    return ok;
  };
  float tx = 0.0F;
  float ty = 0.0F;
  float sc = 1.0F;
  if (!read_opt_f("x", tx) || !read_opt_f("y", ty) || !read_opt_f("scale", sc)) {
    return luaL_error(L, "shader:with_transform: invalid x/y/scale");
  }
  float sx = sc;
  float sy = sc;
  float rot = 0.0F;
  if (!read_opt_f("scale_x", sx) || !read_opt_f("scale_y", sy) || !read_opt_f("rotate", rot)) {
    return luaL_error(L, "shader:with_transform: invalid scale_x/scale_y/rotate");
  }
  vector::VectorShader derived = ud->shader.with_local_transform(tx, ty, sx, sy, rot);
  if (!derived.valid()) {
    return luaL_error(L, "shader:with_transform: failed to derive transformed shader");
  }
  push_vector_shader(L, std::move(derived));
  return 1;
}

// ---- `canvas.*` top-level module functions -------------------------------

void resolve_default_canvas_size(const LuaDslEvalSession& sess, float& out_w,
                                 float& out_h) noexcept {
  if (sess.package != nullptr && sess.package->manifest.view_box.has_value() &&
      sess.package->manifest.view_box->valid()) {
    out_w = static_cast<float>(sess.package->manifest.view_box->width);
    out_h = static_cast<float>(sess.package->manifest.view_box->height);
    return;
  }
  out_w = (sess.sys != nullptr && sess.sys->width > 0.0F) ? sess.sys->width : 1920.0F;
  out_h = (sess.sys != nullptr && sess.sys->height > 0.0F) ? sess.sys->height : 1080.0F;
}

bool record_canvas_with_callback(lua_State* L, LuaDslEvalSession& sess, float w, float h,
                                 int fn_idx, vector::VectorScene& out_scene) {
  const int abs_fn = lua_absindex(L, fn_idx);
  const std::size_t slot_idx = sess.builders.size();
  sess.builders.push_back(LuaDslBuilderSlot{
      .builder = std::make_unique<vector::VectorSceneBuilder>(w, h),
      .width = w,
      .height = h,
      .active = true,
  });

  auto* ud = static_cast<CanvasCtxUd*>(lua_newuserdatauv(L, sizeof(CanvasCtxUd), 0));
  ud->session_token = sess.session_token;
  ud->slot_index = slot_idx;
  luaL_setmetatable(L, kMtCanvasCtx);

  lua_pushvalue(L, abs_fn);
  lua_pushvalue(L, -2);  // push CanvasCtxUd
  lua_remove(L, -3);     // remove original CanvasCtxUd below fn
  const int rc = lua_pcall(L, 1, 0, 0);
  sess.builders[slot_idx].active = false;
  if (rc != LUA_OK) {
    sess.builders[slot_idx].builder.reset();
    lua_error(L);
    return false;
  }

  out_scene = sess.builders[slot_idx].builder->finish();
  sess.builders[slot_idx].builder.reset();
  return out_scene.valid();
}

int lua_canvas_render(lua_State* L) {
  notify_canvas_dsl_used(L);
  LuaDslEvalSession* sess = get_active_session(L);
  if (sess == nullptr) {
    return luaL_error(L, "canvas.render: inactive evaluation session");
  }

  float w = 0.0F;
  float h = 0.0F;
  int fn_idx = 1;
  if (lua_type(L, 1) == LUA_TFUNCTION) {
    resolve_default_canvas_size(*sess, w, h);
    fn_idx = 1;
  } else {
    if (!read_finite_float(L, 1, w) || !read_finite_float(L, 2, h) || w <= 0.0F || h <= 0.0F ||
        w > kMaxCanvasDim || h > kMaxCanvasDim || lua_type(L, 3) != LUA_TFUNCTION) {
      return luaL_error(
          L, "canvas.render: expected (fn) or (width, height, fn) with dimensions in (0, 16384]");
    }
    fn_idx = 3;
  }

  vector::VectorScene scene;
  if (!record_canvas_with_callback(L, *sess, w, h, fn_idx, scene)) {
    return luaL_error(L, "canvas.render: failed to finalize VectorScene");
  }
  push_vector_scene(L, std::move(scene));
  return 1;
}

int lua_canvas_cache(lua_State* L) {
  notify_canvas_dsl_used(L);
  LuaDslEvalSession* sess = get_active_session(L);
  if (sess == nullptr || sess->caches == nullptr) {
    return luaL_error(L, "canvas.cache: inactive evaluation session");
  }
  if (lua_type(L, 1) != LUA_TSTRING) {
    return luaL_error(L, "canvas.cache: 1st argument 'key' must be a string");
  }

  float w = 0.0F;
  float h = 0.0F;
  int fn_idx = 4;
  if (lua_type(L, 2) == LUA_TFUNCTION) {
    resolve_default_canvas_size(*sess, w, h);
    fn_idx = 2;
  } else {
    if (!read_finite_float(L, 2, w) || !read_finite_float(L, 3, h) || w <= 0.0F || h <= 0.0F ||
        w > kMaxCanvasDim || h > kMaxCanvasDim || lua_type(L, 4) != LUA_TFUNCTION) {
      return luaL_error(L, "canvas.cache: expected (key, width, height, fn)");
    }
    fn_idx = 4;
  }

  std::size_t klen = 0U;
  const char* kptr = lua_tolstring(L, 1, &klen);
  char dim_tag[64]{};
  std::snprintf(dim_tag, sizeof(dim_tag), ":%.2fx%.2f", static_cast<double>(w),
                static_cast<double>(h));

  {
    std::string full_key;
    full_key.reserve(sess->package_cache_key.size() + klen + 32U);
    full_key.append(sess->package_cache_key);
    full_key.append("\0canvas:", 8U);
    full_key.append(kptr != nullptr ? kptr : "", klen);
    full_key.append(dim_tag);
    if (const vector::VectorScene* hit = sess->caches->find_vector_scene(full_key);
        hit != nullptr && hit->valid()) {
      push_vector_scene(L, *hit);
      return 1;
    }
  }

  vector::VectorScene built;
  if (!record_canvas_with_callback(L, *sess, w, h, fn_idx, built)) {
    return luaL_error(L, "canvas.cache: failed to finalize cached VectorScene");
  }

  {
    std::string full_key;
    full_key.reserve(sess->package_cache_key.size() + klen + 32U);
    full_key.append(sess->package_cache_key);
    full_key.append("\0canvas:", 8U);
    full_key.append(kptr != nullptr ? kptr : "", klen);
    full_key.append(dim_tag);
    sess->caches->put_vector_scene(std::move(full_key), built);
  }
  push_vector_scene(L, std::move(built));
  return 1;
}

int lua_canvas_path(lua_State* L) {
  if (lua_type(L, 1) != LUA_TSTRING) {
    return luaL_error(L, "canvas.path: expected SVG path 'd' string");
  }
  std::size_t dlen = 0U;
  const char* dptr = lua_tolstring(L, 1, &dlen);
  vector::VectorPath path;
  bool ok = false;
  {
    auto parsed = vector::VectorPath::from_svg_string(
        std::string_view(dptr != nullptr ? dptr : "", dlen));
    if (parsed.has_value()) {
      path = std::move(parsed.value());
      ok = true;
    }
  }
  if (!ok) {
    return luaL_error(L, "canvas.path: invalid SVG path 'd' syntax");
  }
  push_vector_path(L, std::move(path));
  return 1;
}

int lua_canvas_shader(lua_State* L) {
  if (lua_type(L, 1) != LUA_TSTRING) {
    return luaL_error(L, "canvas.shader: 1st argument must be an SkSL shader source string");
  }
  if (!lua_isnoneornil(L, 2) && lua_type(L, 2) != LUA_TTABLE) {
    return luaL_error(L, "canvas.shader: 2nd argument 'uniforms' must be a table");
  }
  if (!lua_isnoneornil(L, 3) && lua_type(L, 3) != LUA_TTABLE) {
    return luaL_error(L, "canvas.shader: 3rd argument 'children' must be a table");
  }

  std::size_t slen = 0U;
  const char* sptr = lua_tolstring(L, 1, &slen);

  char err_buf[384]{};
  vector::VectorShader built_shader;
  bool ok = false;
  {
    std::vector<vector::VectorSkslUniformValue> uniforms;
    std::vector<vector::VectorSkslChildBinding> children;
    bool parse_ok = true;

    if (!lua_isnoneornil(L, 2)) {
      push_iterable_table_view(L, 2);
      const int u_view = lua_gettop(L);
      lua_pushnil(L);
      while (lua_next(L, u_view) != 0) {
        if (lua_type(L, -2) != LUA_TSTRING) {
          lua_pop(L, 2);
          std::snprintf(err_buf, sizeof(err_buf), "uniform names must be strings");
          parse_ok = false;
          break;
        }
        std::size_t klen = 0U;
        const char* kptr = lua_tolstring(L, -2, &klen);
        const std::string uname(kptr != nullptr ? kptr : "", klen);

        if (const vector::VectorShader* child_sh = try_get_vector_shader(L, -1);
            child_sh != nullptr) {
          children.push_back(vector::VectorSkslChildBinding{uname, *child_sh});
          lua_pop(L, 1);
          continue;
        }

        vector::VectorSkslUniformValue uval;
        uval.name = uname;
        const int vt = lua_type(L, -1);
        if (vt == LUA_TNUMBER) {
          float fv = 0.0F;
          if (!read_finite_float(L, -1, fv)) {
            lua_pop(L, 2);
            std::snprintf(err_buf, sizeof(err_buf), "non-finite value for uniform '%s'",
                          uname.c_str());
            parse_ok = false;
            break;
          }
          uval.floats.push_back(fv);
          if (lua_isinteger(L, -1) != 0) {
            const lua_Integer iv = lua_tointeger(L, -1);
            if (iv >= std::numeric_limits<std::int32_t>::min() &&
                iv <= std::numeric_limits<std::int32_t>::max()) {
              uval.ints.push_back(static_cast<std::int32_t>(iv));
            }
          }
        } else if (vt == LUA_TBOOLEAN) {
          const int bv = (lua_toboolean(L, -1) != 0) ? 1 : 0;
          uval.floats.push_back(static_cast<float>(bv));
          uval.ints.push_back(bv);
        } else if (vt == LUA_TSTRING) {
          vector::VectorColor4f srgb_col{};
          std::size_t clen = 0U;
          const char* cptr = lua_tolstring(L, -1, &clen);
          if (!parse_hex_color_srgb(std::string_view(cptr != nullptr ? cptr : "", clen),
                                    srgb_col)) {
            lua_pop(L, 2);
            std::snprintf(err_buf, sizeof(err_buf),
                          "invalid hex color string for uniform '%s'", uname.c_str());
            parse_ok = false;
            break;
          }
          uval.floats = {srgb_col.r, srgb_col.g, srgb_col.b, srgb_col.a};
          uval.is_srgb_color = true;
        } else if (vt == LUA_TTABLE) {
          const int arr_idx = lua_gettop(L);
          const lua_Integer alen = luaL_len(L, arr_idx);
          if (alen > 0) {
            if (alen > 256) {
              lua_pop(L, 2);
              std::snprintf(err_buf, sizeof(err_buf), "uniform '%s' array too large",
                            uname.c_str());
              parse_ok = false;
              break;
            }
            bool all_int = true;
            for (lua_Integer i = 1; i <= alen; ++i) {
              lua_geti(L, arr_idx, i);
              float fv = 0.0F;
              if (!read_finite_float(L, -1, fv)) {
                lua_pop(L, 3);
                std::snprintf(err_buf, sizeof(err_buf),
                              "uniform '%s' array contains non-numeric element", uname.c_str());
                parse_ok = false;
                break;
              }
              uval.floats.push_back(fv);
              if (lua_isinteger(L, -1) != 0) {
                const lua_Integer iv = lua_tointeger(L, -1);
                if (iv >= std::numeric_limits<std::int32_t>::min() &&
                    iv <= std::numeric_limits<std::int32_t>::max()) {
                  uval.ints.push_back(static_cast<std::int32_t>(iv));
                } else {
                  all_int = false;
                }
              } else {
                all_int = false;
              }
              lua_pop(L, 1);
            }
            if (!parse_ok) break;
            if (!all_int) {
              uval.ints.clear();
            }
          } else {
            // Try named {x, y [, z [, w]]} or {r, g, b [, a]}
            static constexpr const char* kXyzw[4] = {"x", "y", "z", "w"};
            static constexpr const char* kRgba[4] = {"r", "g", "b", "a"};
            auto try_named_vec = [&](const char* const* keys) -> bool {
              uval.floats.clear();
              for (int c = 0; c < 4; ++c) {
                if (lua_getfield(L, arr_idx, keys[c]) == LUA_TNIL) {
                  lua_pop(L, 1);
                  break;
                }
                float fv = 0.0F;
                const bool ok_f = read_finite_float(L, -1, fv);
                lua_pop(L, 1);
                if (!ok_f) return false;
                uval.floats.push_back(fv);
              }
              return uval.floats.size() >= 2U;
            };
            if (!try_named_vec(kXyzw) && !try_named_vec(kRgba)) {
              lua_pop(L, 2);
              std::snprintf(err_buf, sizeof(err_buf),
                            "uniform '%s' table must be a numeric vector/array", uname.c_str());
              parse_ok = false;
              break;
            }
          }
        } else {
          lua_pop(L, 2);
          std::snprintf(err_buf, sizeof(err_buf), "unsupported value type for uniform '%s'",
                        uname.c_str());
          parse_ok = false;
          break;
        }

        uniforms.push_back(std::move(uval));
        lua_pop(L, 1);
      }
      lua_pop(L, 1);  // pop u_view
    }

    if (parse_ok && !lua_isnoneornil(L, 3)) {
      push_iterable_table_view(L, 3);
      const int c_view = lua_gettop(L);
      lua_pushnil(L);
      while (lua_next(L, c_view) != 0) {
        if (lua_type(L, -2) != LUA_TSTRING) {
          lua_pop(L, 2);
          std::snprintf(err_buf, sizeof(err_buf), "child shader names must be strings");
          parse_ok = false;
          break;
        }
        const vector::VectorShader* child_sh = try_get_vector_shader(L, -1);
        if (child_sh == nullptr || !child_sh->valid()) {
          lua_pop(L, 2);
          std::snprintf(err_buf, sizeof(err_buf),
                        "children table values must be valid canvas shader brushes");
          parse_ok = false;
          break;
        }
        std::size_t klen = 0U;
        const char* kptr = lua_tolstring(L, -2, &klen);
        children.push_back(vector::VectorSkslChildBinding{
            std::string(kptr != nullptr ? kptr : "", klen), *child_sh});
        lua_pop(L, 1);
      }
      lua_pop(L, 1);  // pop c_view
    }

    if (parse_ok) {
      std::string sksl_err;
      auto res = vector::VectorShader::make_runtime_sksl(
          std::string_view(sptr != nullptr ? sptr : "", slen), uniforms, children, &sksl_err);
      if (res.has_value()) {
        built_shader = std::move(res.value());
        ok = true;
      } else {
        std::snprintf(err_buf, sizeof(err_buf), "%s", sksl_err.c_str());
      }
    }
  }

  if (!ok) {
    return luaL_error(L, "canvas.shader: %s", err_buf);
  }
  push_vector_shader(L, std::move(built_shader));
  return 1;
}

int lua_canvas_noise(lua_State* L) {
  vector::VectorNoiseOptions opts;
  if (!lua_isnoneornil(L, 1)) {
    if (lua_type(L, 1) != LUA_TTABLE) {
      return luaL_error(L, "canvas.noise: options must be a table");
    }
    if (lua_getfield(L, 1, "kind") != LUA_TNIL) {
      if (lua_type(L, -1) != LUA_TSTRING) {
        lua_pop(L, 1);
        return luaL_error(L, "canvas.noise: 'kind' must be 'fractal' or 'turbulence'");
      }
      std::size_t klen = 0U;
      const char* s = lua_tolstring(L, -1, &klen);
      const std::string_view sv(s != nullptr ? s : "", klen);
      lua_pop(L, 1);
      if (sv == "fractal") {
        opts.kind = vector::VectorNoiseKind::fractal;
      } else if (sv == "turbulence") {
        opts.kind = vector::VectorNoiseKind::turbulence;
      } else {
        return luaL_error(L, "canvas.noise: unknown 'kind' (expected 'fractal' or 'turbulence')");
      }
    } else {
      lua_pop(L, 1);
    }

    auto read_opt_f = [&](const char* key, float& dst) -> bool {
      if (lua_getfield(L, 1, key) == LUA_TNIL) {
        lua_pop(L, 1);
        return true;
      }
      const bool ok = read_finite_float(L, -1, dst);
      lua_pop(L, 1);
      return ok;
    };

    float base_freq = -1.0F;
    if (!read_opt_f("freq", base_freq)) {
      return luaL_error(L, "canvas.noise: 'freq' must be a finite number");
    }
    if (base_freq >= 0.0F) {
      opts.freq_x = base_freq;
      opts.freq_y = base_freq;
    }
    if (!read_opt_f("freq_x", opts.freq_x) || !read_opt_f("freq_y", opts.freq_y) ||
        opts.freq_x < 0.0F || opts.freq_y < 0.0F || !read_opt_f("seed", opts.seed)) {
      return luaL_error(L, "canvas.noise: invalid freq_x/freq_y/seed");
    }

    float oct_f = static_cast<float>(opts.octaves);
    if (!read_opt_f("octaves", oct_f)) {
      return luaL_error(L, "canvas.noise: 'octaves' must be a finite number");
    }
    opts.octaves = std::clamp(static_cast<int>(std::lround(oct_f)), 1, 16);

    float tw_f = 0.0F;
    float th_f = 0.0F;
    if (!read_opt_f("tile_w", tw_f) || !read_opt_f("tile_h", th_f)) {
      return luaL_error(L, "canvas.noise: invalid tile_w/tile_h");
    }
    opts.tile_width = std::max(0, static_cast<int>(std::lround(tw_f)));
    opts.tile_height = std::max(0, static_cast<int>(std::lround(th_f)));

    if (lua_getfield(L, 1, "tile_size") != LUA_TNIL) {
      if (lua_type(L, -1) == LUA_TNUMBER) {
        float tsz = 0.0F;
        if (!read_finite_float(L, -1, tsz)) {
          lua_pop(L, 1);
          return luaL_error(L, "canvas.noise: invalid 'tile_size'");
        }
        opts.tile_width = std::max(0, static_cast<int>(std::lround(tsz)));
        opts.tile_height = opts.tile_width;
      } else if (lua_type(L, -1) == LUA_TTABLE) {
        const int ts_idx = lua_gettop(L);
        float w_v = 0.0F;
        float h_v = 0.0F;
        lua_geti(L, ts_idx, 1);
        const bool ok1 = read_finite_float(L, -1, w_v);
        lua_pop(L, 1);
        lua_geti(L, ts_idx, 2);
        const bool ok2 = read_finite_float(L, -1, h_v);
        lua_pop(L, 1);
        if (!ok1 || !ok2) {
          lua_pop(L, 1);
          return luaL_error(L, "canvas.noise: 'tile_size' table must be {w, h}");
        }
        opts.tile_width = std::max(0, static_cast<int>(std::lround(w_v)));
        opts.tile_height = std::max(0, static_cast<int>(std::lround(h_v)));
      }
    }
    lua_pop(L, 1);
  }

  vector::VectorShader sh = vector::VectorShader::make_noise(opts);
  if (!sh.valid()) {
    return luaL_error(L, "canvas.noise: failed to build Perlin noise shader");
  }
  push_vector_shader(L, std::move(sh));
  return 1;
}

bool parse_gradient_stops_lua(lua_State* L, int stops_idx, bool working_color_is_linear,
                              std::vector<vector::VectorGradientStop>& out_stops, char* err_buf,
                              std::size_t err_cap) {
  if (lua_type(L, stops_idx) != LUA_TTABLE) {
    std::snprintf(err_buf, err_cap, "gradient 'stops' must be an array table");
    return false;
  }
  const int abs_idx = lua_absindex(L, stops_idx);
  const lua_Integer n = luaL_len(L, abs_idx);
  if (n < 2 || n > 256) {
    std::snprintf(err_buf, err_cap, "gradient 'stops' must contain between 2 and 256 entries");
    return false;
  }
  out_stops.clear();
  out_stops.reserve(static_cast<std::size_t>(n));
  for (lua_Integer i = 1; i <= n; ++i) {
    if (lua_geti(L, abs_idx, i) != LUA_TTABLE) {
      lua_pop(L, 1);
      std::snprintf(err_buf, err_cap, "each gradient stop must be {offset, color}");
      return false;
    }
    const int st_idx = lua_gettop(L);
    vector::VectorGradientStop stop{};

    int pos_t = lua_geti(L, st_idx, 1);
    if (pos_t == LUA_TNIL) {
      lua_pop(L, 1);
      pos_t = lua_getfield(L, st_idx, "offset");
    }
    const bool ok_off = read_finite_float(L, -1, stop.offset);
    lua_pop(L, 1);
    if (!ok_off) {
      lua_pop(L, 1);
      std::snprintf(err_buf, err_cap, "gradient stop #%d has invalid offset", static_cast<int>(i));
      return false;
    }

    int col_t = lua_geti(L, st_idx, 2);
    if (col_t == LUA_TNIL) {
      lua_pop(L, 1);
      col_t = lua_getfield(L, st_idx, "color");
    }
    bool is_none = false;
    const bool ok_col = parse_dsl_color(L, -1, working_color_is_linear, stop.color, nullptr, &is_none);
    lua_pop(L, 2);  // pop color and stop table
    if (!ok_col) {
      std::snprintf(err_buf, err_cap, "gradient stop #%d has invalid color", static_cast<int>(i));
      return false;
    }
    if (is_none) {
      stop.color = vector::VectorColor4f{0.0F, 0.0F, 0.0F, 0.0F};
    }
    out_stops.push_back(stop);
  }
  return true;
}

bool parse_gradient_tile_opt(lua_State* L, int opts_idx, vector::VectorTileMode& out_tile,
                             float* out_start_angle = nullptr, float* out_end_angle = nullptr) {
  if (lua_isnoneornil(L, opts_idx)) {
    return true;
  }
  if (lua_type(L, opts_idx) != LUA_TTABLE) {
    return false;
  }
  const int abs_idx = lua_absindex(L, opts_idx);
  if (lua_getfield(L, abs_idx, "tile") != LUA_TNIL) {
    if (lua_type(L, -1) != LUA_TSTRING) {
      lua_pop(L, 1);
      return false;
    }
    std::size_t tlen = 0U;
    const char* s = lua_tolstring(L, -1, &tlen);
    const bool ok = parse_tile_mode_str(std::string_view(s != nullptr ? s : "", tlen), out_tile);
    lua_pop(L, 1);
    if (!ok) return false;
  } else {
    lua_pop(L, 1);
  }

  if (out_start_angle != nullptr) {
    if (lua_getfield(L, abs_idx, "start_angle") != LUA_TNIL) {
      const bool ok = read_finite_float(L, -1, *out_start_angle);
      lua_pop(L, 1);
      if (!ok) return false;
    } else {
      lua_pop(L, 1);
    }
  }
  if (out_end_angle != nullptr) {
    if (lua_getfield(L, abs_idx, "end_angle") != LUA_TNIL) {
      const bool ok = read_finite_float(L, -1, *out_end_angle);
      lua_pop(L, 1);
      if (!ok) return false;
    } else {
      lua_pop(L, 1);
    }
  }
  return true;
}

int lua_canvas_linear_gradient(lua_State* L) {
  float x0 = 0.0F;
  float y0 = 0.0F;
  float x1 = 0.0F;
  float y1 = 0.0F;
  if (!read_finite_float(L, 1, x0) || !read_finite_float(L, 2, y0) ||
      !read_finite_float(L, 3, x1) || !read_finite_float(L, 4, y1)) {
    return luaL_error(L, "canvas.linear_gradient: expected (x0, y0, x1, y1, stops [, opts])");
  }

  const LuaDslEvalSession* sess = get_active_session(L);
  const bool linear_cs = (sess == nullptr) ? true : sess->working_color_is_linear;

  vector::VectorTileMode tile = vector::VectorTileMode::clamp;
  if (!parse_gradient_tile_opt(L, 6, tile)) {
    return luaL_error(L, "canvas.linear_gradient: invalid 'opts' table");
  }

  char err_buf[160]{};
  vector::VectorShader sh;
  bool ok = false;
  {
    vector::VectorLinearGradient grad;
    grad.x0 = x0;
    grad.y0 = y0;
    grad.x1 = x1;
    grad.y1 = y1;
    if (parse_gradient_stops_lua(L, 5, linear_cs, grad.stops, err_buf, sizeof(err_buf))) {
      sh = vector::VectorShader::make_linear_gradient(grad, tile, /*colors_are_linear=*/true);
      ok = sh.valid();
      if (!ok) {
        std::snprintf(err_buf, sizeof(err_buf), "failed to construct linear gradient");
      }
    }
  }
  if (!ok) {
    return luaL_error(L, "canvas.linear_gradient: %s", err_buf);
  }
  push_vector_shader(L, std::move(sh));
  return 1;
}

int lua_canvas_radial_gradient(lua_State* L) {
  float cx = 0.0F;
  float cy = 0.0F;
  float r = 0.0F;
  if (!read_finite_float(L, 1, cx) || !read_finite_float(L, 2, cy) ||
      !read_finite_float(L, 3, r) || r <= 0.0F) {
    return luaL_error(L, "canvas.radial_gradient: expected (cx, cy, r > 0, stops [, opts])");
  }

  const LuaDslEvalSession* sess = get_active_session(L);
  const bool linear_cs = (sess == nullptr) ? true : sess->working_color_is_linear;

  vector::VectorTileMode tile = vector::VectorTileMode::clamp;
  if (!parse_gradient_tile_opt(L, 5, tile)) {
    return luaL_error(L, "canvas.radial_gradient: invalid 'opts' table");
  }

  char err_buf[160]{};
  vector::VectorShader sh;
  bool ok = false;
  {
    vector::VectorRadialGradient grad;
    grad.cx = cx;
    grad.cy = cy;
    grad.radius = r;
    grad.tile_mode = tile;
    grad.colors_are_linear = true;
    if (parse_gradient_stops_lua(L, 4, linear_cs, grad.stops, err_buf, sizeof(err_buf))) {
      sh = vector::VectorShader::make_radial_gradient(grad);
      ok = sh.valid();
      if (!ok) {
        std::snprintf(err_buf, sizeof(err_buf), "failed to construct radial gradient");
      }
    }
  }
  if (!ok) {
    return luaL_error(L, "canvas.radial_gradient: %s", err_buf);
  }
  push_vector_shader(L, std::move(sh));
  return 1;
}

int lua_canvas_sweep_gradient(lua_State* L) {
  float cx = 0.0F;
  float cy = 0.0F;
  if (!read_finite_float(L, 1, cx) || !read_finite_float(L, 2, cy)) {
    return luaL_error(L, "canvas.sweep_gradient: expected (cx, cy, stops [, opts])");
  }

  const LuaDslEvalSession* sess = get_active_session(L);
  const bool linear_cs = (sess == nullptr) ? true : sess->working_color_is_linear;

  vector::VectorTileMode tile = vector::VectorTileMode::clamp;
  float start_deg = 0.0F;
  float end_deg = 360.0F;
  if (!parse_gradient_tile_opt(L, 4, tile, &start_deg, &end_deg) || end_deg <= start_deg) {
    return luaL_error(L, "canvas.sweep_gradient: invalid 'opts' (end_angle must exceed start_angle)");
  }

  char err_buf[160]{};
  vector::VectorShader sh;
  bool ok = false;
  {
    vector::VectorSweepGradient grad;
    grad.cx = cx;
    grad.cy = cy;
    grad.start_angle_deg = start_deg;
    grad.end_angle_deg = end_deg;
    grad.tile_mode = tile;
    grad.colors_are_linear = true;
    if (parse_gradient_stops_lua(L, 3, linear_cs, grad.stops, err_buf, sizeof(err_buf))) {
      sh = vector::VectorShader::make_sweep_gradient(grad);
      ok = sh.valid();
      if (!ok) {
        std::snprintf(err_buf, sizeof(err_buf), "failed to construct sweep gradient");
      }
    }
  }
  if (!ok) {
    return luaL_error(L, "canvas.sweep_gradient: %s", err_buf);
  }
  push_vector_shader(L, std::move(sh));
  return 1;
}

}  // namespace

// ---- Shared DSL utilities declared in lua_dsl_internal.hpp ---------------

bool read_finite_number(lua_State* L, int idx, double& out) noexcept {
  if (lua_type(L, idx) != LUA_TNUMBER) {
    return false;
  }
  const double v = static_cast<double>(lua_tonumber(L, idx));
  if (!std::isfinite(v)) {
    return false;
  }
  out = v;
  return true;
}

bool read_finite_float(lua_State* L, int idx, float& out) noexcept {
  double d = 0.0;
  if (!read_finite_number(L, idx, d)) {
    return false;
  }
  const auto f = core::try_double_to_float(d);
  if (!f.has_value()) {
    return false;
  }
  out = *f;
  return true;
}

bool parse_dsl_color(lua_State* L, int idx, bool convert_srgb_hex_to_linear,
                     vector::VectorColor4f& out, bool* out_was_srgb_hex, bool* out_is_none) {
  if (out_was_srgb_hex != nullptr) {
    *out_was_srgb_hex = false;
  }
  if (out_is_none != nullptr) {
    *out_is_none = false;
  }

  const int t = lua_type(L, idx);
  if (t == LUA_TSTRING) {
    std::size_t slen = 0U;
    const char* s = lua_tolstring(L, idx, &slen);
    const std::string_view sv(s != nullptr ? s : "", slen);
    if (sv == "none") {
      if (out_is_none != nullptr) {
        *out_is_none = true;
      }
      out = vector::VectorColor4f{0.0F, 0.0F, 0.0F, 0.0F};
      return true;
    }
    if (sv == "transparent") {
      out = vector::VectorColor4f{0.0F, 0.0F, 0.0F, 0.0F};
      return true;
    }
    vector::VectorColor4f srgb{};
    if (!parse_hex_color_srgb(sv, srgb)) {
      return false;
    }
    if (out_was_srgb_hex != nullptr) {
      *out_was_srgb_hex = true;
    }
    if (convert_srgb_hex_to_linear) {
      out.r = core::color_math::srgb_to_linear(srgb.r);
      out.g = core::color_math::srgb_to_linear(srgb.g);
      out.b = core::color_math::srgb_to_linear(srgb.b);
      out.a = srgb.a;
    } else {
      out = srgb;
    }
    return true;
  }

  if (t == LUA_TTABLE) {
    const int abs_idx = lua_absindex(L, idx);
    // 1-based sequence {r, g, b [, a]} (preserves > 1.0 HDR float energy!)
    if (lua_geti(L, abs_idx, 1) != LUA_TNIL) {
      float r = 0.0F;
      float g = 0.0F;
      float b = 0.0F;
      float a = 1.0F;
      const bool ok_r = read_finite_float(L, -1, r);
      lua_pop(L, 1);
      if (!ok_r) return false;
      lua_geti(L, abs_idx, 2);
      const bool ok_g = read_finite_float(L, -1, g);
      lua_pop(L, 1);
      lua_geti(L, abs_idx, 3);
      const bool ok_b = read_finite_float(L, -1, b);
      lua_pop(L, 1);
      if (!ok_g || !ok_b) return false;
      if (lua_geti(L, abs_idx, 4) != LUA_TNIL) {
        if (!read_finite_float(L, -1, a)) {
          lua_pop(L, 1);
          return false;
        }
      }
      lua_pop(L, 1);
      out = vector::VectorColor4f{r, g, b, std::clamp(a, 0.0F, 1.0F)};
      return true;
    }
    lua_pop(L, 1);

    // Named {r = ..., g = ..., b = ... [, a = ...]}
    float r = 0.0F;
    float g = 0.0F;
    float b = 0.0F;
    float a = 1.0F;
    lua_getfield(L, abs_idx, "r");
    const bool ok_r = read_finite_float(L, -1, r);
    lua_pop(L, 1);
    lua_getfield(L, abs_idx, "g");
    const bool ok_g = read_finite_float(L, -1, g);
    lua_pop(L, 1);
    lua_getfield(L, abs_idx, "b");
    const bool ok_b = read_finite_float(L, -1, b);
    lua_pop(L, 1);
    if (!ok_r || !ok_g || !ok_b) return false;
    if (lua_getfield(L, abs_idx, "a") != LUA_TNIL) {
      if (!read_finite_float(L, -1, a)) {
        lua_pop(L, 1);
        return false;
      }
    }
    lua_pop(L, 1);
    out = vector::VectorColor4f{r, g, b, std::clamp(a, 0.0F, 1.0F)};
    return true;
  }

  return false;
}

void register_dsl_userdata_metatables(lua_State* L) {
  // 1. VectorScene userdata metatable
  luaL_newmetatable(L, kMtVectorScene);
  lua_pushcfunction(L, &lua_vector_scene_gc);
  lua_setfield(L, -2, "__gc");
  lua_pushcfunction(L, &readonly_table_newindex);
  lua_setfield(L, -2, "__newindex");
  lua_pushboolean(L, 0);
  lua_setfield(L, -2, "__metatable");
  lua_createtable(L, 0, 2);
  lua_pushcfunction(L, &lua_vector_scene_width);
  lua_setfield(L, -2, "width");
  lua_pushcfunction(L, &lua_vector_scene_height);
  lua_setfield(L, -2, "height");
  push_readonly_proxy(L, -1);
  lua_setfield(L, -3, "__index");
  lua_pop(L, 2);

  // 2. VectorPath userdata metatable
  luaL_newmetatable(L, kMtVectorPath);
  lua_pushcfunction(L, &lua_vector_path_gc);
  lua_setfield(L, -2, "__gc");
  lua_pushcfunction(L, &readonly_table_newindex);
  lua_setfield(L, -2, "__newindex");
  lua_pushboolean(L, 0);
  lua_setfield(L, -2, "__metatable");
  lua_createtable(L, 0, 3);
  lua_pushcfunction(L, &lua_vector_path_length);
  lua_setfield(L, -2, "length");
  lua_pushcfunction(L, &lua_vector_path_pos_tan);
  lua_setfield(L, -2, "pos_tan");
  lua_pushcfunction(L, &lua_vector_path_bounds);
  lua_setfield(L, -2, "bounds");
  push_readonly_proxy(L, -1);
  lua_setfield(L, -3, "__index");
  lua_pop(L, 2);

  // 3. VectorShader userdata metatable
  luaL_newmetatable(L, kMtVectorShader);
  lua_pushcfunction(L, &lua_vector_shader_gc);
  lua_setfield(L, -2, "__gc");
  lua_pushcfunction(L, &readonly_table_newindex);
  lua_setfield(L, -2, "__newindex");
  lua_pushboolean(L, 0);
  lua_setfield(L, -2, "__metatable");
  lua_createtable(L, 0, 1);
  lua_pushcfunction(L, &lua_vector_shader_with_transform);
  lua_setfield(L, -2, "with_transform");
  push_readonly_proxy(L, -1);
  lua_setfield(L, -3, "__index");
  lua_pop(L, 2);

  // 4. CanvasCtx userdata metatable
  luaL_newmetatable(L, kMtCanvasCtx);
  lua_pushcfunction(L, &readonly_table_newindex);
  lua_setfield(L, -2, "__newindex");
  lua_pushboolean(L, 0);
  lua_setfield(L, -2, "__metatable");
  lua_createtable(L, 0, 14);
  lua_pushcfunction(L, &lua_ctx_clear);
  lua_setfield(L, -2, "clear");
  lua_pushcfunction(L, &lua_ctx_draw_rect);
  lua_setfield(L, -2, "draw_rect");
  lua_pushcfunction(L, &lua_ctx_draw_rrect);
  lua_setfield(L, -2, "draw_rrect");
  lua_pushcfunction(L, &lua_ctx_draw_circle);
  lua_setfield(L, -2, "draw_circle");
  lua_pushcfunction(L, &lua_ctx_draw_oval);
  lua_setfield(L, -2, "draw_oval");
  lua_pushcfunction(L, &lua_ctx_draw_line);
  lua_setfield(L, -2, "draw_line");
  lua_pushcfunction(L, &lua_ctx_draw_path);
  lua_setfield(L, -2, "draw_path");
  lua_pushcfunction(L, &lua_ctx_draw_text);
  lua_setfield(L, -2, "draw_text");
  lua_pushcfunction(L, &lua_ctx_draw_svg);
  lua_setfield(L, -2, "draw_svg");
  lua_pushcfunction(L, &lua_ctx_draw_svg_asset);
  lua_setfield(L, -2, "draw_svg_asset");
  lua_pushcfunction(L, &lua_ctx_draw_scene);
  lua_setfield(L, -2, "draw_scene");
  lua_pushcfunction(L, &lua_ctx_with_transform);
  lua_setfield(L, -2, "with_transform");
  lua_pushcfunction(L, &lua_ctx_with_clip);
  lua_setfield(L, -2, "with_clip");
  lua_pushcfunction(L, &lua_ctx_with_layer);
  lua_setfield(L, -2, "with_layer");
  push_readonly_proxy(L, -1);
  lua_setfield(L, -3, "__index");
  lua_pop(L, 2);
}

void push_vector_scene(lua_State* L, vector::VectorScene scene) {
  void* mem = lua_newuserdatauv(L, sizeof(VectorSceneUd), 0);
  new (mem) VectorSceneUd{std::move(scene)};
  luaL_setmetatable(L, kMtVectorScene);
}

const vector::VectorScene* try_get_vector_scene(lua_State* L, int idx) noexcept {
  auto* ud = static_cast<VectorSceneUd*>(luaL_testudata(L, idx, kMtVectorScene));
  return ud != nullptr ? &ud->scene : nullptr;
}

void push_vector_path(lua_State* L, vector::VectorPath path) {
  void* mem = lua_newuserdatauv(L, sizeof(VectorPathUd), 0);
  new (mem) VectorPathUd{std::move(path)};
  luaL_setmetatable(L, kMtVectorPath);
}

const vector::VectorPath* try_get_vector_path(lua_State* L, int idx) noexcept {
  auto* ud = static_cast<VectorPathUd*>(luaL_testudata(L, idx, kMtVectorPath));
  return ud != nullptr ? &ud->path : nullptr;
}

void push_vector_shader(lua_State* L, vector::VectorShader shader) {
  void* mem = lua_newuserdatauv(L, sizeof(VectorShaderUd), 0);
  new (mem) VectorShaderUd{std::move(shader)};
  luaL_setmetatable(L, kMtVectorShader);
}

const vector::VectorShader* try_get_vector_shader(lua_State* L, int idx) noexcept {
  auto* ud = static_cast<VectorShaderUd*>(luaL_testudata(L, idx, kMtVectorShader));
  return ud != nullptr ? &ud->shader : nullptr;
}

void register_canvas_module(lua_State* L, int stdlib_idx) {
  const int abs_stdlib = lua_absindex(L, stdlib_idx);
  lua_createtable(L, 0, 8);
  const int canvas_idx = lua_gettop(L);

  lua_pushcfunction(L, &lua_canvas_render);
  lua_setfield(L, canvas_idx, "render");
  lua_pushcfunction(L, &lua_canvas_cache);
  lua_setfield(L, canvas_idx, "cache");
  lua_pushcfunction(L, &lua_canvas_path);
  lua_setfield(L, canvas_idx, "path");
  lua_pushcfunction(L, &lua_canvas_shader);
  lua_setfield(L, canvas_idx, "shader");
  lua_pushcfunction(L, &lua_canvas_noise);
  lua_setfield(L, canvas_idx, "noise");
  lua_pushcfunction(L, &lua_canvas_linear_gradient);
  lua_setfield(L, canvas_idx, "linear_gradient");
  lua_pushcfunction(L, &lua_canvas_radial_gradient);
  lua_setfield(L, canvas_idx, "radial_gradient");
  lua_pushcfunction(L, &lua_canvas_sweep_gradient);
  lua_setfield(L, canvas_idx, "sweep_gradient");

  push_readonly_proxy(L, canvas_idx);
  lua_setfield(L, abs_stdlib, "canvas");
  lua_pop(L, 1);  // pop raw canvas table
}

}  // namespace yacut::effect::dsl
