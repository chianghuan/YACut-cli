// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/effect/lua_dsl_svg.hpp"

#include <cstdio>
#include <string>
#include <string_view>
#include <utility>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include "yacut/effect/effect_manifest.hpp"
#include "yacut/effect/lua_dsl_internal.hpp"
#include "yacut/vector/svg_document.hpp"
#include "yacut/vector/vector_scene.hpp"

namespace yacut::effect::dsl {
namespace {

bool parse_svg_xml_to_scene(std::string_view xml_sv, vector::VectorScene& out_scene,
                            char* err_buf, std::size_t err_cap) {
  auto doc = vector::SvgDocument::parse(xml_sv);
  if (!doc.has_value() || !doc.value().valid()) {
    std::snprintf(err_buf, err_cap, "invalid or unsupported SVG XML");
    return false;
  }
  vector::VectorScene scene = vector::VectorScene::from_svg(doc.value());
  if (!scene.valid()) {
    std::snprintf(err_buf, err_cap, "failed to record SVG document into VectorScene");
    return false;
  }
  out_scene = std::move(scene);
  return true;
}

int lua_svg_escape(lua_State* L) {
  if (lua_type(L, 1) != LUA_TSTRING && lua_type(L, 1) != LUA_TNUMBER) {
    return luaL_error(L, "svg.escape: expected string argument");
  }
  std::size_t len = 0U;
  const char* src = lua_tolstring(L, 1, &len);
  if (src == nullptr || len == 0U) {
    lua_pushliteral(L, "");
    return 1;
  }

  luaL_Buffer buf;
  luaL_buffinit(L, &buf);
  for (std::size_t i = 0U; i < len; ++i) {
    switch (src[i]) {
      case '&':
        luaL_addlstring(&buf, "&amp;", 5U);
        break;
      case '<':
        luaL_addlstring(&buf, "&lt;", 4U);
        break;
      case '>':
        luaL_addlstring(&buf, "&gt;", 4U);
        break;
      case '"':
        luaL_addlstring(&buf, "&quot;", 6U);
        break;
      case '\'':
        luaL_addlstring(&buf, "&#39;", 5U);
        break;
      default:
        luaL_addchar(&buf, src[i]);
        break;
    }
  }
  luaL_pushresult(&buf);
  return 1;
}

int lua_svg_render(lua_State* L) {
  if (lua_type(L, 1) != LUA_TSTRING) {
    return luaL_error(L, "svg.render: expected SVG XML string");
  }
  notify_canvas_dsl_used(L);
  std::size_t len = 0U;
  const char* xml_ptr = lua_tolstring(L, 1, &len);

  char err_buf[256]{};
  vector::VectorScene scene;
  const bool ok = parse_svg_xml_to_scene(std::string_view(xml_ptr != nullptr ? xml_ptr : "", len),
                                         scene, err_buf, sizeof(err_buf));
  if (!ok) {
    return luaL_error(L, "svg.render: %s", err_buf);
  }
  push_vector_scene(L, std::move(scene));
  return 1;
}

int lua_svg_cache(lua_State* L) {
  if (lua_type(L, 1) != LUA_TSTRING) {
    return luaL_error(L, "svg.cache: 1st argument 'key' must be a string");
  }
  const int arg2_type = lua_type(L, 2);
  if (arg2_type != LUA_TSTRING && arg2_type != LUA_TFUNCTION) {
    return luaL_error(L, "svg.cache: 2nd argument must be an SVG XML string or builder function");
  }
  notify_canvas_dsl_used(L);

  LuaDslEvalSession* sess = get_active_session(L);
  if (sess == nullptr || sess->caches == nullptr) {
    return luaL_error(L, "svg.cache: inactive evaluation session");
  }

  std::size_t klen = 0U;
  const char* kptr = lua_tolstring(L, 1, &klen);

  // Check LRU cache first before executing any builder closure or XML parse.
  {
    std::string full_key;
    full_key.reserve(sess->package_cache_key.size() + klen + 6U);
    full_key.append(sess->package_cache_key);
    full_key.append("\0svg:", 5U);
    full_key.append(kptr != nullptr ? kptr : "", klen);
    if (const vector::VectorScene* hit = sess->caches->find_vector_scene(full_key);
        hit != nullptr && hit->valid()) {
      push_vector_scene(L, *hit);
      return 1;
    }
  }

  if (arg2_type == LUA_TFUNCTION) {
    lua_pushvalue(L, 2);
    lua_call(L, 0, 1);
  } else {
    lua_pushvalue(L, 2);
  }

  char err_buf[256]{};
  vector::VectorScene built;
  bool ok = false;
  if (const vector::VectorScene* ud_scene = try_get_vector_scene(L, -1); ud_scene != nullptr) {
    if (ud_scene->valid()) {
      built = *ud_scene;
      ok = true;
    } else {
      std::snprintf(err_buf, sizeof(err_buf), "builder returned invalid VectorScene");
    }
  } else if (lua_type(L, -1) == LUA_TSTRING) {
    std::size_t xlen = 0U;
    const char* xptr = lua_tolstring(L, -1, &xlen);
    ok = parse_svg_xml_to_scene(std::string_view(xptr != nullptr ? xptr : "", xlen), built,
                                err_buf, sizeof(err_buf));
  } else {
    std::snprintf(err_buf, sizeof(err_buf),
                  "builder function must return an SVG XML string or VectorScene");
  }
  lua_pop(L, 1);

  if (!ok) {
    return luaL_error(L, "svg.cache: %s", err_buf);
  }

  {
    std::string full_key;
    full_key.reserve(sess->package_cache_key.size() + klen + 6U);
    full_key.append(sess->package_cache_key);
    full_key.append("\0svg:", 5U);
    full_key.append(kptr != nullptr ? kptr : "", klen);
    sess->caches->put_vector_scene(std::move(full_key), built);
  }
  push_vector_scene(L, std::move(built));
  return 1;
}

int lua_svg_asset(lua_State* L) {
  if (lua_type(L, 1) != LUA_TSTRING) {
    return luaL_error(L, "svg.asset: expected relative asset path string");
  }
  notify_canvas_dsl_used(L);

  LuaDslEvalSession* sess = get_active_session(L);
  if (sess == nullptr) {
    return luaL_error(L, "svg.asset: inactive evaluation session");
  }

  std::size_t plen = 0U;
  const char* pptr = lua_tolstring(L, 1, &plen);

  char err_buf[320]{};
  vector::VectorScene scene;
  bool ok = false;
  {
    std::string err;
    auto loaded = load_package_svg_asset_scene(
        *sess, std::string_view(pptr != nullptr ? pptr : "", plen), &err);
    if (loaded.has_value()) {
      scene = std::move(loaded.value());
      ok = true;
    } else {
      std::snprintf(err_buf, sizeof(err_buf), "%s", err.c_str());
    }
  }
  if (!ok) {
    return luaL_error(L, "svg.asset: %s", err_buf);
  }
  push_vector_scene(L, std::move(scene));
  return 1;
}

}  // namespace

core::Expected<vector::VectorScene> load_package_svg_asset_scene(LuaDslEvalSession& session,
                                                                 std::string_view rel_path,
                                                                 std::string* err_out) {
  auto fail = [&](std::string msg) -> core::Expected<vector::VectorScene> {
    if (err_out != nullptr) {
      *err_out = std::move(msg);
    }
    return core::ErrorCode::invalid_argument;
  };

  if (!is_safe_relative_package_path(rel_path)) {
    return fail("unsafe or empty package asset path '" + std::string(rel_path) + "'");
  }
  if (session.package == nullptr) {
    return fail("no active EffectPackage");
  }

  std::string cache_key;
  if (session.caches != nullptr) {
    cache_key.reserve(session.package_cache_key.size() + rel_path.size() + 8U);
    cache_key.append(session.package_cache_key);
    cache_key.append("\0asset:", 7U);
    cache_key.append(rel_path.data(), rel_path.size());
    if (const vector::VectorScene* hit = session.caches->find_vector_scene(cache_key);
        hit != nullptr && hit->valid()) {
      return *hit;
    }
  }

  const auto& assets = session.package->assets;
  auto it = assets.find(std::string(rel_path));
  if (it == assets.end() && rel_path.find('/') == std::string_view::npos) {
    it = assets.find("assets/" + std::string(rel_path));
    if (it == assets.end()) {
      it = assets.find("svgs/" + std::string(rel_path));
    }
  }
  if (it == assets.end()) {
    return fail("package SVG asset '" + std::string(rel_path) + "' not found");
  }

  const std::string_view xml_sv(reinterpret_cast<const char*>(it->second.data()),
                                it->second.size());
  auto doc = vector::SvgDocument::parse(xml_sv);
  if (!doc.has_value() || !doc.value().valid()) {
    return fail("failed to parse package SVG asset '" + std::string(rel_path) + "'");
  }
  vector::VectorScene scene = vector::VectorScene::from_svg(doc.value());
  if (!scene.valid()) {
    return fail("failed to record package SVG asset '" + std::string(rel_path) + "'");
  }
  if (session.caches != nullptr) {
    session.caches->put_vector_scene(std::move(cache_key), scene);
  }
  return scene;
}

void register_svg_module(lua_State* L, int stdlib_idx) {
  const int abs_stdlib = lua_absindex(L, stdlib_idx);
  lua_createtable(L, 0, 4);
  const int svg_idx = lua_gettop(L);

  lua_pushcfunction(L, &lua_svg_render);
  lua_setfield(L, svg_idx, "render");
  lua_pushcfunction(L, &lua_svg_escape);
  lua_setfield(L, svg_idx, "escape");
  lua_pushcfunction(L, &lua_svg_cache);
  lua_setfield(L, svg_idx, "cache");
  lua_pushcfunction(L, &lua_svg_asset);
  lua_setfield(L, svg_idx, "asset");

  push_readonly_proxy(L, svg_idx);
  lua_setfield(L, abs_stdlib, "svg");
  lua_pop(L, 1);  // pop raw svg table
}

}  // namespace yacut::effect::dsl
