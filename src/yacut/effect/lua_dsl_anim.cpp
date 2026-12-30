// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/effect/lua_dsl_anim.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include "yacut/core/animation/anim_track.hpp"
#include "yacut/effect/lua_dsl_internal.hpp"

namespace yacut::effect::dsl {
namespace {

enum class BuiltinEasing : std::uint8_t {
  linear = 0,
  hold,
  ease_in,
  ease_out,
  ease_in_out,
  ease_in_quad,
  ease_out_quad,
  ease_in_out_quad,
  ease_in_cubic,
  ease_out_cubic,
  ease_in_out_cubic,
  ease_in_quart,
  ease_out_quart,
  ease_in_out_quart,
  ease_in_quint,
  ease_out_quint,
  ease_in_out_quint,
  ease_in_expo,
  ease_out_expo,
  ease_in_out_expo,
  ease_in_back,
  ease_out_back,
  ease_in_out_back,
};

struct NamedEasingEntry {
  const char* name;
  BuiltinEasing kind;
};

constexpr std::array<NamedEasingEntry, 23> kNamedEasings = {{
    {"linear", BuiltinEasing::linear},
    {"hold", BuiltinEasing::hold},
    {"ease_in", BuiltinEasing::ease_in},
    {"ease_out", BuiltinEasing::ease_out},
    {"ease_in_out", BuiltinEasing::ease_in_out},
    {"ease_in_quad", BuiltinEasing::ease_in_quad},
    {"ease_out_quad", BuiltinEasing::ease_out_quad},
    {"ease_in_out_quad", BuiltinEasing::ease_in_out_quad},
    {"ease_in_cubic", BuiltinEasing::ease_in_cubic},
    {"ease_out_cubic", BuiltinEasing::ease_out_cubic},
    {"ease_in_out_cubic", BuiltinEasing::ease_in_out_cubic},
    {"ease_in_quart", BuiltinEasing::ease_in_quart},
    {"ease_out_quart", BuiltinEasing::ease_out_quart},
    {"ease_in_out_quart", BuiltinEasing::ease_in_out_quart},
    {"ease_in_quint", BuiltinEasing::ease_in_quint},
    {"ease_out_quint", BuiltinEasing::ease_out_quint},
    {"ease_in_out_quint", BuiltinEasing::ease_in_out_quint},
    {"ease_in_expo", BuiltinEasing::ease_in_expo},
    {"ease_out_expo", BuiltinEasing::ease_out_expo},
    {"ease_in_out_expo", BuiltinEasing::ease_in_out_expo},
    {"ease_in_back", BuiltinEasing::ease_in_back},
    {"ease_out_back", BuiltinEasing::ease_out_back},
    {"ease_in_out_back", BuiltinEasing::ease_in_out_back},
}};

std::optional<BuiltinEasing> parse_builtin_easing(std::string_view name) noexcept {
  for (const NamedEasingEntry& entry : kNamedEasings) {
    if (name == entry.name) {
      return entry.kind;
    }
  }
  return std::nullopt;
}

double eval_builtin_easing(BuiltinEasing kind, double raw_u) noexcept {
  const double u = std::clamp(raw_u, 0.0, 1.0);
  const double inv = 1.0 - u;
  constexpr std::array<float, 4> kUnusedEase{0.0F, 0.0F, 1.0F, 1.0F};
  switch (kind) {
    case BuiltinEasing::linear:
      return u;
    case BuiltinEasing::hold:
      return u >= 1.0 ? 1.0 : 0.0;
    case BuiltinEasing::ease_in:
      return core::eval_easing(core::EasingKind::ease_in, kUnusedEase, u);
    case BuiltinEasing::ease_out:
      return core::eval_easing(core::EasingKind::ease_out, kUnusedEase, u);
    case BuiltinEasing::ease_in_out:
      return core::eval_easing(core::EasingKind::ease_in_out, kUnusedEase, u);
    case BuiltinEasing::ease_in_quad:
      return u * u;
    case BuiltinEasing::ease_out_quad:
      return 1.0 - inv * inv;
    case BuiltinEasing::ease_in_out_quad:
      return (u < 0.5) ? (2.0 * u * u) : (1.0 - std::pow(-2.0 * u + 2.0, 2.0) * 0.5);
    case BuiltinEasing::ease_in_cubic:
      return u * u * u;
    case BuiltinEasing::ease_out_cubic:
      return 1.0 - inv * inv * inv;
    case BuiltinEasing::ease_in_out_cubic:
      return (u < 0.5) ? (4.0 * u * u * u) : (1.0 - std::pow(-2.0 * u + 2.0, 3.0) * 0.5);
    case BuiltinEasing::ease_in_quart: {
      const double u2 = u * u;
      return u2 * u2;
    }
    case BuiltinEasing::ease_out_quart: {
      const double i2 = inv * inv;
      return 1.0 - i2 * i2;
    }
    case BuiltinEasing::ease_in_out_quart:
      return (u < 0.5) ? (8.0 * u * u * u * u) : (1.0 - std::pow(-2.0 * u + 2.0, 4.0) * 0.5);
    case BuiltinEasing::ease_in_quint: {
      const double u2 = u * u;
      return u2 * u2 * u;
    }
    case BuiltinEasing::ease_out_quint: {
      const double i2 = inv * inv;
      return 1.0 - i2 * i2 * inv;
    }
    case BuiltinEasing::ease_in_out_quint:
      return (u < 0.5) ? (16.0 * u * u * u * u * u) : (1.0 - std::pow(-2.0 * u + 2.0, 5.0) * 0.5);
    case BuiltinEasing::ease_in_expo:
      return (u <= 0.0) ? 0.0 : std::pow(2.0, 10.0 * u - 10.0);
    case BuiltinEasing::ease_out_expo:
      return (u >= 1.0) ? 1.0 : (1.0 - std::pow(2.0, -10.0 * u));
    case BuiltinEasing::ease_in_out_expo:
      if (u <= 0.0) return 0.0;
      if (u >= 1.0) return 1.0;
      return (u < 0.5) ? (std::pow(2.0, 20.0 * u - 10.0) * 0.5)
                       : ((2.0 - std::pow(2.0, -20.0 * u + 10.0)) * 0.5);
    case BuiltinEasing::ease_in_back: {
      constexpr double kC1 = 1.70158;
      constexpr double kC3 = kC1 + 1.0;
      return kC3 * u * u * u - kC1 * u * u;
    }
    case BuiltinEasing::ease_out_back: {
      constexpr double kC1 = 1.70158;
      constexpr double kC3 = kC1 + 1.0;
      const double m = u - 1.0;
      return 1.0 + kC3 * m * m * m + kC1 * m * m;
    }
    case BuiltinEasing::ease_in_out_back: {
      constexpr double kC1 = 1.70158;
      constexpr double kC2 = kC1 * 1.525;
      if (u < 0.5) {
        const double s = 2.0 * u;
        return (s * s * ((kC2 + 1.0) * s - kC2)) * 0.5;
      }
      const double s = 2.0 * u - 2.0;
      return (s * s * ((kC2 + 1.0) * s + kC2) + 2.0) * 0.5;
    }
  }
  return u;
}

struct SpringParams {
  double mass = 1.0;
  double stiffness = 180.0;
  double damping = 20.0;
  double velocity = 0.0;
  double from = 0.0;
  double to = 1.0;
  bool overshoot_clamping = false;
};

double eval_closed_form_spring(double t_sec, const SpringParams& p) noexcept {
  if (!std::isfinite(t_sec) || t_sec <= 0.0) {
    return p.from;
  }
  const double m = std::max(1e-6, p.mass);
  const double k = std::max(0.0, p.stiffness);
  const double c = std::max(0.0, p.damping);
  if (k <= 1e-12) {
    return p.from;
  }

  const double x0 = p.from - p.to;
  const double v0 = p.velocity;
  if (std::fabs(x0) <= 1e-15 && std::fabs(v0) <= 1e-15) {
    return p.to;
  }

  const double omega0 = std::sqrt(k / m);
  const double zeta = c / (2.0 * std::sqrt(k * m));

  double disp = 0.0;
  bool crossed_target = false;

  if (zeta < 1.0 - 1e-7) {
    // 欠阻尼（Underdamped）
    const double omegad = omega0 * std::sqrt(1.0 - zeta * zeta);
    const double b_coeff = (v0 + zeta * omega0 * x0) / omegad;
    const double envelope = std::exp(-zeta * omega0 * t_sec);
    const double theta = omegad * t_sec;
    disp = envelope * (x0 * std::cos(theta) + b_coeff * std::sin(theta));

    if (p.overshoot_clamping) {
      // 求首次过平衡点 x(t) == 0 的精确正解 t_cross > 0：
      // x0 * cos(theta) + B * sin(theta) == 0 => tan(theta) = -x0 / B
      if (std::fabs(x0) <= 1e-15) {
        crossed_target = (theta >= 3.14159265358979323846);
      } else if (std::fabs(b_coeff) <= 1e-15) {
        crossed_target = (theta >= 0.5 * 3.14159265358979323846);
      } else {
        double cross_theta = std::atan(-x0 / b_coeff);
        if (cross_theta <= 0.0) {
          cross_theta += 3.14159265358979323846;
        }
        crossed_target = (theta >= cross_theta);
      }
    }
  } else if (zeta <= 1.0 + 1e-7) {
    // 临界阻尼（Critically damped）
    const double b_coeff = v0 + omega0 * x0;
    disp = std::exp(-omega0 * t_sec) * (x0 + b_coeff * t_sec);
    if (p.overshoot_clamping && std::fabs(b_coeff) > 1e-15) {
      const double t_cross = -x0 / b_coeff;
      if (t_cross > 0.0 && t_sec >= t_cross) {
        crossed_target = true;
      }
    }
  } else {
    // 过阻尼（Overdamped）
    const double gamma = omega0 * std::sqrt(zeta * zeta - 1.0);
    const double r1 = -zeta * omega0 + gamma;
    const double r2 = -zeta * omega0 - gamma;
    const double c1 = (v0 - r2 * x0) / (2.0 * gamma);
    const double c2 = x0 - c1;
    disp = c1 * std::exp(r1 * t_sec) + c2 * std::exp(r2 * t_sec);
    if (p.overshoot_clamping && c1 * c2 < 0.0 && std::fabs(c1) > 1e-15) {
      const double ratio = -c2 / c1;
      if (ratio > 0.0) {
        const double t_cross = std::log(ratio) / (r1 - r2);
        if (t_cross > 0.0 && t_sec >= t_cross) {
          crossed_target = true;
        }
      }
    }
  }

  if (p.overshoot_clamping) {
    if (crossed_target) {
      return p.to;
    }
    if (p.from < p.to && (p.to + disp) > p.to) {
      return p.to;
    }
    if (p.from > p.to && (p.to + disp) < p.to) {
      return p.to;
    }
  }
  return p.to + disp;
}

bool read_opt_table_number(lua_State* L, int tbl_idx, const char* key, double& dst) {
  const int t = lua_getfield(L, tbl_idx, key);
  if (t == LUA_TNIL) {
    lua_pop(L, 1);
    return true;
  }
  double v = 0.0;
  const bool ok = read_finite_number(L, -1, v);
  lua_pop(L, 1);
  if (!ok) {
    return false;
  }
  dst = v;
  return true;
}

bool read_opt_table_bool(lua_State* L, int tbl_idx, const char* key, bool& dst) {
  const int t = lua_getfield(L, tbl_idx, key);
  if (t == LUA_TNIL) {
    lua_pop(L, 1);
    return true;
  }
  if (t != LUA_TBOOLEAN) {
    lua_pop(L, 1);
    return false;
  }
  dst = (lua_toboolean(L, -1) != 0);
  lua_pop(L, 1);
  return true;
}

bool parse_spring_opts(lua_State* L, int opts_idx, SpringParams& out, char* err_buf,
                       std::size_t err_cap) {
  if (lua_isnoneornil(L, opts_idx)) {
    return true;
  }
  if (lua_type(L, opts_idx) != LUA_TTABLE) {
    std::snprintf(err_buf, err_cap, "anim.spring: options must be a table");
    return false;
  }
  const int abs_idx = lua_absindex(L, opts_idx);
  if (!read_opt_table_number(L, abs_idx, "mass", out.mass) || out.mass <= 0.0 ||
      !read_opt_table_number(L, abs_idx, "stiffness", out.stiffness) || out.stiffness < 0.0 ||
      !read_opt_table_number(L, abs_idx, "damping", out.damping) || out.damping < 0.0 ||
      !read_opt_table_number(L, abs_idx, "velocity", out.velocity) ||
      !read_opt_table_number(L, abs_idx, "from", out.from) ||
      !read_opt_table_number(L, abs_idx, "to", out.to) ||
      !read_opt_table_bool(L, abs_idx, "overshoot_clamping", out.overshoot_clamping) ||
      !read_opt_table_bool(L, abs_idx, "overshootClamping", out.overshoot_clamping)) {
    std::snprintf(err_buf, err_cap, "anim.spring: invalid spring option value");
    return false;
  }
  return true;
}

// Spring closure upvalues: [1]=mass, [2]=stiffness, [3]=damping, [4]=velocity, [5]=from, [6]=to, [7]=overshoot
int lua_spring_closure_call(lua_State* L) {
  SpringParams p;
  p.mass = static_cast<double>(lua_tonumber(L, lua_upvalueindex(1)));
  p.stiffness = static_cast<double>(lua_tonumber(L, lua_upvalueindex(2)));
  p.damping = static_cast<double>(lua_tonumber(L, lua_upvalueindex(3)));
  p.velocity = static_cast<double>(lua_tonumber(L, lua_upvalueindex(4)));
  p.from = static_cast<double>(lua_tonumber(L, lua_upvalueindex(5)));
  p.to = static_cast<double>(lua_tonumber(L, lua_upvalueindex(6)));
  p.overshoot_clamping = (lua_toboolean(L, lua_upvalueindex(7)) != 0);

  // 当作为 anim.timeline / anim.interpolate 的 easing 被调用时，第 2 个参数传入真实经过秒数 elapsed_sec，
  // 且归一化为 [0 -> 1] 缓动因子；当被脚本直接单参数调用 fn(t_sec) 时，按原 [from -> to] 计算。
  if (lua_gettop(L) >= 2 && lua_type(L, 2) == LUA_TNUMBER) {
    double elapsed_sec = 0.0;
    if (!read_finite_number(L, 2, elapsed_sec)) {
      return luaL_error(L, "anim.spring: non-finite time argument");
    }
    p.from = 0.0;
    p.to = 1.0;
    lua_pushnumber(L, eval_closed_form_spring(elapsed_sec, p));
    return 1;
  }

  double t_sec = 0.0;
  if (!read_finite_number(L, 1, t_sec)) {
    return luaL_error(L, "anim.spring: first argument must be a finite number");
  }
  lua_pushnumber(L, eval_closed_form_spring(t_sec, p));
  return 1;
}

int lua_anim_spring(lua_State* L) {
  char err_buf[128]{};
  const int nargs = lua_gettop(L);
  if (nargs == 0 || lua_type(L, 1) == LUA_TTABLE) {
    SpringParams p;
    if (!parse_spring_opts(L, 1, p, err_buf, sizeof(err_buf))) {
      return luaL_error(L, "%s", err_buf);
    }
    lua_pushnumber(L, p.mass);
    lua_pushnumber(L, p.stiffness);
    lua_pushnumber(L, p.damping);
    lua_pushnumber(L, p.velocity);
    lua_pushnumber(L, p.from);
    lua_pushnumber(L, p.to);
    lua_pushboolean(L, p.overshoot_clamping ? 1 : 0);
    lua_pushcclosure(L, &lua_spring_closure_call, 7);
    return 1;
  }

  double t_sec = 0.0;
  if (!read_finite_number(L, 1, t_sec)) {
    return luaL_error(L, "anim.spring: expected (t_sec [, opts]) or (opts_table)");
  }
  SpringParams p;
  if (!parse_spring_opts(L, 2, p, err_buf, sizeof(err_buf))) {
    return luaL_error(L, "%s", err_buf);
  }
  lua_pushnumber(L, eval_closed_form_spring(t_sec, p));
  return 1;
}

int lua_builtin_easing_fn(lua_State* L) {
  const auto kind = static_cast<BuiltinEasing>(lua_tointeger(L, lua_upvalueindex(1)));
  double u = 0.0;
  if (!read_finite_number(L, 1, u)) {
    return luaL_error(L, "anim easing function expects a finite number");
  }
  lua_pushnumber(L, eval_builtin_easing(kind, u));
  return 1;
}

int lua_bezier_closure_call(lua_State* L) {
  const double x1 = static_cast<double>(lua_tonumber(L, lua_upvalueindex(1)));
  const double y1 = static_cast<double>(lua_tonumber(L, lua_upvalueindex(2)));
  const double x2 = static_cast<double>(lua_tonumber(L, lua_upvalueindex(3)));
  const double y2 = static_cast<double>(lua_tonumber(L, lua_upvalueindex(4)));
  double u = 0.0;
  if (!read_finite_number(L, 1, u)) {
    return luaL_error(L, "anim.bezier closure expects a finite number");
  }
  lua_pushnumber(L, core::eval_cubic_bezier_1d(x1, y1, x2, y2, std::clamp(u, 0.0, 1.0)));
  return 1;
}

int lua_anim_bezier(lua_State* L) {
  double x1 = 0.0;
  double y1 = 0.0;
  double x2 = 1.0;
  double y2 = 1.0;
  if (!read_finite_number(L, 1, x1) || !read_finite_number(L, 2, y1) ||
      !read_finite_number(L, 3, x2) || !read_finite_number(L, 4, y2)) {
    return luaL_error(L, "anim.bezier: expected 4 finite control coordinates (x1, y1, x2, y2)");
  }
  if (lua_gettop(L) >= 5 && !lua_isnil(L, 5)) {
    double u = 0.0;
    if (!read_finite_number(L, 5, u)) {
      return luaL_error(L, "anim.bezier: 5th argument u must be a finite number");
    }
    lua_pushnumber(L, core::eval_cubic_bezier_1d(x1, y1, x2, y2, std::clamp(u, 0.0, 1.0)));
    return 1;
  }
  lua_pushnumber(L, x1);
  lua_pushnumber(L, y1);
  lua_pushnumber(L, x2);
  lua_pushnumber(L, y2);
  lua_pushcclosure(L, &lua_bezier_closure_call, 4);
  return 1;
}

// Evaluates easing value at stack index `easing_idx` (nil, string name, or Lua function).
bool eval_easing_on_stack(lua_State* L, int easing_idx, double raw_u, double elapsed_span,
                          double& out_eased, char* err_buf, std::size_t err_cap) {
  const int abs_e = lua_absindex(L, easing_idx);
  const int et = lua_type(L, abs_e);
  if (et == LUA_TNIL) {
    out_eased = std::clamp(raw_u, 0.0, 1.0);
    return true;
  }
  if (et == LUA_TSTRING) {
    std::size_t len = 0U;
    const char* s = lua_tolstring(L, abs_e, &len);
    const std::string_view sv(s != nullptr ? s : "", len);
    const auto builtin = parse_builtin_easing(sv);
    if (!builtin.has_value()) {
      std::snprintf(err_buf, err_cap, "unknown easing name '%.*s'", static_cast<int>(sv.size()),
                    sv.data());
      return false;
    }
    out_eased = eval_builtin_easing(*builtin, raw_u);
    return true;
  }
  if (et == LUA_TFUNCTION) {
    lua_pushvalue(L, abs_e);
    lua_pushnumber(L, std::clamp(raw_u, 0.0, 1.0));
    lua_pushnumber(L, std::max(0.0, elapsed_span));
    lua_call(L, 2, 1);
    double res = 0.0;
    const bool ok = read_finite_number(L, -1, res);
    lua_pop(L, 1);
    if (!ok) {
      std::snprintf(err_buf, err_cap, "custom easing function must return a finite number");
      return false;
    }
    out_eased = res;
    return true;
  }
  std::snprintf(err_buf, err_cap, "easing must be a string name or function");
  return false;
}

int lua_anim_timeline(lua_State* L) {
  double t = 0.0;
  if (!read_finite_number(L, 1, t)) {
    return luaL_error(L, "anim.timeline: 1st argument 't' must be a finite number");
  }
  if (lua_type(L, 2) != LUA_TTABLE) {
    return luaL_error(L, "anim.timeline: 2nd argument 'segments' must be a table");
  }
  bool has_default = false;
  double default_val = 0.0;
  if (lua_gettop(L) >= 3 && !lua_isnil(L, 3)) {
    if (!read_finite_number(L, 3, default_val)) {
      return luaL_error(L, "anim.timeline: 3rd argument 'default_val' must be a finite number");
    }
    has_default = true;
  }

  const lua_Integer n_segs = luaL_len(L, 2);
  if (n_segs <= 0) {
    lua_pushnumber(L, default_val);
    return 1;
  }

  char err_buf[160]{};
  double prev_to = default_val;

  for (lua_Integer i = 1; i <= n_segs; ++i) {
    if (lua_geti(L, 2, i) != LUA_TTABLE) {
      return luaL_error(L, "anim.timeline: segment #%d must be a table", static_cast<int>(i));
    }
    const int seg_idx = lua_gettop(L);

    double t0 = 0.0;
    double t1 = 0.0;
    if (lua_getfield(L, seg_idx, "at") != LUA_TTABLE) {
      return luaL_error(L, "anim.timeline: segment #%d missing 'at = {t0, t1}'",
                        static_cast<int>(i));
    }
    const int at_idx = lua_gettop(L);
    lua_geti(L, at_idx, 1);
    const bool ok_t0 = read_finite_number(L, -1, t0);
    lua_pop(L, 1);
    lua_geti(L, at_idx, 2);
    const bool ok_t1 = read_finite_number(L, -1, t1);
    lua_pop(L, 2);  // pop at[2] and at_tbl
    if (!ok_t0 || !ok_t1 || t1 < t0) {
      return luaL_error(L, "anim.timeline: segment #%d has invalid 'at' range",
                        static_cast<int>(i));
    }

    double v_from = prev_to;
    const int ft = lua_getfield(L, seg_idx, "from");
    if (ft != LUA_TNIL) {
      if (!read_finite_number(L, -1, v_from)) {
        return luaL_error(L, "anim.timeline: segment #%d 'from' must be a finite number",
                          static_cast<int>(i));
      }
    }
    lua_pop(L, 1);

    double v_to = v_from;
    if (lua_getfield(L, seg_idx, "to") == LUA_TNIL || !read_finite_number(L, -1, v_to)) {
      return luaL_error(L, "anim.timeline: segment #%d 'to' must be a finite number",
                        static_cast<int>(i));
    }
    lua_pop(L, 1);

    if (t < t0) {
      lua_pop(L, 1);  // pop seg_tbl
      if (i == 1) {
        lua_pushnumber(L, has_default ? default_val : v_from);
      } else {
        lua_pushnumber(L, prev_to);
      }
      return 1;
    }

    if (t <= t1) {
      if (t1 - t0 <= 1e-12) {
        lua_pop(L, 1);
        lua_pushnumber(L, v_to);
        return 1;
      }
      lua_getfield(L, seg_idx, "easing");
      const double raw_u = std::clamp((t - t0) / (t1 - t0), 0.0, 1.0);
      double eased_u = raw_u;
      const bool ok_ease = eval_easing_on_stack(L, -1, raw_u, t - t0, eased_u, err_buf,
                                                sizeof(err_buf));
      lua_pop(L, 2);  // pop easing and seg_tbl
      if (!ok_ease) {
        return luaL_error(L, "anim.timeline: %s", err_buf);
      }
      lua_pushnumber(L, v_from + (v_to - v_from) * eased_u);
      return 1;
    }

    prev_to = v_to;
    lua_pop(L, 1);  // pop seg_tbl
  }

  lua_pushnumber(L, prev_to);
  return 1;
}

enum class ExtrapolateMode : std::uint8_t {
  clamp = 0,
  extend = 1,
  identity = 2,
};

bool parse_extrapolate_mode(std::string_view sv, ExtrapolateMode& out) noexcept {
  if (sv == "clamp") {
    out = ExtrapolateMode::clamp;
    return true;
  }
  if (sv == "extend") {
    out = ExtrapolateMode::extend;
    return true;
  }
  if (sv == "identity") {
    out = ExtrapolateMode::identity;
    return true;
  }
  return false;
}

int lua_anim_interpolate(lua_State* L) {
  double t = 0.0;
  if (!read_finite_number(L, 1, t)) {
    return luaL_error(L, "anim.interpolate: 1st argument 't' must be a finite number");
  }
  if (lua_type(L, 2) != LUA_TTABLE || lua_type(L, 3) != LUA_TTABLE) {
    return luaL_error(L, "anim.interpolate: 'in_range' and 'out_range' must be tables");
  }
  const lua_Integer n_in = luaL_len(L, 2);
  const lua_Integer n_out = luaL_len(L, 3);
  if (n_in < 2 || n_in != n_out || n_in > 4096) {
    return luaL_error(
        L, "anim.interpolate: 'in_range' and 'out_range' must have matching length >= 2");
  }

  ExtrapolateMode ext_left = ExtrapolateMode::clamp;
  ExtrapolateMode ext_right = ExtrapolateMode::clamp;
  int easing_slot = 0;

  if (lua_gettop(L) >= 4 && !lua_isnil(L, 4)) {
    if (lua_type(L, 4) != LUA_TTABLE) {
      return luaL_error(L, "anim.interpolate: 4th argument 'opts' must be a table");
    }
    auto read_ext = [&](const char* key, ExtrapolateMode& target, bool set_both) -> bool {
      const int kt = lua_getfield(L, 4, key);
      if (kt == LUA_TNIL) {
        lua_pop(L, 1);
        return true;
      }
      if (kt != LUA_TSTRING) {
        lua_pop(L, 1);
        return false;
      }
      std::size_t slen = 0U;
      const char* s = lua_tolstring(L, -1, &slen);
      ExtrapolateMode parsed = ExtrapolateMode::clamp;
      const bool ok = parse_extrapolate_mode(std::string_view(s != nullptr ? s : "", slen), parsed);
      lua_pop(L, 1);
      if (!ok) {
        return false;
      }
      target = parsed;
      if (set_both) {
        ext_right = parsed;
      }
      return true;
    };

    if (!read_ext("extrapolate", ext_left, /*set_both=*/true) ||
        !read_ext("extrapolate_left", ext_left, false) ||
        !read_ext("extrapolateLeft", ext_left, false) ||
        !read_ext("extrapolate_right", ext_right, false) ||
        !read_ext("extrapolateRight", ext_right, false)) {
      return luaL_error(L,
                        "anim.interpolate: invalid extrapolate option (expected clamp|extend|identity)");
    }
    lua_getfield(L, 4, "easing");
    easing_slot = lua_gettop(L);
  }

  auto read_arr_elem = [&](int arr_idx, lua_Integer i, double& dst) -> bool {
    lua_geti(L, arr_idx, i);
    const bool ok = read_finite_number(L, -1, dst);
    lua_pop(L, 1);
    return ok;
  };

  double first_in = 0.0;
  double first_out = 0.0;
  if (!read_arr_elem(2, 1, first_in) || !read_arr_elem(3, 1, first_out)) {
    return luaL_error(L, "anim.interpolate: range elements must be finite numbers");
  }

  // Validate monotonicity across the full input range upfront.
  double prev_in = first_in;
  for (lua_Integer i = 2; i <= n_in; ++i) {
    double cur_in = 0.0;
    double cur_out = 0.0;
    if (!read_arr_elem(2, i, cur_in) || !read_arr_elem(3, i, cur_out)) {
      return luaL_error(L, "anim.interpolate: range elements must be finite numbers");
    }
    if (cur_in < prev_in) {
      return luaL_error(L, "anim.interpolate: 'in_range' must be monotonically non-decreasing");
    }
    prev_in = cur_in;
  }
  const double last_in = prev_in;
  double last_out = 0.0;
  (void)read_arr_elem(3, n_in, last_out);

  if (t < first_in) {
    if (ext_left == ExtrapolateMode::clamp) {
      lua_pushnumber(L, first_out);
      return 1;
    }
    if (ext_left == ExtrapolateMode::identity) {
      lua_pushnumber(L, t);
      return 1;
    }
    double second_in = 0.0;
    double second_out = 0.0;
    (void)read_arr_elem(2, 2, second_in);
    (void)read_arr_elem(3, 2, second_out);
    if (second_in - first_in <= 1e-12) {
      lua_pushnumber(L, first_out);
      return 1;
    }
    const double u = (t - first_in) / (second_in - first_in);
    lua_pushnumber(L, first_out + (second_out - first_out) * u);
    return 1;
  }

  if (t > last_in) {
    if (ext_right == ExtrapolateMode::clamp) {
      lua_pushnumber(L, last_out);
      return 1;
    }
    if (ext_right == ExtrapolateMode::identity) {
      lua_pushnumber(L, t);
      return 1;
    }
    double penult_in = 0.0;
    double penult_out = 0.0;
    (void)read_arr_elem(2, n_in - 1, penult_in);
    (void)read_arr_elem(3, n_in - 1, penult_out);
    if (last_in - penult_in <= 1e-12) {
      lua_pushnumber(L, last_out);
      return 1;
    }
    const double u = (t - penult_in) / (last_in - penult_in);
    lua_pushnumber(L, penult_out + (last_out - penult_out) * u);
    return 1;
  }

  // Locate segment [in_k, in_{k+1}] containing t.
  double seg_in0 = first_in;
  double seg_out0 = first_out;
  double seg_in1 = last_in;
  double seg_out1 = last_out;
  for (lua_Integer i = 1; i < n_in; ++i) {
    double i0 = 0.0;
    double i1 = 0.0;
    (void)read_arr_elem(2, i, i0);
    (void)read_arr_elem(2, i + 1, i1);
    if (t >= i0 && t <= i1) {
      seg_in0 = i0;
      seg_in1 = i1;
      (void)read_arr_elem(3, i, seg_out0);
      (void)read_arr_elem(3, i + 1, seg_out1);
      break;
    }
  }

  if (seg_in1 - seg_in0 <= 1e-12) {
    lua_pushnumber(L, seg_out1);
    return 1;
  }

  const double raw_u = std::clamp((t - seg_in0) / (seg_in1 - seg_in0), 0.0, 1.0);
  double eased_u = raw_u;
  if (easing_slot != 0) {
    char err_buf[160]{};
    if (!eval_easing_on_stack(L, easing_slot, raw_u, t - seg_in0, eased_u, err_buf,
                              sizeof(err_buf))) {
      return luaL_error(L, "anim.interpolate: %s", err_buf);
    }
  }
  lua_pushnumber(L, seg_out0 + (seg_out1 - seg_out0) * eased_u);
  return 1;
}

int lua_anim_stagger(lua_State* L) {
  double idx_d = 1.0;
  double count_d = 1.0;
  double prog_d = 0.0;
  double overlap_d = 0.5;
  if (!read_finite_number(L, 1, idx_d) || !read_finite_number(L, 2, count_d) ||
      !read_finite_number(L, 3, prog_d)) {
    return luaL_error(L, "anim.stagger: expected (index_1_based, total_count, global_progress [, overlap])");
  }
  if (lua_gettop(L) >= 4 && !lua_isnil(L, 4)) {
    if (!read_finite_number(L, 4, overlap_d)) {
      return luaL_error(L, "anim.stagger: 4th argument 'overlap' must be a finite number");
    }
  }

  const double p = std::clamp(prog_d, 0.0, 1.0);
  if (p <= 0.0) {
    lua_pushnumber(L, 0.0);
    return 1;
  }
  if (p >= 1.0) {
    lua_pushnumber(L, 1.0);
    return 1;
  }
  const double total = std::max(1.0, std::floor(count_d));
  if (total <= 1.0) {
    lua_pushnumber(L, p);
    return 1;
  }
  const double idx0 = std::clamp(idx_d - 1.0, 0.0, total - 1.0);
  const double ov = std::clamp(overlap_d, 0.0, 0.999);
  const double step_factor = 1.0 - ov;
  const double denom = 1.0 + (total - 1.0) * step_factor;
  const double local_p = std::clamp(p * denom - idx0 * step_factor, 0.0, 1.0);
  lua_pushnumber(L, local_p);
  return 1;
}

std::uint64_t splitmix64(std::uint64_t x) noexcept {
  x += 0x9E3779B97F4A7C15ULL;
  x = (x ^ (x >> 30U)) * 0xBF58476D1CE4E5B9ULL;
  x = (x ^ (x >> 27U)) * 0x94D049BB133111EBULL;
  return x ^ (x >> 31U);
}

std::uint64_t number_to_seed_bits(lua_State* L, int idx) noexcept {
  if (lua_isinteger(L, idx) != 0) {
    return static_cast<std::uint64_t>(lua_tointeger(L, idx));
  }
  double d = static_cast<double>(lua_tonumber(L, idx));
  if (d == 0.0) {
    d = 0.0;  // normalize -0.0 -> +0.0
  }
  const double rounded = std::trunc(d);
  if (d == rounded && d >= -9007199254740992.0 && d <= 9007199254740992.0) {
    return static_cast<std::uint64_t>(static_cast<std::int64_t>(d));
  }
  std::uint64_t bits = 0;
  std::memcpy(&bits, &d, sizeof(bits));
  return bits;
}

int lua_anim_hash(lua_State* L) {
  double dummy = 0.0;
  if (!read_finite_number(L, 1, dummy)) {
    return luaL_error(L, "anim.hash: 1st argument must be a finite number");
  }
  std::uint64_t seed_bits = 0ULL;
  if (lua_gettop(L) >= 2 && !lua_isnil(L, 2)) {
    if (!read_finite_number(L, 2, dummy)) {
      return luaL_error(L, "anim.hash: 2nd argument 'seed' must be a finite number");
    }
    seed_bits = number_to_seed_bits(L, 2);
  }
  const std::uint64_t i_bits = number_to_seed_bits(L, 1);
  const std::uint64_t mixed = splitmix64(i_bits ^ splitmix64(seed_bits ^ 0xD1B54A32D192ED03ULL));
  // 取高 53 位映射至精确 [0.0, 1.0) IEEE-754 双精度浮点。
  const double norm =
      static_cast<double>(mixed >> 11U) * (1.0 / 9007199254740992.0);
  lua_pushnumber(L, norm);
  return 1;
}

double grad2d(std::int64_t ix, std::int64_t iy, std::uint64_t seed_bits, double dx,
              double dy) noexcept {
  const std::uint64_t h = splitmix64(
      static_cast<std::uint64_t>(ix) * 0x9E3779B97F4A7C15ULL ^
      static_cast<std::uint64_t>(iy) * 0xBF58476D1CE4E5B9ULL ^
      splitmix64(seed_bits ^ 0x94D049BB133111EBULL));
  // 16 个均匀分布单位圆梯度方向，消除轴向偏置且跨架构严格一致。
  constexpr double kInvSqrt2 = 0.70710678118654752440;
  constexpr double kCos22 = 0.92387953251128675613;
  constexpr double kSin22 = 0.38268343236508977173;
  static constexpr std::array<std::pair<double, double>, 16> kGrads = {{
      {1.0, 0.0},          {kCos22, kSin22},   {kInvSqrt2, kInvSqrt2},   {kSin22, kCos22},
      {0.0, 1.0},          {-kSin22, kCos22},  {-kInvSqrt2, kInvSqrt2},  {-kCos22, kSin22},
      {-1.0, 0.0},         {-kCos22, -kSin22}, {-kInvSqrt2, -kInvSqrt2}, {-kSin22, -kCos22},
      {0.0, -1.0},         {kSin22, -kCos22},  {kInvSqrt2, -kInvSqrt2},  {kCos22, -kSin22},
  }};
  const auto& g = kGrads[static_cast<std::size_t>(h & 15ULL)];
  return g.first * dx + g.second * dy;
}

double quintic_fade(double t) noexcept {
  return t * t * t * (t * (t * 6.0 - 15.0) + 10.0);
}

int lua_anim_noise2d(lua_State* L) {
  double x = 0.0;
  double y = 0.0;
  if (!read_finite_number(L, 1, x) || !read_finite_number(L, 2, y)) {
    return luaL_error(L, "anim.noise2d: expected finite (x, y [, seed])");
  }
  std::uint64_t seed_bits = 0ULL;
  if (lua_gettop(L) >= 3 && !lua_isnil(L, 3)) {
    double dummy = 0.0;
    if (!read_finite_number(L, 3, dummy)) {
      return luaL_error(L, "anim.noise2d: 3rd argument 'seed' must be a finite number");
    }
    seed_bits = number_to_seed_bits(L, 3);
  }

  const double fx = std::floor(x);
  const double fy = std::floor(y);
  const auto x0 = static_cast<std::int64_t>(fx);
  const auto y0 = static_cast<std::int64_t>(fy);
  const double dx = x - fx;
  const double dy = y - fy;

  const double u = quintic_fade(dx);
  const double v = quintic_fade(dy);

  const double n00 = grad2d(x0, y0, seed_bits, dx, dy);
  const double n10 = grad2d(x0 + 1, y0, seed_bits, dx - 1.0, dy);
  const double n01 = grad2d(x0, y0 + 1, seed_bits, dx, dy - 1.0);
  const double n11 = grad2d(x0 + 1, y0 + 1, seed_bits, dx - 1.0, dy - 1.0);

  const double nx0 = n00 + (n10 - n00) * u;
  const double nx1 = n01 + (n11 - n01) * u;
  // 2D 单位梯度 Perlin 理论峰值约为 sqrt(2)/2 ≈ 0.7071，乘以 sqrt(2) 归一化至 [-1.0, 1.0]。
  const double val = std::clamp((nx0 + (nx1 - nx0) * v) * 1.4142135623730950488, -1.0, 1.0);
  lua_pushnumber(L, val);
  return 1;
}

int lua_anim_parse_json(lua_State* L) {
  std::size_t len = 0U;
  const char* str = luaL_checklstring(L, 1, &len);
  char err_buf[256]{};
  bool ok = false;
  {
    std::string err;
    ok = push_json_as_readonly_lua(L, std::string_view(str, len), &err);
    if (!ok) {
      std::snprintf(err_buf, sizeof(err_buf), "json.decode: %s", err.c_str());
    }
  }
  if (!ok) {
    return luaL_error(L, "%s", err_buf);
  }
  return 1;
}

}  // namespace

void register_anim_module(lua_State* L, int stdlib_idx) {
  const int abs_stdlib = lua_absindex(L, stdlib_idx);
  lua_createtable(L, 0, 32);
  const int anim_idx = lua_gettop(L);

  lua_pushcfunction(L, &lua_anim_spring);
  lua_setfield(L, anim_idx, "spring");
  lua_pushcfunction(L, &lua_anim_timeline);
  lua_setfield(L, anim_idx, "timeline");
  lua_pushcfunction(L, &lua_anim_interpolate);
  lua_setfield(L, anim_idx, "interpolate");
  lua_pushcfunction(L, &lua_anim_stagger);
  lua_setfield(L, anim_idx, "stagger");
  lua_pushcfunction(L, &lua_anim_bezier);
  lua_setfield(L, anim_idx, "bezier");
  lua_pushcfunction(L, &lua_anim_hash);
  lua_setfield(L, anim_idx, "hash");
  lua_pushcfunction(L, &lua_anim_noise2d);
  lua_setfield(L, anim_idx, "noise2d");
  lua_pushcfunction(L, &lua_anim_parse_json);
  lua_setfield(L, anim_idx, "parse_json");

  for (const NamedEasingEntry& entry : kNamedEasings) {
    lua_pushinteger(L, static_cast<lua_Integer>(entry.kind));
    lua_pushcclosure(L, &lua_builtin_easing_fn, 1);
    lua_setfield(L, anim_idx, entry.name);
  }

  push_readonly_proxy(L, anim_idx);
  lua_setfield(L, abs_stdlib, "anim");
  lua_pop(L, 1);  // pop raw anim table
}

}  // namespace yacut::effect::dsl
