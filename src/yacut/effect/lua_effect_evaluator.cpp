// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/effect/lua_effect_evaluator.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
}

#include "yacut/core/color_math.hpp"
#include "yacut/effect/sha256.hpp"
#include "yacut/effect/uniform_packing_internal.hpp"

namespace yacut::effect {
namespace {

using core::BigNumber;
using core::ColorRGBA;
using core::ErrorCode;
using core::EvaluatedValue;
using core::Vec2;
using core::Vec3;
using core::Vec4;

struct VmRuntimeState {
  std::size_t used_bytes = 0U;
  std::size_t max_memory_bytes = 2U * 1024U * 1024U;
  bool instruction_limit_hit = false;
  bool memory_limit_hit = false;
};

void* sandbox_alloc(void* ud, void* ptr, std::size_t osize, std::size_t nsize) noexcept {
  auto* state = static_cast<VmRuntimeState*>(ud);
  const std::size_t old_bytes = (ptr != nullptr) ? osize : 0U;

  if (nsize == 0U) {
    if (ptr != nullptr) {
      std::free(ptr);
      state->used_bytes = (old_bytes <= state->used_bytes) ? (state->used_bytes - old_bytes) : 0U;
    }
    return nullptr;
  }

  const std::size_t base = (old_bytes <= state->used_bytes) ? (state->used_bytes - old_bytes) : 0U;
  if (nsize > state->max_memory_bytes || base > (state->max_memory_bytes - nsize)) {
    state->memory_limit_hit = true;
    return nullptr;
  }

  void* next = std::realloc(ptr, nsize);
  if (next == nullptr) {
    state->memory_limit_hit = true;
    return nullptr;
  }
  state->used_bytes = base + nsize;
  return next;
}

VmRuntimeState* get_vm_state(lua_State* L) noexcept {
  void* ud = nullptr;
  lua_getallocf(L, &ud);
  return static_cast<VmRuntimeState*>(ud);
}

void instruction_limit_hook(lua_State* L, lua_Debug* /*ar*/) {
  if (auto* state = get_vm_state(L); state != nullptr) {
    state->instruction_limit_hit = true;
  }
  // Re-arm every instruction so pcall/xpcall inside Lua cannot trap and spin indefinitely.
  lua_sethook(L, &instruction_limit_hook, LUA_MASKCOUNT, 1);
  luaL_error(L, "instruction limit exceeded");
}

int readonly_table_newindex(lua_State* L) {
  return luaL_error(L, "attempt to modify read-only sandbox table");
}

// Wraps the table at `target_idx` in an empty read-only proxy table whose metatable uses
// `__index = target`, `__newindex = error`, and `__metatable = false`. Leaves proxy on stack top.
void push_readonly_proxy(lua_State* L, int target_idx) {
  const int abs_target = lua_absindex(L, target_idx);
  lua_createtable(L, 0, 0);  // proxy
  lua_createtable(L, 0, 3);  // metatable
  lua_pushvalue(L, abs_target);
  lua_setfield(L, -2, "__index");
  lua_pushcfunction(L, &readonly_table_newindex);
  lua_setfield(L, -2, "__newindex");
  lua_pushboolean(L, 0);
  lua_setfield(L, -2, "__metatable");
  lua_setmetatable(L, -2);
}

// Copies ONLY the whitelisted keys from `src_idx` into a newly allocated table on top of stack.
template <std::size_t N>
void push_whitelisted_table(lua_State* L, int src_idx, const std::array<const char*, N>& keys) {
  const int abs_src = lua_absindex(L, src_idx);
  lua_createtable(L, 0, static_cast<int>(N));
  const int dst_idx = lua_gettop(L);
  for (const char* name : keys) {
    lua_getfield(L, abs_src, name);
    lua_setfield(L, dst_idx, name);
  }
}

// Protected VM initialization entry (runs under lua_pcall so even tiny memory limits fail safely).
int init_sandbox_vm_entry(lua_State* L) {
  auto* env_mt_ref_out = static_cast<int*>(lua_touserdata(L, 1));

  // 1. Open base library into _G and copy ONLY the safe whitelisted functions into `safe_stdlib`.
  luaL_requiref(L, LUA_GNAME, luaopen_base, 1);  // stack: [ud, _G]
  const int raw_g_idx = lua_gettop(L);

  lua_createtable(L, 0, 16);  // stack: [ud, _G, safe_stdlib]
  const int stdlib_idx = lua_gettop(L);

  static constexpr std::array<const char*, 11> kSafeBaseFuncs = {
      "assert", "error",  "ipairs",   "next",     "pairs", "pcall",
      "select", "tonumber", "tostring", "type", "xpcall",
  };
  for (const char* name : kSafeBaseFuncs) {
    lua_getfield(L, raw_g_idx, name);
    lua_setfield(L, stdlib_idx, name);
  }

  // 2. Open math library and copy ONLY pure deterministic functions/constants (strictly omitting
  //    stateful `random` and `randomseed`, which leak ASLR heap address, wall clock, and
  //    cross-package/frame state).
  static constexpr std::array<const char*, 25> kSafeMathKeys = {
      "abs",       "acos", "asin", "atan",  "ceil",       "cos",  "deg", "exp", "floor",
      "fmod",      "huge", "log",  "max",   "maxinteger", "min",  "mininteger", "modf",
      "pi",        "rad",  "sin",  "sqrt",  "tan",        "tointeger", "type", "ult",
  };
  luaL_requiref(L, LUA_MATHLIBNAME, luaopen_math, 0);  // [..., raw_math]
  push_whitelisted_table(L, -1, kSafeMathKeys);        // [..., raw_math, safe_math]
  push_readonly_proxy(L, -1);                          // [..., raw_math, safe_math, math_proxy]
  lua_setfield(L, stdlib_idx, "math");
  lua_pop(L, 2);  // pop safe_math, raw_math

  // 3. Open string library and copy ONLY bounded/linear-time functions (strictly omitting
  //    `find`/`match`/`gsub`/`gmatch` catastrophic backtracking DoS, `rep` C-loop DoS on "",
  //    `dump` bytecode export, and `pack`/`unpack`).
  static constexpr std::array<const char*, 8> kSafeStringKeys = {
      "byte", "char", "format", "len", "lower", "reverse", "sub", "upper",
  };
  luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 0);  // [..., raw_string]
  push_whitelisted_table(L, -1, kSafeStringKeys);       // [..., raw_string, safe_string]
  push_readonly_proxy(L, -1);                           // [..., raw_string, safe_string, str_proxy]
  const int str_proxy_idx = lua_gettop(L);
  // Lock global string metatable so ("abc"):upper() routes ONLY through frozen `str_proxy`.
  lua_pushliteral(L, "");
  if (lua_getmetatable(L, -1) != 0) {
    lua_pushvalue(L, str_proxy_idx);
    lua_setfield(L, -2, "__index");
    lua_pushboolean(L, 0);
    lua_setfield(L, -2, "__metatable");
    lua_pop(L, 1);  // pop string metatable
  }
  lua_pop(L, 1);  // pop ""
  lua_setfield(L, stdlib_idx, "string");
  lua_pop(L, 2);  // pop safe_string, raw_string

  // 4. Open table library and copy ONLY safe operations (strictly omitting `move`, which can loop
  //    2^50 times in C copying nil with 0 Lua instructions and 0 memory).
  static constexpr std::array<const char*, 6> kSafeTableKeys = {
      "concat", "insert", "pack", "remove", "sort", "unpack",
  };
  luaL_requiref(L, LUA_TABLIBNAME, luaopen_table, 0);  // [..., raw_table]
  push_whitelisted_table(L, -1, kSafeTableKeys);       // [..., raw_table, safe_table]
  push_readonly_proxy(L, -1);                          // [..., raw_table, safe_table, tab_proxy]
  lua_setfield(L, stdlib_idx, "table");
  lua_pop(L, 2);  // pop safe_table, raw_table

  // 5. Scrub real global table (_G) and package.loaded (_LOADED) so no unsafe closures linger.
  lua_pushnil(L);
  while (lua_next(L, raw_g_idx) != 0) {
    lua_pop(L, 1);             // pop value, keep key
    lua_pushvalue(L, -1);      // duplicate key
    lua_pushnil(L);            // nil value
    lua_rawset(L, raw_g_idx);  // _G[key] = nil
  }
  lua_pushnil(L);
  lua_setfield(L, LUA_REGISTRYINDEX, LUA_LOADED_TABLE);

  // 6. Build shared per-evaluation _ENV metatable: { __index = safe_stdlib, __metatable = false }.
  lua_createtable(L, 0, 2);
  lua_pushvalue(L, stdlib_idx);
  lua_setfield(L, -2, "__index");
  lua_pushboolean(L, 0);
  lua_setfield(L, -2, "__metatable");
  *env_mt_ref_out = luaL_ref(L, LUA_REGISTRYINDEX);

  return 0;
}

// Note: All helpers invoked inside `protected_eval_entry` MUST keep only trivially-destructible
// local variables alive across Lua C API calls that may longjmp (e.g. LUA_ERRMEM), storing any
// owning C++ containers in `EvalCallContext` allocated above `lua_pcall`.

void push_evaluated_value(lua_State* L, const EvaluatedValue& value, std::string& scratch) {
  if (const auto* d = std::get_if<double>(&value)) {
    lua_pushnumber(L, *d);
  } else if (const auto* i = std::get_if<std::int64_t>(&value)) {
    lua_pushinteger(L, static_cast<lua_Integer>(*i));
  } else if (const auto* bn = std::get_if<BigNumber>(&value)) {
    scratch = bn->to_string();
    lua_pushlstring(L, scratch.data(), scratch.size());
  } else if (const auto* b = std::get_if<bool>(&value)) {
    lua_pushboolean(L, *b ? 1 : 0);
  } else if (const auto* v2 = std::get_if<Vec2>(&value)) {
    lua_createtable(L, 2, 0);
    lua_pushnumber(L, v2->x);
    lua_rawseti(L, -2, 1);
    lua_pushnumber(L, v2->y);
    lua_rawseti(L, -2, 2);
  } else if (const auto* v3 = std::get_if<Vec3>(&value)) {
    lua_createtable(L, 3, 0);
    lua_pushnumber(L, v3->x);
    lua_rawseti(L, -2, 1);
    lua_pushnumber(L, v3->y);
    lua_rawseti(L, -2, 2);
    lua_pushnumber(L, v3->z);
    lua_rawseti(L, -2, 3);
  } else if (const auto* v4 = std::get_if<Vec4>(&value)) {
    lua_createtable(L, 4, 0);
    lua_pushnumber(L, v4->x);
    lua_rawseti(L, -2, 1);
    lua_pushnumber(L, v4->y);
    lua_rawseti(L, -2, 2);
    lua_pushnumber(L, v4->z);
    lua_rawseti(L, -2, 3);
    lua_pushnumber(L, v4->w);
    lua_rawseti(L, -2, 4);
  } else if (const auto* c = std::get_if<ColorRGBA>(&value)) {
    lua_createtable(L, 4, 0);
    lua_pushnumber(L, static_cast<double>(c->r));
    lua_rawseti(L, -2, 1);
    lua_pushnumber(L, static_cast<double>(c->g));
    lua_rawseti(L, -2, 2);
    lua_pushnumber(L, static_cast<double>(c->b));
    lua_rawseti(L, -2, 3);
    lua_pushnumber(L, static_cast<double>(c->a));
    lua_rawseti(L, -2, 4);
  } else if (const auto* s = std::get_if<std::string>(&value)) {
    lua_pushlstring(L, s->data(), s->size());
  } else {
    lua_pushnil(L);
  }
}

void push_sys_table(lua_State* L, const SystemUniforms& sys) {
  lua_createtable(L, 0, 5);
  lua_pushnumber(L, static_cast<double>(sys.progress));
  lua_setfield(L, -2, "progress");
  lua_pushnumber(L, static_cast<double>(sys.duration_sec));
  lua_setfield(L, -2, "duration_sec");
  lua_pushnumber(L, static_cast<double>(sys.width));
  lua_setfield(L, -2, "width");
  lua_pushnumber(L, static_cast<double>(sys.height));
  lua_setfield(L, -2, "height");
  const double aspect =
      (sys.height > 0.0F) ? (static_cast<double>(sys.width) / static_cast<double>(sys.height))
                          : 1.0;
  lua_pushnumber(L, aspect);
  lua_setfield(L, -2, "aspect");
}

void push_params_table(lua_State* L, const EffectManifest& manifest, const EvaluatedArgs& args,
                       std::vector<std::string>& warnings, std::string& scratch) {
  const int nrec = static_cast<int>(manifest.params.size() + args.size());
  lua_createtable(L, 0, nrec);
  const int params_idx = lua_gettop(L);

  for (const EffectParamDecl& decl : manifest.params) {
    lua_pushlstring(L, decl.name.data(), decl.name.size());
    push_evaluated_value(L, decl.default_value, scratch);
    lua_rawset(L, params_idx);
  }

  for (const NamedEvaluatedArg& arg : args) {
    const EffectParamDecl* decl = manifest.find_param(arg.name);
    if (decl != nullptr && core::evaluated_value_type(arg.value) != decl->type) {
      warnings.emplace_back("LuaEffectParamEvaluator: type mismatch for param '" + arg.name +
                            "'; keeping manifest default");
      continue;
    }
    lua_pushlstring(L, arg.name.data(), arg.name.size());
    push_evaluated_value(L, arg.value, scratch);
    lua_rawset(L, params_idx);
  }
}

bool read_strict_number(lua_State* L, int idx, double& out) noexcept {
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

bool read_strict_i32(lua_State* L, int idx, std::int32_t& out) noexcept {
  const int t = lua_type(L, idx);
  if (t == LUA_TBOOLEAN) {
    out = lua_toboolean(L, idx) != 0 ? 1 : 0;
    return true;
  }
  if (t != LUA_TNUMBER) {
    return false;
  }
  if (lua_isinteger(L, idx) != 0) {
    const lua_Integer iv = lua_tointeger(L, idx);
    if (iv < std::numeric_limits<std::int32_t>::min() ||
        iv > std::numeric_limits<std::int32_t>::max()) {
      return false;
    }
    out = static_cast<std::int32_t>(iv);
    return true;
  }
  const double dv = static_cast<double>(lua_tonumber(L, idx));
  if (!std::isfinite(dv) || dv < static_cast<double>(std::numeric_limits<std::int32_t>::min()) ||
      dv > static_cast<double>(std::numeric_limits<std::int32_t>::max())) {
    return false;
  }
  out = static_cast<std::int32_t>(dv);
  return true;
}

bool read_strict_u32(lua_State* L, int idx, std::uint32_t& out) noexcept {
  const int t = lua_type(L, idx);
  if (t == LUA_TBOOLEAN) {
    out = lua_toboolean(L, idx) != 0 ? 1U : 0U;
    return true;
  }
  if (t != LUA_TNUMBER) {
    return false;
  }
  if (lua_isinteger(L, idx) != 0) {
    const lua_Integer iv = lua_tointeger(L, idx);
    if (iv < 0 ||
        static_cast<std::uint64_t>(iv) > std::numeric_limits<std::uint32_t>::max()) {
      return false;
    }
    out = static_cast<std::uint32_t>(iv);
    return true;
  }
  const double dv = static_cast<double>(lua_tonumber(L, idx));
  if (!std::isfinite(dv) || dv < 0.0 ||
      dv > static_cast<double>(std::numeric_limits<std::uint32_t>::max())) {
    return false;
  }
  out = static_cast<std::uint32_t>(dv);
  return true;
}

bool read_float_vec_from_table(lua_State* L, int table_idx, int count, float* out) {
  if (lua_type(L, table_idx) != LUA_TTABLE) {
    return false;
  }
  const int abs_idx = lua_absindex(L, table_idx);

  // Fast path: 1-based Lua sequence {c1, c2, ...}.
  lua_rawgeti(L, abs_idx, 1);
  const bool has_index_1 = (lua_type(L, -1) != LUA_TNIL);
  if (has_index_1) {
    double v0 = 0.0;
    const bool ok0 = read_strict_number(L, -1, v0);
    lua_pop(L, 1);
    if (!ok0) {
      return false;
    }
    out[0] = static_cast<float>(v0);
    for (int i = 2; i <= count; ++i) {
      lua_rawgeti(L, abs_idx, i);
      double vi = 0.0;
      const bool oki = read_strict_number(L, -1, vi);
      lua_pop(L, 1);
      if (!oki) {
        return false;
      }
      out[i - 1] = static_cast<float>(vi);
    }
    return true;
  }
  lua_pop(L, 1);

  // Fallback: named keys {x, y, z, w} or {r, g, b, a}.
  static constexpr const char* kXyzw[4] = {"x", "y", "z", "w"};
  static constexpr const char* kRgba[4] = {"r", "g", "b", "a"};
  auto try_keys = [&](const char* const* keys) -> bool {
    for (int i = 0; i < count; ++i) {
      lua_pushstring(L, keys[i]);
      lua_rawget(L, abs_idx);
      double vi = 0.0;
      const bool ok = read_strict_number(L, -1, vi);
      lua_pop(L, 1);
      if (!ok) {
        return false;
      }
      out[i] = static_cast<float>(vi);
    }
    return true;
  };
  return try_keys(kXyzw) || try_keys(kRgba);
}

bool read_i32_vec_from_table(lua_State* L, int table_idx, int count, std::int32_t* out) {
  if (lua_type(L, table_idx) != LUA_TTABLE) {
    return false;
  }
  const int abs_idx = lua_absindex(L, table_idx);
  for (int i = 1; i <= count; ++i) {
    lua_rawgeti(L, abs_idx, i);
    std::int32_t vi = 0;
    const bool ok = read_strict_i32(L, -1, vi);
    lua_pop(L, 1);
    if (!ok) {
      return false;
    }
    out[i - 1] = vi;
  }
  return true;
}

bool read_u32_vec_from_table(lua_State* L, int table_idx, int count, std::uint32_t* out) {
  if (lua_type(L, table_idx) != LUA_TTABLE) {
    return false;
  }
  const int abs_idx = lua_absindex(L, table_idx);
  for (int i = 1; i <= count; ++i) {
    lua_rawgeti(L, abs_idx, i);
    std::uint32_t vi = 0;
    const bool ok = read_strict_u32(L, -1, vi);
    lua_pop(L, 1);
    if (!ok) {
      return false;
    }
    out[i - 1] = vi;
  }
  return true;
}

bool read_float_mat_from_table(lua_State* L, int table_idx, int cols, int rows,
                               std::vector<std::byte>& dst, std::uint32_t offset) {
  if (lua_type(L, table_idx) != LUA_TTABLE) {
    return false;
  }
  const int abs_idx = lua_absindex(L, table_idx);
  float raw[16]{};
  const int total = cols * rows;
  for (int i = 1; i <= total; ++i) {
    lua_rawgeti(L, abs_idx, i);
    double vi = 0.0;
    const bool ok = read_strict_number(L, -1, vi);
    lua_pop(L, 1);
    if (!ok) {
      return false;
    }
    raw[i - 1] = static_cast<float>(vi);
  }
  // std140 matrix columns are aligned to vec4 (16 bytes) each.
  for (int c = 0; c < cols; ++c) {
    float col_padded[4]{0.0F, 0.0F, 0.0F, 0.0F};
    for (int r = 0; r < rows; ++r) {
      col_padded[r] = raw[c * rows + r];
    }
    detail::write_bytes(dst, offset + static_cast<std::uint32_t>(c * 16), col_padded);
  }
  return true;
}

bool pack_lua_value(lua_State* L, int val_idx, const EffectManifest& manifest,
                    const UniformFieldLayout& field, bool working_color_is_linear,
                    std::vector<std::byte>& dst) {
  switch (field.type) {
    case UniformFieldType::f32: {
      double dv = 0.0;
      if (!read_strict_number(L, val_idx, dv)) {
        return false;
      }
      const auto fv = static_cast<float>(dv);
      detail::write_bytes(dst, field.offset, fv);
      return true;
    }
    case UniformFieldType::i32: {
      std::int32_t iv = 0;
      if (!read_strict_i32(L, val_idx, iv)) {
        return false;
      }
      detail::write_bytes(dst, field.offset, iv);
      return true;
    }
    case UniformFieldType::u32: {
      std::uint32_t uv = 0;
      if (!read_strict_u32(L, val_idx, uv)) {
        return false;
      }
      detail::write_bytes(dst, field.offset, uv);
      return true;
    }
    case UniformFieldType::boolean: {
      const int t = lua_type(L, val_idx);
      if (t == LUA_TBOOLEAN) {
        const std::uint32_t bv = lua_toboolean(L, val_idx) != 0 ? 1U : 0U;
        detail::write_bytes(dst, field.offset, bv);
        return true;
      }
      if (t == LUA_TNUMBER) {
        double dv = 0.0;
        if (!read_strict_number(L, val_idx, dv)) {
          return false;
        }
        const std::uint32_t bv = (dv != 0.0) ? 1U : 0U;
        detail::write_bytes(dst, field.offset, bv);
        return true;
      }
      return false;
    }
    case UniformFieldType::vec2: {
      float out[2]{};
      if (!read_float_vec_from_table(L, val_idx, 2, out)) {
        return false;
      }
      detail::write_bytes(dst, field.offset, out);
      return true;
    }
    case UniformFieldType::vec3: {
      float out[3]{};
      if (!read_float_vec_from_table(L, val_idx, 3, out)) {
        return false;
      }
      if (detail::field_needs_srgb_to_linear(manifest, field, working_color_is_linear)) {
        out[0] = core::color_math::srgb_to_linear(out[0]);
        out[1] = core::color_math::srgb_to_linear(out[1]);
        out[2] = core::color_math::srgb_to_linear(out[2]);
      }
      detail::write_bytes(dst, field.offset, out);
      return true;
    }
    case UniformFieldType::vec4: {
      float out[4]{};
      if (!read_float_vec_from_table(L, val_idx, 4, out)) {
        return false;
      }
      if (detail::field_needs_srgb_to_linear(manifest, field, working_color_is_linear)) {
        out[0] = core::color_math::srgb_to_linear(out[0]);
        out[1] = core::color_math::srgb_to_linear(out[1]);
        out[2] = core::color_math::srgb_to_linear(out[2]);
      }
      detail::write_bytes(dst, field.offset, out);
      return true;
    }
    case UniformFieldType::ivec2: {
      std::int32_t out[2]{};
      if (!read_i32_vec_from_table(L, val_idx, 2, out)) {
        return false;
      }
      detail::write_bytes(dst, field.offset, out);
      return true;
    }
    case UniformFieldType::ivec3: {
      std::int32_t out[3]{};
      if (!read_i32_vec_from_table(L, val_idx, 3, out)) {
        return false;
      }
      detail::write_bytes(dst, field.offset, out);
      return true;
    }
    case UniformFieldType::ivec4: {
      std::int32_t out[4]{};
      if (!read_i32_vec_from_table(L, val_idx, 4, out)) {
        return false;
      }
      detail::write_bytes(dst, field.offset, out);
      return true;
    }
    case UniformFieldType::uvec2: {
      std::uint32_t out[2]{};
      if (!read_u32_vec_from_table(L, val_idx, 2, out)) {
        return false;
      }
      detail::write_bytes(dst, field.offset, out);
      return true;
    }
    case UniformFieldType::uvec3: {
      std::uint32_t out[3]{};
      if (!read_u32_vec_from_table(L, val_idx, 3, out)) {
        return false;
      }
      detail::write_bytes(dst, field.offset, out);
      return true;
    }
    case UniformFieldType::uvec4: {
      std::uint32_t out[4]{};
      if (!read_u32_vec_from_table(L, val_idx, 4, out)) {
        return false;
      }
      detail::write_bytes(dst, field.offset, out);
      return true;
    }
    case UniformFieldType::mat2:
      return read_float_mat_from_table(L, val_idx, 2, 2, dst, field.offset);
    case UniformFieldType::mat3:
      return read_float_mat_from_table(L, val_idx, 3, 3, dst, field.offset);
    case UniformFieldType::mat4:
      return read_float_mat_from_table(L, val_idx, 4, 4, dst, field.offset);
  }
  return false;
}

ErrorCode pack_uniform_table(lua_State* L, int table_idx, const EffectManifest& manifest,
                             const SystemUniforms& sys, bool working_color_is_linear,
                             std::vector<std::byte>& dst, std::vector<std::string>& warnings) {
  const UniformBufferLayout& ubo = manifest.uniform_buffer;
  dst.assign(ubo.size_bytes, std::byte{0});

  const int abs_table_idx = (table_idx != 0) ? lua_absindex(L, table_idx) : 0;

  for (const UniformFieldLayout& field : ubo.fields) {
    const std::uint32_t required = uniform_field_std140_size(field.type);
    if (static_cast<std::uint64_t>(field.offset) + static_cast<std::uint64_t>(required) >
        static_cast<std::uint64_t>(dst.size())) {
      return ErrorCode::invalid_argument;
    }

    bool provided = false;
    bool packed = false;
    if (abs_table_idx != 0) {
      lua_pushlstring(L, field.name.data(), field.name.size());
      lua_rawget(L, abs_table_idx);
      if (lua_type(L, -1) != LUA_TNIL) {
        provided = true;
        packed = pack_lua_value(L, -1, manifest, field, working_color_is_linear, dst);
      }
      lua_pop(L, 1);
    }

    if (packed) {
      continue;
    }

    if (provided) {
      warnings.emplace_back("LuaEffectParamEvaluator: invalid value returned for uniform '" +
                            field.name + "'; falling back");
    }

    if (field.is_system) {
      if (!detail::pack_system_field(field, sys, dst)) {
        warnings.emplace_back("LuaEffectParamEvaluator: unknown or mismatched system uniform '" +
                              field.name + "'");
      }
      continue;
    }

    const EffectParamDecl* decl = manifest.find_param(field.effective_param_name());
    if (decl != nullptr) {
      if (!provided) {
        warnings.emplace_back("LuaEffectParamEvaluator: script omitted uniform '" + field.name +
                              "'; using manifest default");
      }
      if (!detail::pack_evaluated_value(manifest, field, decl->default_value,
                                        working_color_is_linear, dst)) {
        warnings.emplace_back("LuaEffectParamEvaluator: manifest default incompatible with '" +
                              field.name + "'");
      }
    } else if (!provided) {
      warnings.emplace_back("LuaEffectParamEvaluator: script omitted uniform '" + field.name +
                            "'; leaving zero-initialized");
    }
  }

  return ErrorCode::none;
}

void apply_pass_input_overrides(lua_State* L, int inputs_idx, const EffectManifest& manifest,
                                std::vector<PassTextureBinding>& out_textures) {
  detail::copy_manifest_textures(manifest, out_textures);
  const int abs_inputs = lua_absindex(L, inputs_idx);
  for (PassTextureBinding& binding : out_textures) {
    lua_pushlstring(L, binding.name.data(), binding.name.size());
    lua_rawget(L, abs_inputs);
    if (lua_type(L, -1) == LUA_TSTRING) {
      std::size_t len = 0U;
      const char* s = lua_tolstring(L, -1, &len);
      const std::string_view ref(s != nullptr ? s : "", len);
      if (ref == "input_a") {
        binding.source = TextureSource::input_a;
        binding.resource_ref.clear();
      } else if (ref == "input_b") {
        binding.source = TextureSource::input_b;
        binding.resource_ref.clear();
      } else if (ref.starts_with("pkg:")) {
        binding.source = TextureSource::package_asset;
        binding.resource_ref.assign(ref.data(), ref.size());
      } else if (ref.starts_with("builtin:")) {
        binding.source = TextureSource::builtin;
        binding.resource_ref.assign(ref.data(), ref.size());
      } else if (!ref.empty()) {
        binding.source = TextureSource::prev_pass;
        binding.resource_ref.assign(ref.data(), ref.size());
      }
    }
    lua_pop(L, 1);
  }
}

}  // namespace

struct LuaEffectParamEvaluator::Impl {
  explicit Impl(LuaSandboxConfig cfg) : config(cfg) {
    config.max_instructions = std::clamp<std::uint32_t>(
        cfg.max_instructions, 1U, static_cast<std::uint32_t>(std::numeric_limits<int>::max()));
    config.gc_step_size_kb = std::max(cfg.gc_step_size_kb, 0);
    vm_state.max_memory_bytes = std::max<std::size_t>(cfg.max_memory_bytes, 1U);
  }

  ~Impl() { destroy_vm_locked(); }

  void destroy_vm_locked() noexcept {
    if (L != nullptr) {
      lua_close(L);
      L = nullptr;
    }
    env_mt_ref = LUA_NOREF;
    chunk_refs.clear();
    chunk_order.clear();
    vm_state.used_bytes = 0U;
    vm_state.instruction_limit_hit = false;
    vm_state.memory_limit_hit = false;
  }

  bool ensure_vm_locked() {
    if (L != nullptr) {
      return true;
    }
    vm_state.used_bytes = 0U;
    vm_state.instruction_limit_hit = false;
    vm_state.memory_limit_hit = false;
    vm_state.max_memory_bytes = std::max<std::size_t>(config.max_memory_bytes, 1U);

    L = lua_newstate(&sandbox_alloc, &vm_state);
    if (L == nullptr) {
      last_error = "failed to allocate Lua 5.4 VM (memory cap too small)";
      return false;
    }

    int mt_ref = LUA_NOREF;
    lua_pushcfunction(L, &init_sandbox_vm_entry);
    lua_pushlightuserdata(L, &mt_ref);
    const int rc = lua_pcall(L, 1, 0, 0);
    if (rc != LUA_OK || mt_ref == LUA_NOREF) {
      if (lua_gettop(L) > 0 && lua_type(L, -1) == LUA_TSTRING) {
        std::size_t len = 0U;
        const char* msg = lua_tolstring(L, -1, &len);
        last_error.assign(msg != nullptr ? msg : "sandbox init failed", len);
      } else {
        last_error = "failed to initialize Lua 5.4 sandbox libraries";
      }
      destroy_vm_locked();
      return false;
    }

    env_mt_ref = mt_ref;
    lua_settop(L, 0);
    return true;
  }

  struct EvalCallContext {
    Impl* impl = nullptr;
    const EffectPackage* package = nullptr;
    const SystemUniforms* sys = nullptr;
    const EvaluatedArgs* args = nullptr;
    bool working_color_is_linear = false;
    std::string cache_key;
    std::string chunk_name;
    std::string fn_name;
    std::string scratch;
    int active_chunk_ref = LUA_NOREF;
    ErrorCode status = ErrorCode::none;
    std::string detail_error;
    EffectEvalPlan plan;
  };

  static int protected_eval_entry(lua_State* L) {
    auto* ctx = static_cast<EvalCallContext*>(lua_touserdata(L, 1));
    Impl* self = ctx->impl;
    const EffectPackage& pkg = *ctx->package;

#if defined(__cpp_exceptions) || defined(__EXCEPTIONS) || defined(_CPPUNWIND)
    try {
#endif
      // 1. Lookup or compile cached Lua chunk (text-only mode "t" rejects untrusted raw bytecode).
      int chunk_ref = LUA_NOREF;
      const auto it = self->chunk_refs.find(ctx->cache_key);
      if (it != self->chunk_refs.end()) {
        chunk_ref = it->second;
        lua_rawgeti(L, LUA_REGISTRYINDEX, chunk_ref);
      } else {
        const int load_rc = luaL_loadbufferx(L, pkg.script_source.data(), pkg.script_source.size(),
                                             ctx->chunk_name.c_str(), "t");
        if (load_rc != LUA_OK) {
          if (load_rc == LUA_ERRMEM) {
            self->vm_state.memory_limit_hit = true;
            ctx->detail_error = "memory limit exceeded";
          } else if (lua_type(L, -1) == LUA_TSTRING) {
            std::size_t len = 0U;
            const char* msg = lua_tolstring(L, -1, &len);
            ctx->detail_error.assign(msg != nullptr ? msg : "lua syntax error", len);
          } else {
            ctx->detail_error = "lua syntax error";
          }
          ctx->status = ErrorCode::render_failed;
          return 0;
        }
        if (self->config.max_cached_chunks > 0U) {
          while (self->chunk_refs.size() >= self->config.max_cached_chunks &&
                 !self->chunk_order.empty()) {
            const auto oldest_it = self->chunk_refs.find(self->chunk_order.front());
            if (oldest_it != self->chunk_refs.end()) {
              luaL_unref(L, LUA_REGISTRYINDEX, oldest_it->second);
              self->chunk_refs.erase(oldest_it);
            }
            self->chunk_order.pop_front();
          }
          lua_pushvalue(L, -1);  // keep chunk copy on stack
          chunk_ref = luaL_ref(L, LUA_REGISTRYINDEX);
          self->chunk_refs.emplace(ctx->cache_key, chunk_ref);
          self->chunk_order.push_back(ctx->cache_key);
        }
      }
      ctx->active_chunk_ref = chunk_ref;
      const int chunk_idx = lua_gettop(L);

      // 2. Create fresh isolated _ENV table for this evaluation (backed by frozen stdlib metatable).
      lua_createtable(L, 0, 8);
      const int env_idx = lua_gettop(L);
      lua_rawgeti(L, LUA_REGISTRYINDEX, self->env_mt_ref);
      lua_setmetatable(L, env_idx);

      // Bind fresh _ENV as upvalue #1 of the chunk.
      lua_pushvalue(L, env_idx);
      lua_setupvalue(L, chunk_idx, 1);

      // 3. Execute chunk top-level body under instruction-limit hook to populate functions in `env`.
      const int instr_limit = static_cast<int>(self->config.max_instructions);
      self->vm_state.instruction_limit_hit = false;
      lua_sethook(L, &instruction_limit_hook, LUA_MASKCOUNT, instr_limit);
      lua_pushvalue(L, chunk_idx);
      lua_call(L, 0, 0);
      lua_sethook(L, nullptr, 0, 0);
      if (self->vm_state.instruction_limit_hit) {
        ctx->status = ErrorCode::timeout;
        ctx->detail_error = "instruction limit exceeded";
        return 0;
      }

      // 4. Lookup target entry function strictly via rawget on `env` (never stdlib).
      lua_pushlstring(L, ctx->fn_name.data(), ctx->fn_name.size());
      lua_rawget(L, env_idx);
      if (lua_type(L, -1) != LUA_TFUNCTION) {
        ctx->status = ErrorCode::invalid_argument;
        ctx->detail_error = "script does not define function '" + ctx->fn_name + "'";
        return 0;
      }

      // 5. Push `sys` and `params` tables and invoke `eval(sys, params)` under instruction cap.
      push_sys_table(L, *ctx->sys);
      push_params_table(L, pkg.manifest, *ctx->args, ctx->plan.warnings, ctx->scratch);

      self->vm_state.instruction_limit_hit = false;
      lua_sethook(L, &instruction_limit_hook, LUA_MASKCOUNT, instr_limit);
      lua_call(L, 2, 1);
      lua_sethook(L, nullptr, 0, 0);
      if (self->vm_state.instruction_limit_hit) {
        ctx->status = ErrorCode::timeout;
        ctx->detail_error = "instruction limit exceeded";
        return 0;
      }

      // 6. Marshal returned Lua table into EffectEvalPlan (single-pass or Phase 5 passes[]).
      const int result_idx = lua_gettop(L);
      if (lua_type(L, result_idx) != LUA_TTABLE) {
        ctx->status = ErrorCode::render_failed;
        ctx->detail_error = "script entry function must return a table";
        return 0;
      }

      lua_pushliteral(L, "passes");
      lua_rawget(L, result_idx);
      if (lua_type(L, -1) == LUA_TTABLE) {
        const int passes_idx = lua_gettop(L);
        const std::size_t n_passes = lua_rawlen(L, passes_idx);
        if (n_passes == 0U || n_passes > kMaxPassesPerEffect) {
          ctx->status = ErrorCode::invalid_argument;
          ctx->detail_error = "script returned invalid passes count";
          return 0;
        }
        ctx->plan.passes.reserve(n_passes);
        for (std::size_t i = 1U; i <= n_passes; ++i) {
          lua_rawgeti(L, passes_idx, static_cast<lua_Integer>(i));
          if (lua_type(L, -1) != LUA_TTABLE) {
            ctx->status = ErrorCode::invalid_argument;
            ctx->detail_error = "each entry in passes must be a table";
            return 0;
          }
          const int pass_tbl_idx = lua_gettop(L);
          PassDispatch& pass = ctx->plan.passes.emplace_back();
          pass.scale = 1.0F;
          pass.output = "final";

          lua_pushliteral(L, "shader");
          lua_rawget(L, pass_tbl_idx);
          if (lua_type(L, -1) == LUA_TSTRING) {
            std::size_t len = 0U;
            const char* s = lua_tolstring(L, -1, &len);
            pass.shader_name.assign(s != nullptr ? s : "", len);
          }
          lua_pop(L, 1);

          lua_pushliteral(L, "scale");
          lua_rawget(L, pass_tbl_idx);
          double scale_d = 1.0;
          if (read_strict_number(L, -1, scale_d)) {
            pass.scale = std::clamp(static_cast<float>(scale_d), 0.0625F, 1.0F);
          }
          lua_pop(L, 1);

          lua_pushliteral(L, "output");
          lua_rawget(L, pass_tbl_idx);
          if (lua_type(L, -1) == LUA_TSTRING) {
            std::size_t len = 0U;
            const char* s = lua_tolstring(L, -1, &len);
            pass.output.assign(s != nullptr ? s : "", len);
          }
          lua_pop(L, 1);

          lua_pushliteral(L, "uniforms");
          lua_rawget(L, pass_tbl_idx);
          const int uniforms_idx = (lua_type(L, -1) == LUA_TTABLE) ? lua_gettop(L) : 0;
          const ErrorCode pack_err = pack_uniform_table(L, uniforms_idx, pkg.manifest, *ctx->sys,
                                                        ctx->working_color_is_linear,
                                                        pass.uniform_bytes, ctx->plan.warnings);
          lua_pop(L, 1);
          if (pack_err != ErrorCode::none) {
            ctx->status = pack_err;
            return 0;
          }

          lua_pushliteral(L, "inputs");
          lua_rawget(L, pass_tbl_idx);
          if (lua_type(L, -1) == LUA_TTABLE) {
            apply_pass_input_overrides(L, -1, pkg.manifest, pass.textures);
          } else {
            detail::copy_manifest_textures(pkg.manifest, pass.textures);
          }
          lua_pop(L, 1);  // inputs
          lua_pop(L, 1);  // pass_tbl
        }
        return 0;
      }
      lua_pop(L, 1);  // pop nil/non-table passes

      // Single-pass return `{ u_xxx = ... }`.
      PassDispatch& pass = ctx->plan.passes.emplace_back();
      pass.shader_name.clear();
      pass.scale = 1.0F;
      pass.output = "final";
      const ErrorCode pack_err =
          pack_uniform_table(L, result_idx, pkg.manifest, *ctx->sys, ctx->working_color_is_linear,
                             pass.uniform_bytes, ctx->plan.warnings);
      if (pack_err != ErrorCode::none) {
        ctx->status = pack_err;
        return 0;
      }
      detail::copy_manifest_textures(pkg.manifest, pass.textures);
      return 0;
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS) || defined(_CPPUNWIND)
    } catch (...) {
      lua_sethook(L, nullptr, 0, 0);
      ctx->status = ErrorCode::render_failed;
      ctx->detail_error = "host exception during Lua evaluation";
      return 0;
    }
#endif
  }

  void recover_from_memory_pressure_locked() noexcept {
    if (L == nullptr) {
      return;
    }
    lua_gc(L, LUA_GCCOLLECT, 0);
    if (vm_state.used_bytes > (vm_state.max_memory_bytes * 3U) / 4U) {
      destroy_vm_locked();
    }
  }

  core::Expected<EffectEvalPlan> evaluate_locked(const EffectPackage& package,
                                                 const SystemUniforms& sys,
                                                 const EvaluatedArgs& args,
                                                 bool working_color_is_linear) {
    if (!package.manifest.script.has_value()) {
      return ErrorCode::invalid_argument;
    }
    const EffectScriptDecl& script = *package.manifest.script;
    if (script.engine != "lua54") {
      last_error = "unsupported script engine '" + script.engine + "'";
      return ErrorCode::unsupported_format;
    }
    if (package.script_source.empty()) {
      last_error = "empty Lua script source for '" + script.entry + "'";
      return ErrorCode::invalid_argument;
    }

    if (!ensure_vm_locked()) {
      return ErrorCode::render_failed;
    }

    EvalCallContext ctx;
    ctx.impl = this;
    ctx.package = &package;
    ctx.sys = &sys;
    ctx.args = &args;
    ctx.working_color_is_linear = working_color_is_linear;
    ctx.cache_key = !package.sha256.empty() ? package.sha256 : sha256_hex(package.script_source);
    ctx.chunk_name = "@" + script.entry;
    ctx.fn_name = script.function.empty() ? std::string("eval") : script.function;

    vm_state.instruction_limit_hit = false;
    vm_state.memory_limit_hit = false;

    lua_settop(L, 0);
    lua_pushcfunction(L, &protected_eval_entry);
    lua_pushlightuserdata(L, &ctx);
    const int rc = lua_pcall(L, 1, 0, 0);

    // Always disarm hook, capture error message if needed, clear stack, and detach ephemeral _ENV
    // from the cached chunk upvalue #1 so it can be collected immediately.
    lua_sethook(L, nullptr, 0, 0);

    if (rc != LUA_OK) {
      if (lua_gettop(L) > 0 && lua_type(L, -1) == LUA_TSTRING) {
        std::size_t len = 0U;
        const char* msg = lua_tolstring(L, -1, &len);
        last_error.assign(msg != nullptr ? msg : "lua runtime error", len);
      } else if (rc == LUA_ERRMEM || vm_state.memory_limit_hit) {
        last_error = "memory limit exceeded";
      } else {
        last_error = "lua runtime error";
      }
    }

    lua_settop(L, 0);
    if (ctx.active_chunk_ref != LUA_NOREF) {
      lua_rawgeti(L, LUA_REGISTRYINDEX, ctx.active_chunk_ref);
      if (lua_type(L, -1) == LUA_TFUNCTION) {
        lua_pushnil(L);
        lua_setupvalue(L, -2, 1);
      }
      lua_pop(L, 1);
    }

    const bool hit_instr = vm_state.instruction_limit_hit;
    const bool hit_mem = (rc == LUA_ERRMEM) || vm_state.memory_limit_hit;

    if (rc != LUA_OK) {
      if (hit_mem) {
        recover_from_memory_pressure_locked();
      } else {
        lua_gc(L, LUA_GCSTEP, std::max(config.gc_step_size_kb, 1));
      }
      return hit_instr ? ErrorCode::timeout : ErrorCode::render_failed;
    }

    if (hit_mem) {
      recover_from_memory_pressure_locked();
    } else {
      lua_gc(L, LUA_GCSTEP, config.gc_step_size_kb);
    }

    if (ctx.status != ErrorCode::none) {
      last_error = ctx.detail_error;
      return ctx.status;
    }

    last_error.clear();
    return std::move(ctx.plan);
  }

  LuaSandboxConfig config;
  mutable std::mutex mutex;
  VmRuntimeState vm_state;
  lua_State* L = nullptr;
  int env_mt_ref = LUA_NOREF;
  std::unordered_map<std::string, int> chunk_refs;
  std::deque<std::string> chunk_order;
  std::string last_error;
};

LuaEffectParamEvaluator::LuaEffectParamEvaluator(LuaSandboxConfig config)
    : impl_(std::make_unique<Impl>(config)) {}

LuaEffectParamEvaluator::~LuaEffectParamEvaluator() = default;
LuaEffectParamEvaluator::LuaEffectParamEvaluator(LuaEffectParamEvaluator&&) noexcept = default;
LuaEffectParamEvaluator& LuaEffectParamEvaluator::operator=(LuaEffectParamEvaluator&&) noexcept =
    default;

core::Expected<EffectEvalPlan> LuaEffectParamEvaluator::evaluate(
    const EffectPackage& package, const SystemUniforms& sys, const EvaluatedArgs& args,
    bool working_color_is_linear) const {
  // Zero-overhead fast path: scriptless packages bypass Lua & mutex completely.
  if (!package.manifest.script.has_value()) {
    return direct_fallback_.evaluate(package, sys, args, working_color_is_linear);
  }
  if (!impl_) {
    return ErrorCode::not_ready;
  }
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->evaluate_locked(package, sys, args, working_color_is_linear);
}

std::size_t LuaEffectParamEvaluator::current_memory_bytes() const noexcept {
  if (!impl_) {
    return 0U;
  }
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->vm_state.used_bytes;
}

std::string LuaEffectParamEvaluator::last_error_message() const {
  if (!impl_) {
    return {};
  }
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->last_error;
}

}  // namespace yacut::effect
