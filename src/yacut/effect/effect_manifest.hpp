// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// .yafx 特效/转场资源包 manifest.json 数据模型与严格 Schema 解析校验。
// 对应 docs/effect_package_design.md 第 4.2、4.4、5.1、7 节（预留 Phase 4 Lua 脚本与
// Phase 5 多 Pass shaders map 扩展位）。

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "yacut/core/animation/anim_track.hpp"
#include "yacut/core/error.hpp"

namespace yacut::effect {

inline constexpr std::uint32_t kSupportedManifestSchemaVersion = 1U;
inline constexpr double kMaxBoundsPaddingPx = 2048.0;

enum class EffectKind : std::uint8_t {
  transition = 0,
  filter = 1,
  generator = 2,
};

enum class TextureSource : std::uint8_t {
  input_a = 0,
  input_b = 1,
  package_asset = 2,
  prev_pass = 3,
  builtin = 4,
};

enum class TextureColorMode : std::uint8_t {
  data = 0,
  working_color = 1,
};

enum class SamplerFilter : std::uint8_t {
  linear = 0,
  nearest = 1,
};

enum class SamplerAddress : std::uint8_t {
  clamp_to_edge = 0,
  repeat = 1,
  mirrored_repeat = 2,
};

enum class UniformFieldType : std::uint8_t {
  f32 = 0,
  i32 = 1,
  u32 = 2,
  boolean = 3,
  vec2 = 4,
  vec3 = 5,
  vec4 = 6,
  ivec2 = 7,
  ivec3 = 8,
  ivec4 = 9,
  uvec2 = 10,
  uvec3 = 11,
  uvec4 = 12,
  mat2 = 13,
  mat3 = 14,
  mat4 = 15,
};

// Uniform 字段可选色彩空间标注（用于 vec3/vec4 颜色在 linear 工作空间下的 sRGB->Linear 转换）：
// - unspecified: 若关联到 AnimValueType::color_rgba 参数则按 srgb 转换，否则保持原值；
// - linear: 显式声明为线性数据，不做 sRGB 转换；
// - srgb: 显式声明为 UI sRGB 颜色，在 working_color_is_linear 时对 RGB 执行 srgb_to_linear（Alpha 保持线性）。
enum class UniformColorSpace : std::uint8_t {
  unspecified = 0,
  linear = 1,
  srgb = 2,
};

std::optional<EffectKind> parse_effect_kind(std::string_view name) noexcept;
std::optional<TextureSource> parse_texture_source(std::string_view name) noexcept;
std::optional<TextureColorMode> parse_texture_color_mode(std::string_view name) noexcept;
std::optional<SamplerFilter> parse_sampler_filter(std::string_view name) noexcept;
std::optional<SamplerAddress> parse_sampler_address(std::string_view name) noexcept;
std::optional<UniformFieldType> parse_uniform_field_type(std::string_view name) noexcept;
std::optional<UniformColorSpace> parse_uniform_color_space(std::string_view name) noexcept;

// 返回 Uniform 字段在 std140 布局下至少占用的字节数。
std::uint32_t uniform_field_std140_size(UniformFieldType type) noexcept;

// 校验包内相对路径安全性（拒绝绝对路径、反斜杠、驱动器前缀、`.`/`..` 目录穿越、NUL 字节）。
bool is_safe_relative_package_path(std::string_view path) noexcept;

struct EffectParamDecl {
  std::string name;
  core::AnimValueType type = core::AnimValueType::f64;
  core::EvaluatedValue default_value = 0.0;
  std::optional<double> min_value;
  std::optional<double> max_value;
  bool animatable = true;

  bool operator==(const EffectParamDecl&) const noexcept = default;
};

struct EffectTextureSlot {
  std::uint32_t binding = 0;
  std::string name;
  TextureSource source = TextureSource::input_a;
  std::string path;  // source == package_asset 时为包内相对路径
  TextureColorMode color_mode = TextureColorMode::data;
  SamplerFilter filter = SamplerFilter::linear;
  SamplerAddress address = SamplerAddress::clamp_to_edge;

  bool operator==(const EffectTextureSlot&) const noexcept = default;
};

struct UniformFieldLayout {
  std::string name;
  UniformFieldType type = UniformFieldType::f32;
  std::uint32_t offset = 0;
  std::uint32_t size = 0;
  bool is_system = false;
  std::string param;  // 非空时映射到草稿 params.effects[id].args[param]；为空时默认等于 name
  UniformColorSpace color_space = UniformColorSpace::unspecified;

  std::string_view effective_param_name() const noexcept {
    return param.empty() ? std::string_view(name) : std::string_view(param);
  }

  bool operator==(const UniformFieldLayout&) const noexcept = default;
};

struct UniformBufferLayout {
  std::uint32_t binding = 0;
  std::uint32_t size_bytes = 0;
  std::vector<UniformFieldLayout> fields;

  bool operator==(const UniformBufferLayout&) const noexcept = default;
};

struct EffectShaderEntry {
  std::string vulkan_spv;
  std::string metal_macos_lib;
  std::string metal_ios_lib;
  std::string metal_msl;
  std::string entry_point = "frag_main";
  // Phase 5 多 Pass：命名着色器可独立声明各自的 textures[] 与 uniform_buffer；
  // 缺省（std::nullopt）时回退顶层 manifest.textures / manifest.uniform_buffer。
  std::optional<std::vector<EffectTextureSlot>> textures;
  std::optional<UniformBufferLayout> uniform_buffer;

  bool empty() const noexcept {
    return vulkan_spv.empty() && metal_macos_lib.empty() && metal_ios_lib.empty() &&
           metal_msl.empty();
  }

  bool operator==(const EffectShaderEntry&) const noexcept = default;
};

// 可选 Lua 5.4 参数脚本声明块。
struct EffectScriptDecl {
  std::string engine;
  std::string entry;
  std::string function = "eval";

  bool operator==(const EffectScriptDecl&) const noexcept = default;
};

// 特效静态最坏外扩（画布逻辑像素，单边合法范围 [0.0, 2048.0]）。
struct BoundsPadding {
  double top = 0.0;
  double right = 0.0;
  double bottom = 0.0;
  double left = 0.0;

  bool is_zero() const noexcept {
    return top == 0.0 && right == 0.0 && bottom == 0.0 && left == 0.0;
  }
  bool operator==(const BoundsPadding&) const noexcept = default;
};

// NOLINTNEXTLINE(bugprone-exception-escape) — MSVC std::unordered_map move ctor is not noexcept
struct EffectManifest {
  std::uint32_t schema_version = kSupportedManifestSchemaVersion;
  std::string id;
  std::string version;
  EffectKind kind = EffectKind::transition;
  BoundsPadding bounds_padding;
  EffectShaderEntry entry_shader;
  // Phase 5 多 Pass：按命名索引多个着色器。
  std::unordered_map<std::string, EffectShaderEntry> shaders;
  // 可选 Lua 5.4 参数脚本声明。
  std::optional<EffectScriptDecl> script;
  std::vector<EffectParamDecl> params;
  std::vector<EffectTextureSlot> textures;
  UniformBufferLayout uniform_buffer;

  const EffectParamDecl* find_param(std::string_view name) const noexcept;
  // 按名称查找着色器条目：shader_name 为空返回 entry_shader（若非空），否则查 shaders[name]。
  const EffectShaderEntry* find_shader(std::string_view shader_name) const noexcept;
  // 返回指定着色器的有效 UBO 布局（优先着色器私有 uniform_buffer，缺省回退顶层 manifest.uniform_buffer）。
  const UniformBufferLayout& shader_uniform_buffer(std::string_view shader_name) const noexcept;
  // 返回指定着色器的有效纹理槽位表（优先着色器私有 textures，缺省回退顶层 manifest.textures）。
  const std::vector<EffectTextureSlot>& shader_textures(
      std::string_view shader_name) const noexcept;
};

// 解析并校验 manifest.json；warnings 可选，用于收集非致命提示。
core::Expected<EffectManifest> parse_effect_manifest(
    std::string_view json_text, std::vector<std::string>* warnings = nullptr);

}  // namespace yacut::effect
