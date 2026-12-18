// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/effect/effect_evaluator.hpp"

#include <cstdint>
#include <cstring>
#include <string_view>

#include "yacut/core/color_math.hpp"

namespace yacut::effect {
namespace {

using core::ColorRGBA;
using core::EvaluatedValue;
using core::Vec2;
using core::Vec3;
using core::Vec4;

const NamedEvaluatedArg* find_arg(const EvaluatedArgs& args, std::string_view name) noexcept {
  for (const auto& item : args) {
    if (item.name == name) {
      return &item;
    }
  }
  return nullptr;
}

template <typename T>
void write_bytes(std::vector<std::byte>& dst, std::uint32_t offset, const T& value) noexcept {
  std::memcpy(dst.data() + offset, &value, sizeof(T));
}

bool pack_system_field(const UniformFieldLayout& field, const SystemUniforms& sys,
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

bool pack_evaluated_value(const UniformFieldLayout& field, const EvaluatedValue& value,
                          bool working_color_is_linear, std::vector<std::byte>& dst) noexcept {
  switch (field.type) {
    case UniformFieldType::f32: {
      if (const auto* d = std::get_if<double>(&value)) {
        const auto f = static_cast<float>(*d);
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
      if (const auto* v = std::get_if<Vec2>(&value)) {
        const float out[2] = {static_cast<float>(v->x), static_cast<float>(v->y)};
        write_bytes(dst, field.offset, out);
        return true;
      }
      return false;
    }
    case UniformFieldType::vec3: {
      if (const auto* v = std::get_if<Vec3>(&value)) {
        const float out[3] = {static_cast<float>(v->x), static_cast<float>(v->y),
                              static_cast<float>(v->z)};
        write_bytes(dst, field.offset, out);
        return true;
      }
      return false;
    }
    case UniformFieldType::vec4: {
      if (const auto* c = std::get_if<ColorRGBA>(&value)) {
        float out[4]{c->r, c->g, c->b, c->a};
        if (working_color_is_linear) {
          out[0] = core::color_math::srgb_to_linear(c->r);
          out[1] = core::color_math::srgb_to_linear(c->g);
          out[2] = core::color_math::srgb_to_linear(c->b);
        }
        write_bytes(dst, field.offset, out);
        return true;
      }
      if (const auto* v = std::get_if<Vec4>(&value)) {
        const float out[4] = {static_cast<float>(v->x), static_cast<float>(v->y),
                              static_cast<float>(v->z), static_cast<float>(v->w)};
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

}  // namespace

core::Expected<EffectEvalPlan> DirectUniformEvaluator::evaluate(
    const EffectPackage& package, const SystemUniforms& sys, const EvaluatedArgs& args,
    bool working_color_is_linear) const {
  const EffectManifest& manifest = package.manifest;
  const UniformBufferLayout& ubo = manifest.uniform_buffer;

  EffectEvalPlan plan;
  if (manifest.script.has_value()) {
    plan.warnings.push_back("DirectUniformEvaluator: script '" + manifest.script->entry +
                            "' ignored (Lua evaluator not attached); falling back to direct UBO packing");
  }

  PassDispatch pass;
  pass.shader_name.clear();  // entry_shader
  pass.scale = 1.0F;
  pass.output = "final";
  pass.uniform_bytes.assign(ubo.size_bytes, std::byte{0});

  for (const UniformFieldLayout& field : ubo.fields) {
    const std::uint32_t required = uniform_field_std140_size(field.type);
    if (static_cast<std::uint64_t>(field.offset) + static_cast<std::uint64_t>(required) >
        static_cast<std::uint64_t>(pass.uniform_bytes.size())) {
      return core::ErrorCode::invalid_argument;
    }

    if (field.is_system) {
      if (!pack_system_field(field, sys, pass.uniform_bytes)) {
        plan.warnings.push_back("DirectUniformEvaluator: unknown or mismatched system uniform '" +
                                field.name + "'");
      }
      continue;
    }

    const std::string_view param_name = field.effective_param_name();
    const EffectParamDecl* decl = manifest.find_param(param_name);
    const NamedEvaluatedArg* arg = find_arg(args, param_name);

    bool packed = false;
    if (arg != nullptr) {
      const bool decl_type_ok =
          (decl == nullptr) || (core::evaluated_value_type(arg->value) == decl->type);
      if (decl_type_ok &&
          pack_evaluated_value(field, arg->value, working_color_is_linear, pass.uniform_bytes)) {
        packed = true;
      } else {
        plan.warnings.push_back("DirectUniformEvaluator: type mismatch for param '" +
                                std::string(param_name) + "'; falling back to manifest default");
      }
    }

    if (!packed && decl != nullptr) {
      if (!pack_evaluated_value(field, decl->default_value, working_color_is_linear,
                                pass.uniform_bytes)) {
        plan.warnings.push_back("DirectUniformEvaluator: manifest default for param '" +
                                std::string(param_name) +
                                "' incompatible with uniform field '" + field.name + "'");
      }
    } else if (!packed && decl == nullptr && arg == nullptr) {
      plan.warnings.push_back("DirectUniformEvaluator: missing value and default for uniform '" +
                              field.name + "' (param '" + std::string(param_name) + "')");
    }
  }

  pass.textures.reserve(manifest.textures.size());
  for (const EffectTextureSlot& slot : manifest.textures) {
    PassTextureBinding binding;
    binding.binding = slot.binding;
    binding.name = slot.name;
    binding.source = slot.source;
    binding.resource_ref = slot.path;
    binding.filter = slot.filter;
    binding.address = slot.address;
    pass.textures.push_back(std::move(binding));
  }

  plan.passes.push_back(std::move(pass));
  return plan;
}

}  // namespace yacut::effect
