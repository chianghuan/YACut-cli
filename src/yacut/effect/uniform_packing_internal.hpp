// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 内部共享工具头：std140 Uniform 字节打包、系统 Uniform 注入、色彩空间线性化判定与纹理槽位映射。
// 由 DirectUniformEvaluator 与 LuaEffectParamEvaluator 共用单一事实源（SSOT），消除重复代码与
// 色彩行为分歧。

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <utility>
#include <vector>

#include "yacut/core/color_math.hpp"
#include "yacut/core/numeric_cast.hpp"
#include "yacut/effect/effect_evaluator.hpp"

namespace yacut::effect::detail {

inline bool field_fits_in_ubo(const UniformFieldLayout& field, std::size_t ubo_bytes) noexcept {
  const std::uint32_t required = uniform_field_std140_size(field.type);
  return static_cast<std::uint64_t>(field.offset) + static_cast<std::uint64_t>(required) <=
         static_cast<std::uint64_t>(ubo_bytes);
}

inline void apply_srgb_to_linear_rgb(float* rgb) noexcept {
  rgb[0] = core::color_math::srgb_to_linear(rgb[0]);
  rgb[1] = core::color_math::srgb_to_linear(rgb[1]);
  rgb[2] = core::color_math::srgb_to_linear(rgb[2]);
}

template <typename T>
inline void write_bytes(std::vector<std::byte>& dst, std::uint32_t offset,
                        const T& value) noexcept {
  if (static_cast<std::size_t>(offset) > dst.size() ||
      sizeof(T) > dst.size() - static_cast<std::size_t>(offset)) {
    return;
  }
  std::memcpy(dst.data() + offset, &value, sizeof(T));
}

inline bool pack_system_field(const UniformFieldLayout& field, const SystemUniforms& sys,
                              std::vector<std::byte>& dst) noexcept {
  const std::string_view n = field.name;
  if ((n == "u_progress" || n == "progress") && field.type == UniformFieldType::f32) {
    write_bytes(dst, field.offset, sys.progress);
    return true;
  }
  if ((n == "u_duration_sec" || n == "duration_sec") && field.type == UniformFieldType::f32) {
    write_bytes(dst, field.offset, sys.duration_sec);
    return true;
  }
  if ((n == "u_resolution" || n == "resolution") && field.type == UniformFieldType::vec2) {
    const float res[2] = {sys.width, sys.height};
    write_bytes(dst, field.offset, res);
    return true;
  }
  if ((n == "u_aspect" || n == "aspect") && field.type == UniformFieldType::f32) {
    write_bytes(dst, field.offset, sys.aspect());
    return true;
  }
  return false;
}

inline bool field_needs_srgb_to_linear(const EffectManifest& manifest,
                                       const UniformFieldLayout& field,
                                       bool working_color_is_linear) noexcept {
  if (!working_color_is_linear) {
    return false;
  }
  if (field.type != UniformFieldType::vec4 && field.type != UniformFieldType::vec3) {
    return false;
  }
  if (field.color_space == UniformColorSpace::linear) {
    return false;
  }
  if (field.color_space == UniformColorSpace::srgb) {
    return true;
  }
  const EffectParamDecl* decl = manifest.find_param(field.effective_param_name());
  if (decl == nullptr && field.param.empty() && field.name.size() > 2U &&
      field.name[0] == 'u' && field.name[1] == '_') {
    decl = manifest.find_param(std::string_view(field.name).substr(2U));
  }
  return decl != nullptr && decl->type == core::AnimValueType::color_rgba;
}

inline bool pack_evaluated_value(const EffectManifest& manifest, const UniformFieldLayout& field,
                                 const core::EvaluatedValue& value, bool working_color_is_linear,
                                 std::vector<std::byte>& dst) noexcept {
  switch (field.type) {
    case UniformFieldType::f32: {
      if (const auto* d = std::get_if<double>(&value)) {
        const float f = core::clamp_double_to_float(*d);
        write_bytes(dst, field.offset, f);
        return true;
      }
      return false;
    }
    case UniformFieldType::i32: {
      if (const auto* i = std::get_if<std::int64_t>(&value)) {
        const auto v = static_cast<std::int32_t>(*i);
        write_bytes(dst, field.offset, v);
        return true;
      }
      if (const auto* b = std::get_if<bool>(&value)) {
        const std::int32_t v = *b ? 1 : 0;
        write_bytes(dst, field.offset, v);
        return true;
      }
      return false;
    }
    case UniformFieldType::u32: {
      if (const auto* i = std::get_if<std::int64_t>(&value)) {
        const auto v = static_cast<std::uint32_t>(*i);
        write_bytes(dst, field.offset, v);
        return true;
      }
      if (const auto* b = std::get_if<bool>(&value)) {
        const std::uint32_t v = *b ? 1U : 0U;
        write_bytes(dst, field.offset, v);
        return true;
      }
      return false;
    }
    case UniformFieldType::boolean: {
      if (const auto* b = std::get_if<bool>(&value)) {
        const std::uint32_t v = *b ? 1U : 0U;
        write_bytes(dst, field.offset, v);
        return true;
      }
      return false;
    }
    case UniformFieldType::vec2: {
      if (const auto* v = std::get_if<core::Vec2>(&value)) {
        const float out[2] = {core::clamp_double_to_float(v->x),
                              core::clamp_double_to_float(v->y)};
        write_bytes(dst, field.offset, out);
        return true;
      }
      return false;
    }
    case UniformFieldType::vec3: {
      if (const auto* v = std::get_if<core::Vec3>(&value)) {
        float out[3] = {core::clamp_double_to_float(v->x), core::clamp_double_to_float(v->y),
                        core::clamp_double_to_float(v->z)};
        if (field_needs_srgb_to_linear(manifest, field, working_color_is_linear)) {
          apply_srgb_to_linear_rgb(out);
        }
        write_bytes(dst, field.offset, out);
        return true;
      }
      return false;
    }
    case UniformFieldType::vec4: {
      if (const auto* c = std::get_if<core::ColorRGBA>(&value)) {
        float out[4]{c->r, c->g, c->b, c->a};
        if (working_color_is_linear && field.color_space != UniformColorSpace::linear) {
          apply_srgb_to_linear_rgb(out);
        }
        write_bytes(dst, field.offset, out);
        return true;
      }
      if (const auto* v = std::get_if<core::Vec4>(&value)) {
        float out[4] = {core::clamp_double_to_float(v->x), core::clamp_double_to_float(v->y),
                        core::clamp_double_to_float(v->z), core::clamp_double_to_float(v->w)};
        if (field_needs_srgb_to_linear(manifest, field, working_color_is_linear)) {
          apply_srgb_to_linear_rgb(out);
        }
        write_bytes(dst, field.offset, out);
        return true;
      }
      return false;
    }
    case UniformFieldType::ivec2:
    case UniformFieldType::ivec3:
    case UniformFieldType::ivec4:
    case UniformFieldType::uvec2:
    case UniformFieldType::uvec3:
    case UniformFieldType::uvec4:
    case UniformFieldType::mat2:
    case UniformFieldType::mat3:
    case UniformFieldType::mat4:
      return false;
  }
  return false;
}

inline void copy_texture_slots(const std::vector<EffectTextureSlot>& slots,
                               std::vector<PassTextureBinding>& out_textures) {
  out_textures.clear();
  out_textures.reserve(slots.size());
  for (const EffectTextureSlot& slot : slots) {
    PassTextureBinding binding;
    binding.binding = slot.binding;
    binding.name = slot.name;
    binding.source = slot.source;
    binding.resource_ref = slot.path;
    binding.filter = slot.filter;
    binding.address = slot.address;
    out_textures.push_back(std::move(binding));
  }
}

inline void copy_manifest_textures(const EffectManifest& manifest,
                                   std::vector<PassTextureBinding>& out_textures,
                                   std::string_view shader_name = {}) {
  copy_texture_slots(manifest.shader_textures(shader_name), out_textures);
}

}  // namespace yacut::effect::detail
