// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <cstddef>
#include <cstdint>
#include <string>

#include "yacut/effect/lua_effect_evaluator.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  if (data == nullptr || size == 0U || size > 32U * 1024U) {
    return 0;
  }

  static yacut::effect::LuaEffectParamEvaluator evaluator([] {
    yacut::effect::LuaSandboxConfig cfg{};
    cfg.max_instructions = 2000U;
    cfg.max_memory_bytes = 512U * 1024U;
    return cfg;
  }());

  yacut::effect::EffectPackage pkg{};
  pkg.sha256 = "fuzz-" + std::to_string(size) + "-" + std::to_string(data[0]);
  pkg.manifest.id = "fuzz.lua";
  pkg.manifest.kind = yacut::effect::EffectKind::filter;
  yacut::effect::EffectScriptDecl script_decl{};
  script_decl.entry = "eval";
  pkg.manifest.script = script_decl;
  pkg.script_source.assign(reinterpret_cast<const char*>(data), size);

  yacut::effect::SystemUniforms sys{};
  sys.progress = 0.5F;
  sys.duration_sec = 2.0F;
  sys.width = 1280.0F;
  sys.height = 720.0F;

  yacut::effect::EvaluatedArgs args{};
  static_cast<void>(evaluator.evaluate(pkg, sys, args, false));
  return 0;
}
