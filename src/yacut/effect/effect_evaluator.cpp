// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/effect/effect_evaluator.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

#include "yacut/effect/uniform_packing_internal.hpp"

namespace yacut::effect {
namespace {

const NamedEvaluatedArg* find_arg(const EvaluatedArgs& args, std::string_view name) noexcept {
  for (const auto& item : args) {
    if (item.name == name) {
      return &item;
    }
  }
  return nullptr;
}

}  // namespace

core::Expected<EffectEvalPlan> DirectUniformEvaluator::evaluate(
    const EffectPackage& package, const SystemUniforms& sys, const EvaluatedArgs& args,
    bool working_color_is_linear) const {
  const EffectManifest& manifest = package.manifest;
  if (manifest.entry_shader.empty() || manifest.outputs.size() > 1U) {
    return core::ErrorCode::invalid_argument;
  }
  const UniformBufferLayout& ubo = manifest.shader_uniform_buffer("");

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
    if (!detail::field_fits_in_ubo(field, pass.uniform_bytes.size())) {
      return core::ErrorCode::invalid_argument;
    }

    if (field.is_system) {
      if (!detail::pack_system_field(field, sys, pass.uniform_bytes)) {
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
      if (decl_type_ok && detail::pack_evaluated_value(manifest, field, arg->value,
                                                       working_color_is_linear,
                                                       pass.uniform_bytes)) {
        packed = true;
      } else {
        plan.warnings.push_back("DirectUniformEvaluator: type mismatch for param '" +
                                std::string(param_name) + "'; falling back to manifest default");
      }
    }

    if (!packed && decl != nullptr) {
      if (!detail::pack_evaluated_value(manifest, field, decl->default_value,
                                        working_color_is_linear, pass.uniform_bytes)) {
        plan.warnings.push_back("DirectUniformEvaluator: manifest default for param '" +
                                std::string(param_name) +
                                "' incompatible with uniform field '" + field.name + "'");
      }
    } else if (!packed && decl == nullptr && arg == nullptr) {
      plan.warnings.push_back("DirectUniformEvaluator: missing value and default for uniform '" +
                              field.name + "' (param '" + std::string(param_name) + "')");
    }
  }

  detail::copy_manifest_textures(manifest, pass.textures, "");

  plan.passes.push_back(std::move(pass));
  const std::string port_name = manifest.outputs.empty() ? std::string("final") : manifest.outputs[0];
  plan.exports.push_back(PortExport{.port_name = port_name, .source_ref = "final"});
  return plan;
}

}  // namespace yacut::effect
