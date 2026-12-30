// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// yacut_effect 内部 Lua 5.4 双模矢量/动效 DSL 共享会话、LRU 缓存与只读代理工具头。
// 仅供 src/yacut/effect/lua_*.cpp 包含，严禁暴露至公开头文件，且零 <Sk*.h> 头文件依赖。

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

struct lua_State;

#include "yacut/effect/effect_evaluator.hpp"
#include "yacut/text/font_registry.hpp"
#include "yacut/text/text_layout.hpp"
#include "yacut/vector/svg_document.hpp"
#include "yacut/vector/vector_path.hpp"
#include "yacut/vector/vector_scene.hpp"
#include "yacut/vector/vector_shader.hpp"
#include "yacut/vector/vector_text.hpp"

namespace yacut::effect::dsl {

inline constexpr const char* kMtVectorScene = "yacut.dsl.vector_scene";
inline constexpr const char* kMtVectorPath = "yacut.dsl.vector_path";
inline constexpr const char* kMtVectorShader = "yacut.dsl.vector_shader";
inline constexpr const char* kMtCanvasCtx = "yacut.dsl.canvas_ctx";

struct TextLayoutCacheKey {
  std::string text;
  std::string font_family;
  std::string font_asset_id;
  std::string language;
  std::uint32_t font_size_bits = 0;
  std::uint32_t line_height_bits = 0;
  std::uint32_t letter_spacing_bits = 0;
  std::uint32_t max_width_bits = 0;
  std::uint16_t font_weight = 400;
  std::uint32_t max_lines = 0;
  std::uint8_t align = 0;
  std::uint8_t wrap_mode = 0;
  std::uint8_t direction = 0;
  bool italic = false;
  const void* font_state_tag = nullptr;

  bool operator==(const TextLayoutCacheKey&) const noexcept = default;
};

struct TextLayoutCacheKeyHash {
  std::size_t operator()(const TextLayoutCacheKey& k) const noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    auto mix = [&](std::uint64_t v) noexcept { h = (h ^ v) * 1099511628211ULL; };
    auto mix_sv = [&](std::string_view sv) noexcept {
      for (unsigned char ch : sv) {
        mix(ch);
      }
      mix(sv.size());
    };
    mix_sv(k.text);
    mix_sv(k.font_family);
    mix_sv(k.font_asset_id);
    mix_sv(k.language);
    mix(k.font_size_bits);
    mix(k.line_height_bits);
    mix(k.letter_spacing_bits);
    mix(k.max_width_bits);
    mix(k.font_weight);
    mix(k.max_lines);
    mix((static_cast<std::uint64_t>(k.align) << 16U) |
        (static_cast<std::uint64_t>(k.wrap_mode) << 8U) |
        (static_cast<std::uint64_t>(k.direction) << 1U) | (k.italic ? 1ULL : 0ULL));
    mix(reinterpret_cast<std::uintptr_t>(k.font_state_tag));
    return static_cast<std::size_t>(h);
  }
};

struct LuaDslPersistentCaches {
  std::size_t max_vector_items = 64U;
  std::size_t max_text_layouts = 128U;

  using VecEntry = std::pair<std::string, vector::VectorScene>;
  std::list<VecEntry> vec_lru;
  std::unordered_map<std::string, std::list<VecEntry>::iterator> vec_index;

  using TextEntry = std::pair<TextLayoutCacheKey, std::shared_ptr<const text::CachedTextLayout>>;
  std::list<TextEntry> text_lru;
  std::unordered_map<TextLayoutCacheKey, std::list<TextEntry>::iterator, TextLayoutCacheKeyHash>
      text_index;

  std::optional<text::FontRegistrySnapshot> custom_fonts;

  const vector::VectorScene* find_vector_scene(const std::string& full_key) noexcept {
    const auto it = vec_index.find(full_key);
    if (it == vec_index.end()) {
      return nullptr;
    }
    vec_lru.splice(vec_lru.begin(), vec_lru, it->second);
    return &it->second->second;
  }

  void put_vector_scene(std::string full_key, vector::VectorScene scene) {
    if (max_vector_items == 0U || !scene.valid()) {
      return;
    }
    if (const auto it = vec_index.find(full_key); it != vec_index.end()) {
      it->second->second = std::move(scene);
      vec_lru.splice(vec_lru.begin(), vec_lru, it->second);
      return;
    }
    vec_lru.emplace_front(std::move(full_key), std::move(scene));
    vec_index.emplace(vec_lru.front().first, vec_lru.begin());
    while (vec_lru.size() > max_vector_items) {
      vec_index.erase(vec_lru.back().first);
      vec_lru.pop_back();
    }
  }

  std::shared_ptr<const text::CachedTextLayout> find_text_layout(
      const TextLayoutCacheKey& key) noexcept {
    const auto it = text_index.find(key);
    if (it == text_index.end()) {
      return nullptr;
    }
    text_lru.splice(text_lru.begin(), text_lru, it->second);
    return it->second->second;
  }

  void put_text_layout(TextLayoutCacheKey key,
                       std::shared_ptr<const text::CachedTextLayout> layout) {
    if (max_text_layouts == 0U || !layout) {
      return;
    }
    if (const auto it = text_index.find(key); it != text_index.end()) {
      it->second->second = std::move(layout);
      text_lru.splice(text_lru.begin(), text_lru, it->second);
      return;
    }
    text_lru.emplace_front(std::move(key), std::move(layout));
    text_index.emplace(text_lru.front().first, text_lru.begin());
    while (text_lru.size() > max_text_layouts) {
      text_index.erase(text_lru.back().first);
      text_lru.pop_back();
    }
  }
};

struct LuaDslBuilderSlot {
  std::unique_ptr<vector::VectorSceneBuilder> builder;
  float width = 0.0F;
  float height = 0.0F;
  bool active = false;
};

struct LuaDslEvalSession {
  std::uint64_t session_token = 0;
  const EffectPackage* package = nullptr;
  const SystemUniforms* sys = nullptr;
  std::string package_cache_key;
  bool working_color_is_linear = true;
  LuaDslPersistentCaches* caches = nullptr;
  std::vector<LuaDslBuilderSlot> builders;
  void (*upgrade_canvas_budget_fn)(lua_State* L, void* owner) = nullptr;
  void* budget_owner = nullptr;
};

struct LuaVmRuntimeState {
  std::size_t used_bytes = 0U;
  std::size_t max_memory_bytes = std::size_t{2} * 1024U * 1024U;
  bool instruction_limit_hit = false;
  bool memory_limit_hit = false;
  LuaDslEvalSession* active_session = nullptr;
};

LuaVmRuntimeState* get_vm_state(lua_State* L) noexcept;

inline LuaDslEvalSession* get_active_session(lua_State* L) noexcept {
  if (auto* st = get_vm_state(L); st != nullptr) {
    return st->active_session;
  }
  return nullptr;
}

inline void notify_canvas_dsl_used(lua_State* L) noexcept {
  if (auto* sess = get_active_session(L);
      sess != nullptr && sess->upgrade_canvas_budget_fn != nullptr) {
    sess->upgrade_canvas_budget_fn(L, sess->budget_owner);
  }
}

int readonly_table_newindex(lua_State* L);
void push_readonly_proxy(lua_State* L, int target_idx);
void push_deep_readonly_proxy(lua_State* L, int target_idx);
bool push_json_as_readonly_lua(lua_State* L, std::string_view json_str,
                               std::string* err_out = nullptr);
void register_json_module(lua_State* L, int stdlib_idx);

bool read_finite_number(lua_State* L, int idx, double& out) noexcept;
bool read_finite_float(lua_State* L, int idx, float& out) noexcept;

// 支持普通 Lua table 与只读代理表的安全颜色解析：
// - "#RGB" / "#RGBA" / "#RRGGBB" / "#RRGGBBAA"（当 convert_srgb_hex_to_linear 为真时对 RGB 做 srgb_to_linear）
// - {r, g, b [, a]} 或 {r=..., g=..., b=..., a=...}（保留 > 1.0 线性浮点 HDR 能量不截断）
// - "none" / "transparent"
bool parse_dsl_color(lua_State* L, int idx, bool convert_srgb_hex_to_linear,
                     vector::VectorColor4f& out, bool* out_was_srgb_hex = nullptr,
                     bool* out_is_none = nullptr);

void register_dsl_userdata_metatables(lua_State* L);

void push_vector_scene(lua_State* L, vector::VectorScene scene);
const vector::VectorScene* try_get_vector_scene(lua_State* L, int idx) noexcept;

void push_vector_path(lua_State* L, vector::VectorPath path);
const vector::VectorPath* try_get_vector_path(lua_State* L, int idx) noexcept;

void push_vector_shader(lua_State* L, vector::VectorShader shader);
const vector::VectorShader* try_get_vector_shader(lua_State* L, int idx) noexcept;

const text::FontRegistrySnapshot& effective_font_snapshot(const LuaDslEvalSession& session);

}  // namespace yacut::effect::dsl
