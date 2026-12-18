// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "support/test_framework.hpp"
#include "yacut/core/color_math.hpp"
#include "yacut/effect/effect_evaluator.hpp"
#include "yacut/effect/effect_manifest.hpp"
#include "yacut/effect/effect_package.hpp"
#include "yacut/effect/lua_effect_evaluator.hpp"
#include "yacut/effect/sha256.hpp"

namespace {

using yacut::core::ColorRGBA;
using yacut::core::ErrorCode;
using yacut::core::Vec2;
using yacut::core::Vec3;
using yacut::core::Vec4;
using yacut::effect::DirectUniformEvaluator;
using yacut::effect::EffectPackage;
using yacut::effect::EvaluatedArgs;
using yacut::effect::LuaEffectParamEvaluator;
using yacut::effect::LuaSandboxConfig;
using yacut::effect::NamedEvaluatedArg;
using yacut::effect::SystemUniforms;
using yacut::effect::TextureSource;

template <typename T>
T read_packed(const std::vector<std::byte>& buf, std::size_t offset) {
  T val{};
  std::memcpy(&val, buf.data() + offset, sizeof(T));
  return val;
}

EffectPackage make_scripted_package(std::string_view manifest_json, std::string script_source,
                                    std::string custom_sha = {}) {
  const auto parsed = yacut::effect::parse_effect_manifest(manifest_json);
  if (!parsed) {
    std::abort();
  }
  EffectPackage pkg;
  pkg.manifest = parsed.value();
  pkg.script_source = std::move(script_source);
  pkg.sha256 = custom_sha.empty()
                   ? yacut::effect::sha256_hex(std::string(manifest_json) + pkg.script_source)
                   : std::move(custom_sha);
  return pkg;
}

constexpr std::string_view kBurnLuaManifest = R"json({
  "schema_version": 1,
  "id": "com.yacut.transition.lua_burn_test",
  "version": "1.0.0",
  "kind": "transition",
  "entry_shader": { "metal_msl": "shaders/main.metal", "entry_point": "frag_main" },
  "script": { "engine": "lua54", "entry": "scripts/eval.lua", "function": "eval" },
  "params": [
    { "name": "intensity",  "type": "f64",  "default": 0.8, "min": 0.0, "max": 2.0 },
    { "name": "edge_color", "type": "rgba", "default": [1.0, 0.5, 0.25, 0.9] }
  ],
  "textures": [
    { "binding": 1, "name": "u_tex_a", "source": "input_a" },
    { "binding": 2, "name": "u_tex_b", "source": "input_b" },
    { "binding": 3, "name": "u_noise", "source": "package_asset", "path": "assets/noise.png" }
  ],
  "uniform_buffer": {
    "binding": 0,
    "size_bytes": 64,
    "fields": [
      { "name": "u_progress",       "type": "f32",  "offset": 0,  "size": 4,  "system": true },
      { "name": "u_duration_sec",   "type": "f32",  "offset": 4,  "size": 4,  "system": true },
      { "name": "u_resolution",     "type": "vec2", "offset": 8,  "size": 8,  "system": true },
      { "name": "u_burn_threshold", "type": "f32",  "offset": 16, "size": 4 },
      { "name": "u_edge_width",     "type": "f32",  "offset": 20, "size": 4 },
      { "name": "u_glow_gain",      "type": "f32",  "offset": 24, "size": 4 },
      { "name": "u_aspect_echo",    "type": "f32",  "offset": 28, "size": 4 },
      { "name": "u_edge_color",     "type": "vec4", "offset": 32, "size": 16, "param": "edge_color" }
    ]
  }
})json";

constexpr std::string_view kSimpleScalarManifest = R"json({
  "schema_version": 1,
  "id": "com.yacut.transition.lua_scalar_test",
  "version": "1.0.0",
  "kind": "transition",
  "entry_shader": { "metal_msl": "shaders/main.metal", "entry_point": "frag_main" },
  "script": { "engine": "lua54", "entry": "scripts/eval.lua", "function": "eval" },
  "params": [
    { "name": "k", "type": "f64", "default": 1.0 }
  ],
  "uniform_buffer": {
    "binding": 0,
    "size_bytes": 16,
    "fields": [
      { "name": "u_val", "type": "f32", "offset": 0, "size": 4 }
    ]
  }
})json";

}  // namespace

TEST(lua_effect_evaluator, OneParamDerivesMultipleUniformsStd140AndColorLinearization) {
  constexpr std::string_view kScript = R"lua(
    function eval(sys, params)
      local p = sys.progress
      local k = params.intensity
      local c = params.edge_color
      return {
        u_burn_threshold = p * p * (3.0 - 2.0 * p),
        u_edge_width     = 0.08 * k * math.sin(p * math.pi),
        u_glow_gain      = 1.5 * k,
        u_aspect_echo    = sys.aspect,
        u_edge_color     = { c[1], c[2], c[3], c[4] }
      }
    end
  )lua";

  const EffectPackage pkg = make_scripted_package(kBurnLuaManifest, std::string(kScript));
  LuaEffectParamEvaluator evaluator;

  const SystemUniforms sys{
      .progress = 0.5F,
      .duration_sec = 1.25F,
      .width = 1920.0F,
      .height = 1080.0F,
  };
  // Only pass 1 user param `intensity` — `edge_color` falls back to manifest default,
  // and Lua derives 4 uniforms (u_burn_threshold, u_edge_width, u_glow_gain, u_aspect_echo) + color!
  const EvaluatedArgs args{
      NamedEvaluatedArg{"intensity", 1.2},
  };

  // Linear working color space: u_edge_color RGB undergoes srgb_to_linear, Alpha stays 0.9F.
  const auto plan_lin = evaluator.evaluate(pkg, sys, args, /*working_color_is_linear=*/true);
  ASSERT_TRUE(plan_lin.has_value());
  EXPECT_TRUE(plan_lin.value().warnings.empty());
  ASSERT_EQ(plan_lin.value().passes.size(), std::size_t{1});
  ASSERT_EQ(plan_lin.value().passes[0].textures.size(), std::size_t{3});

  const auto& ubo = plan_lin.value().passes[0].uniform_bytes;
  ASSERT_EQ(ubo.size(), std::size_t{64});

  const float expected_threshold = 0.5F * 0.5F * (3.0F - 2.0F * 0.5F);
  const float expected_edge_width =
      static_cast<float>(0.08 * 1.2 * std::sin(0.5 * 3.14159265358979323846));
  const float expected_glow = static_cast<float>(1.5 * 1.2);
  const float expected_aspect = 1920.0F / 1080.0F;

  EXPECT_NEAR(read_packed<float>(ubo, 0), 0.5F, 1e-6F);
  EXPECT_NEAR(read_packed<float>(ubo, 4), 1.25F, 1e-6F);
  EXPECT_NEAR(read_packed<float>(ubo, 8), 1920.0F, 1e-6F);
  EXPECT_NEAR(read_packed<float>(ubo, 12), 1080.0F, 1e-6F);
  EXPECT_NEAR(read_packed<float>(ubo, 16), expected_threshold, 1e-6F);
  EXPECT_NEAR(read_packed<float>(ubo, 20), expected_edge_width, 1e-6F);
  EXPECT_NEAR(read_packed<float>(ubo, 24), expected_glow, 1e-6F);
  EXPECT_NEAR(read_packed<float>(ubo, 28), expected_aspect, 1e-5F);

  EXPECT_NEAR(read_packed<float>(ubo, 32), yacut::core::color_math::srgb_to_linear(1.0F), 1e-6F);
  EXPECT_NEAR(read_packed<float>(ubo, 36), yacut::core::color_math::srgb_to_linear(0.5F), 1e-6F);
  EXPECT_NEAR(read_packed<float>(ubo, 40), yacut::core::color_math::srgb_to_linear(0.25F), 1e-6F);
  EXPECT_NEAR(read_packed<float>(ubo, 44), 0.9F, 1e-6F);
  // Trailing padding bytes 48..63 must remain zero.
  EXPECT_EQ(read_packed<std::uint64_t>(ubo, 48), std::uint64_t{0});
  EXPECT_EQ(read_packed<std::uint64_t>(ubo, 56), std::uint64_t{0});

  // Non-linear SDR working color space: u_edge_color passed verbatim without srgb_to_linear.
  const EvaluatedArgs args_sdr{
      NamedEvaluatedArg{"intensity", 0.5},
      NamedEvaluatedArg{"edge_color", ColorRGBA{0.8F, 0.4F, 0.2F, 0.75F}},
  };
  const auto plan_sdr = evaluator.evaluate(pkg, sys, args_sdr, /*working_color_is_linear=*/false);
  ASSERT_TRUE(plan_sdr.has_value());
  EXPECT_TRUE(plan_sdr.value().warnings.empty());
  const auto& ubo_sdr = plan_sdr.value().passes[0].uniform_bytes;
  EXPECT_NEAR(read_packed<float>(ubo_sdr, 32), 0.8F, 1e-6F);
  EXPECT_NEAR(read_packed<float>(ubo_sdr, 36), 0.4F, 1e-6F);
  EXPECT_NEAR(read_packed<float>(ubo_sdr, 40), 0.2F, 1e-6F);
  EXPECT_NEAR(read_packed<float>(ubo_sdr, 44), 0.75F, 1e-6F);

  // Explicit manifest color_space ("srgb" vs "linear") on non-param vec4 fields.
  constexpr std::string_view kColorSpaceManifest = R"json({
    "schema_version": 1,
    "id": "com.yacut.transition.color_space_test",
    "version": "1.0.0",
    "kind": "transition",
    "entry_shader": { "metal_msl": "shaders/main.metal" },
    "script": { "engine": "lua54", "entry": "scripts/eval.lua", "function": "eval" },
    "uniform_buffer": {
      "binding": 0,
      "size_bytes": 32,
      "fields": [
        { "name": "u_srgb_tint",   "type": "vec4", "offset": 0,  "size": 16, "color_space": "srgb" },
        { "name": "u_linear_data", "type": "vec4", "offset": 16, "size": 16, "color_space": "linear" }
      ]
    }
  })json";
  const EffectPackage cs_pkg = make_scripted_package(kColorSpaceManifest, R"lua(
    function eval(sys, params)
      return {
        u_srgb_tint   = { 0.5, 0.25, 0.8, 0.6 },
        u_linear_data = { 0.5, 0.25, 0.8, 0.6 }
      }
    end
  )lua");
  const auto cs_plan = evaluator.evaluate(cs_pkg, sys, {}, /*working_color_is_linear=*/true);
  ASSERT_TRUE(cs_plan.has_value());
  const auto& cs_ubo = cs_plan.value().passes[0].uniform_bytes;
  EXPECT_NEAR(read_packed<float>(cs_ubo, 0), yacut::core::color_math::srgb_to_linear(0.5F), 1e-6F);
  EXPECT_NEAR(read_packed<float>(cs_ubo, 4), yacut::core::color_math::srgb_to_linear(0.25F), 1e-6F);
  EXPECT_NEAR(read_packed<float>(cs_ubo, 8), yacut::core::color_math::srgb_to_linear(0.8F), 1e-6F);
  EXPECT_NEAR(read_packed<float>(cs_ubo, 12), 0.6F, 1e-6F);
  EXPECT_NEAR(read_packed<float>(cs_ubo, 16), 0.5F, 1e-6F);
  EXPECT_NEAR(read_packed<float>(cs_ubo, 20), 0.25F, 1e-6F);
  EXPECT_NEAR(read_packed<float>(cs_ubo, 24), 0.8F, 1e-6F);
  EXPECT_NEAR(read_packed<float>(cs_ubo, 28), 0.6F, 1e-6F);
}

TEST(lua_effect_evaluator, SandboxSecurityBlocksUnsafeGlobalsAndReadOnlyStdlib) {
  // Verify every dangerous library/function is nil, while safe stdlib works.
  constexpr std::string_view kAuditScript = R"lua(
    function eval(sys, params)
      local blocked = {
        io, os, package, debug, require, dofile, loadfile, load,
        collectgarbage, rawget, rawset, rawequal, getmetatable, setmetatable, _G
      }
      local leaked_count = 0
      for i = 1, 15 do
        if blocked[i] ~= nil then
          leaked_count = leaked_count + 1
        end
      end
      -- Also verify safe subset is present and working.
      assert(type(math.sin) == "function")
      assert(type(string.format) == "function")
      assert(type(table.insert) == "function")
      assert(tonumber("42") == 42)
      assert(tostring(7) == "7")
      local t = {}
      table.insert(t, 10)
      local s = string.sub("abcdef", 2, 3)
      assert(s == "bc")
      -- String method syntax via locked string metatable must work.
      assert(("hello"):upper() == "HELLO")

      -- Attempting to mutate frozen stdlib tables or string metatable must fail via pcall.
      local ok_math = pcall(function() math.evil = 123 end)
      local ok_str  = pcall(function() string.evil = 123 end)
      local ok_tab  = pcall(function() table.evil = 123 end)
      local ok_smt  = pcall(function() ("abc").evil = 123 end)
      if ok_math or ok_str or ok_tab or ok_smt then
        leaked_count = leaked_count + 100
      end

      -- C1/C2 hardened stdlib whitelist: DoS C-loop functions and stateful RNG must be nil.
      local blocked_stdlib = {
        string.rep, string.find, string.match, string.gsub, string.gmatch,
        string.dump, string.pack, string.unpack,
        table.move,
        math.random, math.randomseed,
        ("abc").find, ("abc").rep, ("abc").gsub, ("abc").match
      }
      for i = 1, 15 do
        if blocked_stdlib[i] ~= nil then
          leaked_count = leaked_count + 1000
        end
      end

      return { u_val = leaked_count }
    end
  )lua";

  const EffectPackage pkg = make_scripted_package(kSimpleScalarManifest, std::string(kAuditScript));
  LuaEffectParamEvaluator evaluator;
  const auto plan = evaluator.evaluate(pkg, SystemUniforms{}, {}, false);
  ASSERT_TRUE(plan.has_value());
  EXPECT_NEAR(read_packed<float>(plan.value().passes[0].uniform_bytes, 0), 0.0F, 1e-6F);

  // Direct unguarded mutation of stdlib table must raise an error and fail evaluation.
  const EffectPackage mutate_pkg = make_scripted_package(kSimpleScalarManifest, R"lua(
    function eval(sys, params)
      math.sin = function() return 999 end
      return { u_val = 1.0 }
    end
  )lua");
  const auto mutate_res = evaluator.evaluate(mutate_pkg, SystemUniforms{}, {}, false);
  EXPECT_FALSE(mutate_res.has_value());
  EXPECT_EQ(mutate_res.error(), ErrorCode::render_failed);
}

TEST(lua_effect_evaluator, InfiniteLoopAbortedAndVmRecoversCleanly) {
  LuaSandboxConfig cfg;
  cfg.max_instructions = 5000U;
  LuaEffectParamEvaluator evaluator(cfg);

  // 1. Direct infinite loop inside eval().
  const EffectPackage loop_pkg = make_scripted_package(kSimpleScalarManifest, R"lua(
    function eval(sys, params)
      while true do end
      return { u_val = 1.0 }
    end
  )lua");
  const auto res1 = evaluator.evaluate(loop_pkg, SystemUniforms{}, {}, false);
  EXPECT_FALSE(res1.has_value());
  EXPECT_EQ(res1.error(), ErrorCode::timeout);
  EXPECT_TRUE(evaluator.last_error_message().find("instruction limit") != std::string::npos);

  // 2. Infinite loop wrapped in pcall() attempting to swallow hook error.
  const EffectPackage pcall_loop_pkg = make_scripted_package(kSimpleScalarManifest, R"lua(
    function eval(sys, params)
      while true do
        pcall(function()
          while true do end
        end)
      end
      return { u_val = 1.0 }
    end
  )lua");
  const auto res2 = evaluator.evaluate(pcall_loop_pkg, SystemUniforms{}, {}, false);
  EXPECT_FALSE(res2.has_value());
  EXPECT_EQ(res2.error(), ErrorCode::timeout);

  // 2b. Infinite loop wrapped in xpcall() attempting to swallow hook error.
  const EffectPackage xpcall_loop_pkg = make_scripted_package(kSimpleScalarManifest, R"lua(
    function eval(sys, params)
      while true do
        xpcall(function()
          while true do end
        end, function(err)
          return err
        end)
      end
      return { u_val = 1.0 }
    end
  )lua");
  const auto res2b = evaluator.evaluate(xpcall_loop_pkg, SystemUniforms{}, {}, false);
  EXPECT_FALSE(res2b.has_value());
  EXPECT_EQ(res2b.error(), ErrorCode::timeout);

  // 3. Top-level infinite loop during chunk execution.
  const EffectPackage top_loop_pkg = make_scripted_package(kSimpleScalarManifest, R"lua(
    while true do end
    function eval(sys, params) return { u_val = 1.0 } end
  )lua");
  const auto res3 = evaluator.evaluate(top_loop_pkg, SystemUniforms{}, {}, false);
  EXPECT_FALSE(res3.has_value());
  EXPECT_EQ(res3.error(), ErrorCode::timeout);

  // 4. Subsequent valid package evaluation succeeds cleanly on the same evaluator.
  const EffectPackage good_pkg = make_scripted_package(kSimpleScalarManifest, R"lua(
    function eval(sys, params)
      return { u_val = params.k * 3.5 }
    end
  )lua");
  const auto ok_res =
      evaluator.evaluate(good_pkg, SystemUniforms{}, {NamedEvaluatedArg{"k", 2.0}}, false);
  ASSERT_TRUE(ok_res.has_value());
  EXPECT_NEAR(read_packed<float>(ok_res.value().passes[0].uniform_bytes, 0), 7.0F, 1e-6F);
}

TEST(lua_effect_evaluator, MemoryBombBlockedByStrict2MiBCapAndRecovers) {
  LuaSandboxConfig cfg;
  cfg.max_instructions = 500000U;  // High enough that memory cap triggers before instruction cap.
  cfg.max_memory_bytes = 2U * 1024U * 1024U;
  LuaEffectParamEvaluator evaluator(cfg);

  // 1. Exponential string doubling bomb (> 2 MiB in ~16 iterations).
  const EffectPackage str_bomb = make_scripted_package(kSimpleScalarManifest, R"lua(
    function eval(sys, params)
      local s = "0123456789abcdef"
      for i = 1, 25 do
        s = s .. s
      end
      return { u_val = #s }
    end
  )lua");
  const auto res_str = evaluator.evaluate(str_bomb, SystemUniforms{}, {}, false);
  EXPECT_FALSE(res_str.has_value());
  EXPECT_EQ(res_str.error(), ErrorCode::render_failed);
  EXPECT_TRUE(evaluator.current_memory_bytes() <= cfg.max_memory_bytes);

  // 2. Large table allocation bomb (without string.rep, using concatenation + table growth).
  const EffectPackage tbl_bomb = make_scripted_package(kSimpleScalarManifest, R"lua(
    function eval(sys, params)
      local t = {}
      local chunk = "0123456789abcdef"
      for i = 1, 6 do
        chunk = chunk .. chunk
      end
      for i = 1, 4096 do
        t[i] = chunk .. tostring(i)
      end
      return { u_val = #t }
    end
  )lua");
  const auto res_tbl = evaluator.evaluate(tbl_bomb, SystemUniforms{}, {}, false);
  EXPECT_FALSE(res_tbl.has_value());
  EXPECT_EQ(res_tbl.error(), ErrorCode::render_failed);
  EXPECT_TRUE(evaluator.current_memory_bytes() <= cfg.max_memory_bytes);

  // 3. Evaluator recovers and executes normal scripts after memory bombs.
  const EffectPackage good_pkg = make_scripted_package(kSimpleScalarManifest, R"lua(
    function eval(sys, params)
      return { u_val = 42.0 }
    end
  )lua");
  const auto ok = evaluator.evaluate(good_pkg, SystemUniforms{}, {}, false);
  ASSERT_TRUE(ok.has_value());
  EXPECT_NEAR(read_packed<float>(ok.value().passes[0].uniform_bytes, 0), 42.0F, 1e-6F);
  EXPECT_TRUE(evaluator.current_memory_bytes() <= cfg.max_memory_bytes);
}

TEST(lua_effect_evaluator, CrossPackageEnvIsolationAndFrameDeterminism) {
  // Package A writes both a global variable and a file-scope local counter.
  const EffectPackage pkg_a = make_scripted_package(kSimpleScalarManifest, R"lua(
    local file_counter = 0
    function eval(sys, params)
      file_counter = file_counter + 1
      shared_secret = (shared_secret or 0) + 10
      return { u_val = file_counter + shared_secret }
    end
  )lua");

  // Package B inspects `shared_secret` written by Package A — must always see nil!
  const EffectPackage pkg_b = make_scripted_package(kSimpleScalarManifest, R"lua(
    function eval(sys, params)
      local leaked = (shared_secret ~= nil) and 1.0 or 0.0
      return { u_val = leaked }
    end
  )lua");

  LuaEffectParamEvaluator evaluator;

  // Frame 1 on Package A: fresh env + fresh file_counter -> 1 + 10 = 11.
  const auto a1 = evaluator.evaluate(pkg_a, SystemUniforms{}, {}, false);
  ASSERT_TRUE(a1.has_value());
  EXPECT_NEAR(read_packed<float>(a1.value().passes[0].uniform_bytes, 0), 11.0F, 1e-6F);

  // Frame 2 on Package A: MUST still be 11.0 (zero frame-to-frame state leak!).
  const auto a2 = evaluator.evaluate(pkg_a, SystemUniforms{}, {}, false);
  ASSERT_TRUE(a2.has_value());
  EXPECT_NEAR(read_packed<float>(a2.value().passes[0].uniform_bytes, 0), 11.0F, 1e-6F);

  // Package B on the exact same evaluator VM: MUST NOT see Package A's `shared_secret`!
  const auto b1 = evaluator.evaluate(pkg_b, SystemUniforms{}, {}, false);
  ASSERT_TRUE(b1.has_value());
  EXPECT_NEAR(read_packed<float>(b1.value().passes[0].uniform_bytes, 0), 0.0F, 1e-6F);
}

TEST(lua_effect_evaluator, ScriptlessPackageZeroOverheadFastPath) {
  constexpr std::string_view kScriptlessManifest = R"json({
    "schema_version": 1,
    "id": "com.yacut.transition.scriptless_fastpath",
    "version": "1.0.0",
    "kind": "transition",
    "entry_shader": { "metal_msl": "shaders/main.metal" },
    "params": [
      { "name": "intensity", "type": "f64", "default": 0.75 },
      { "name": "edge_color", "type": "rgba", "default": [1.0, 0.5, 0.25, 1.0] }
    ],
    "uniform_buffer": {
      "binding": 0,
      "size_bytes": 48,
      "fields": [
        { "name": "u_progress",   "type": "f32",  "offset": 0,  "size": 4,  "system": true },
        { "name": "u_intensity",  "type": "f32",  "offset": 4,  "size": 4,  "param": "intensity" },
        { "name": "u_edge_color", "type": "vec4", "offset": 16, "size": 16, "param": "edge_color" }
      ]
    }
  })json";

  const auto parsed = yacut::effect::parse_effect_manifest(kScriptlessManifest);
  ASSERT_TRUE(parsed.has_value());
  EffectPackage pkg;
  pkg.manifest = parsed.value();
  ASSERT_FALSE(pkg.manifest.script.has_value());

  LuaEffectParamEvaluator lua_eval;
  DirectUniformEvaluator direct_eval;
  const SystemUniforms sys{.progress = 0.4F, .duration_sec = 1.0F, .width = 1280.0F, .height = 720.0F};
  const EvaluatedArgs args{
      NamedEvaluatedArg{"intensity", 1.35},
      NamedEvaluatedArg{"edge_color", ColorRGBA{0.9F, 0.3F, 0.1F, 0.8F}},
  };

  const auto p_lua = lua_eval.evaluate(pkg, sys, args, true);
  const auto p_direct = direct_eval.evaluate(pkg, sys, args, true);
  ASSERT_TRUE(p_lua.has_value());
  ASSERT_TRUE(p_direct.has_value());
  EXPECT_EQ(p_lua.value().passes[0].uniform_bytes, p_direct.value().passes[0].uniform_bytes);
  // Zero Lua VM allocation on scriptless fast path!
  EXPECT_EQ(lua_eval.current_memory_bytes(), std::size_t{0});
}

TEST(lua_effect_evaluator, MultiPassExtensibilityAndErrorCases) {
  // Phase 5 declarative multi-pass return `{ passes = { ... } }` parsing.
  constexpr std::string_view kMultiPassManifest = R"json({
    "schema_version": 1,
    "id": "com.yacut.transition.multipass_lua_test",
    "version": "1.0.0",
    "kind": "transition",
    "shaders": {
      "blur_h":  { "metal_msl": "shaders/blur_h.metal" },
      "combine": { "metal_msl": "shaders/combine.metal" }
    },
    "script": { "engine": "lua54", "entry": "scripts/eval.lua", "function": "eval" },
    "textures": [
      { "binding": 1, "name": "u_tex_a", "source": "input_a" },
      { "binding": 2, "name": "u_tex_b", "source": "input_b" }
    ],
    "uniform_buffer": {
      "binding": 0,
      "size_bytes": 16,
      "fields": [
        { "name": "u_progress", "type": "f32", "offset": 0, "size": 4, "system": true },
        { "name": "u_radius",   "type": "f32", "offset": 4, "size": 4 }
      ]
    }
  })json";
  const EffectPackage mp_pkg = make_scripted_package(kMultiPassManifest, R"lua(
    function eval(sys, params)
      return {
        passes = {
          {
            shader = "blur_h",
            scale = 0.5,
            output = "rt_blur",
            inputs = { u_tex_a = "input_a", u_tex_b = "builtin:black" },
            uniforms = { u_radius = 4.0 }
          },
          {
            shader = "combine",
            output = "final",
            inputs = { u_tex_a = "rt_blur", u_tex_b = "input_b" },
            uniforms = { u_radius = 1.5 }
          }
        }
      }
    end
  )lua");

  LuaEffectParamEvaluator evaluator;
  const auto mp_plan =
      evaluator.evaluate(mp_pkg, SystemUniforms{.progress = 0.3F}, {}, /*working_color_is_linear=*/true);
  ASSERT_TRUE(mp_plan.has_value());
  ASSERT_EQ(mp_plan.value().passes.size(), std::size_t{2});
  EXPECT_EQ(mp_plan.value().passes[0].shader_name, std::string("blur_h"));
  EXPECT_NEAR(mp_plan.value().passes[0].scale, 0.5F, 1e-6F);
  EXPECT_EQ(mp_plan.value().passes[0].output, std::string("rt_blur"));
  EXPECT_EQ(mp_plan.value().passes[0].textures[1].source, TextureSource::builtin);
  EXPECT_EQ(mp_plan.value().passes[0].textures[1].resource_ref, std::string("builtin:black"));
  EXPECT_NEAR(read_packed<float>(mp_plan.value().passes[0].uniform_bytes, 4), 4.0F, 1e-6F);

  EXPECT_EQ(mp_plan.value().passes[1].shader_name, std::string("combine"));
  EXPECT_EQ(mp_plan.value().passes[1].textures[0].source, TextureSource::prev_pass);
  EXPECT_EQ(mp_plan.value().passes[1].textures[0].resource_ref, std::string("rt_blur"));
  EXPECT_NEAR(read_packed<float>(mp_plan.value().passes[1].uniform_bytes, 4), 1.5F, 1e-6F);

  // Syntax error, non-table return, missing function, and unsupported engine errors.
  const EffectPackage syntax_err = make_scripted_package(kSimpleScalarManifest, "function eval( broken");
  EXPECT_EQ(evaluator.evaluate(syntax_err, SystemUniforms{}, {}, false).error(),
            ErrorCode::render_failed);

  const EffectPackage non_table =
      make_scripted_package(kSimpleScalarManifest, "function eval(s, p) return 123 end");
  EXPECT_EQ(evaluator.evaluate(non_table, SystemUniforms{}, {}, false).error(),
            ErrorCode::render_failed);

  const EffectPackage missing_fn =
      make_scripted_package(kSimpleScalarManifest, "function other(s, p) return {} end");
  EXPECT_EQ(evaluator.evaluate(missing_fn, SystemUniforms{}, {}, false).error(),
            ErrorCode::invalid_argument);

  EffectPackage bad_engine = make_scripted_package(kSimpleScalarManifest, "function eval() return {} end");
  bad_engine.manifest.script->engine = "python3";
  EXPECT_EQ(evaluator.evaluate(bad_engine, SystemUniforms{}, {}, false).error(),
            ErrorCode::unsupported_format);
}

TEST(lua_effect_evaluator, EightThreadConcurrentEvaluationStress) {
  constexpr std::string_view kScript = R"lua(
    function eval(sys, params)
      local p = sys.progress
      local k = params.intensity
      local c = params.edge_color
      return {
        u_burn_threshold = p * p * (3.0 - 2.0 * p),
        u_edge_width     = 0.08 * k * math.sin(p * math.pi),
        u_glow_gain      = 1.5 * k,
        u_aspect_echo    = sys.aspect,
        u_edge_color     = { c[1], c[2], c[3], c[4] }
      }
    end
  )lua";
  const EffectPackage shared_pkg = make_scripted_package(kBurnLuaManifest, std::string(kScript));

  // 1. 8 independent LuaEffectParamEvaluator instances (mirrors Player/Exporter/Grabber OpContexts)
  //    sharing the exact same immutable EffectPackage concurrently — zero lock contention!
  constexpr int kThreads = 8;
  constexpr int kIters = 200;
  std::atomic<int> failures{0};

  {
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
      workers.emplace_back([&, t]() {
        LuaEffectParamEvaluator local_eval;
        for (int i = 0; i < kIters; ++i) {
          const float progress = static_cast<float>((t * 31 + i) % 101) * 0.01F;
          const double intensity = 0.5 + 0.1 * static_cast<double>(t);
          const SystemUniforms sys{
              .progress = progress,
              .duration_sec = 1.5F,
              .width = 1920.0F,
              .height = 1080.0F,
          };
          const EvaluatedArgs args{
              NamedEvaluatedArg{"intensity", intensity},
              NamedEvaluatedArg{"edge_color", ColorRGBA{1.0F, 0.5F, 0.25F, 1.0F}},
          };
          const auto plan = local_eval.evaluate(shared_pkg, sys, args, true);
          if (!plan || plan.value().passes.empty()) {
            failures.fetch_add(1, std::memory_order_relaxed);
            continue;
          }
          const auto& ubo = plan.value().passes[0].uniform_bytes;
          const float expected_glow = static_cast<float>(1.5 * intensity);
          if (std::fabs(read_packed<float>(ubo, 24) - expected_glow) > 1e-5F) {
            failures.fetch_add(1, std::memory_order_relaxed);
          }
        }
      });
    }
    for (auto& w : workers) {
      w.join();
    }
  }
  EXPECT_EQ(failures.load(), 0);

  // 2. Also verify a single shared LuaEffectParamEvaluator invoked from 8 threads is mutex-safe.
  {
    LuaEffectParamEvaluator shared_eval;
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
      workers.emplace_back([&, t]() {
        for (int i = 0; i < 50; ++i) {
          const double intensity = 0.25 + 0.1 * static_cast<double>(t);
          const auto plan = shared_eval.evaluate(
              shared_pkg, SystemUniforms{.progress = 0.5F, .width = 1280.0F, .height = 720.0F},
              {NamedEvaluatedArg{"intensity", intensity}}, false);
          if (!plan || plan.value().passes.empty()) {
            failures.fetch_add(1, std::memory_order_relaxed);
            continue;
          }
          const float expected_glow = static_cast<float>(1.5 * intensity);
          if (std::fabs(read_packed<float>(plan.value().passes[0].uniform_bytes, 24) -
                        expected_glow) > 1e-5F) {
            failures.fetch_add(1, std::memory_order_relaxed);
          }
        }
      });
    }
    for (auto& w : workers) {
      w.join();
    }
  }
  EXPECT_EQ(failures.load(), 0);
}

TEST(lua_effect_evaluator, MultiPassStrictValidationAndPerPassResolutionScaling) {
  constexpr std::string_view kPerShaderMultiPassManifest = R"json({
    "schema_version": 1,
    "id": "com.yacut.transition.multipass_strict_test",
    "version": "1.0.0",
    "kind": "transition",
    "entry_shader": { "metal_msl": "shaders/combine.metal", "entry_point": "frag_main" },
    "shaders": {
      "extract": {
        "metal_msl": "shaders/extract.metal",
        "textures": [
          { "binding": 1, "name": "u_tex_a", "source": "input_a" },
          { "binding": 2, "name": "u_tex_b", "source": "input_b" }
        ],
        "uniform_buffer": {
          "binding": 0,
          "size_bytes": 32,
          "fields": [
            { "name": "u_progress",   "type": "f32",  "offset": 0,  "size": 4, "system": true },
            { "name": "u_aspect",     "type": "f32",  "offset": 4,  "size": 4, "system": true },
            { "name": "u_resolution", "type": "vec2", "offset": 8,  "size": 8, "system": true },
            { "name": "u_gain",       "type": "f32",  "offset": 16, "size": 4 }
          ]
        }
      },
      "blur": {
        "metal_msl": "shaders/blur.metal",
        "textures": [
          { "binding": 1, "name": "u_src", "source": "prev_pass" }
        ],
        "uniform_buffer": {
          "binding": 0,
          "size_bytes": 32,
          "fields": [
            { "name": "u_resolution",  "type": "vec2", "offset": 0,  "size": 8, "system": true },
            { "name": "u_blur_dir",    "type": "vec2", "offset": 8,  "size": 8 },
            { "name": "u_blur_radius", "type": "f32",  "offset": 16, "size": 4 }
          ]
        }
      },
      "combine": {
        "metal_msl": "shaders/combine.metal",
        "textures": [
          { "binding": 1, "name": "u_tex_a", "source": "input_a" },
          { "binding": 2, "name": "u_tex_b", "source": "input_b" },
          { "binding": 3, "name": "u_glow",  "source": "prev_pass" }
        ],
        "uniform_buffer": {
          "binding": 0,
          "size_bytes": 16,
          "fields": [
            { "name": "u_resolution", "type": "vec2", "offset": 0, "size": 8, "system": true },
            { "name": "u_glow_gain",  "type": "f32",  "offset": 8, "size": 4 }
          ]
        }
      }
    },
    "script": { "engine": "lua54", "entry": "scripts/eval.lua", "function": "eval" }
  })json";

  LuaEffectParamEvaluator evaluator;
  const SystemUniforms sys{
      .progress = 0.5F,
      .duration_sec = 1.2F,
      .width = 1280.0F,
      .height = 720.0F,
  };

  // 1. Valid 3-pass chain with distinct per-shader UBOs, texture slots, and exact u_resolution scaling.
  {
    const EffectPackage ok_pkg = make_scripted_package(kPerShaderMultiPassManifest, R"lua(
      function eval(sys, params)
        return {
          passes = {
            {
              shader = "extract",
              scale = 0.5,
              output = "rt_ping",
              inputs = { u_tex_a = "input_a", u_tex_b = "input_b" },
              uniforms = { u_gain = 1.5 }
            },
            {
              shader = "blur",
              scale = 0.25,
              output = "rt_glow",
              inputs = { u_src = "rt_ping" },
              uniforms = { u_blur_dir = { 0.0, 1.0 }, u_blur_radius = 3.0 }
            },
            {
              shader = "combine",
              scale = 1.0,
              output = "final",
              inputs = { u_tex_a = "input_a", u_tex_b = "input_b", u_glow = "rt_glow" },
              uniforms = { u_glow_gain = 1.2 }
            }
          }
        }
      end
    )lua");
    const auto plan = evaluator.evaluate(ok_pkg, sys, {}, true);
    ASSERT_TRUE(plan.has_value());
    EXPECT_TRUE(plan.value().warnings.empty());
    ASSERT_EQ(plan.value().passes.size(), std::size_t{3});

    // Pass 0: extract at 0.5x -> 640x360, UBO 32B, 2 textures.
    const auto& p0 = plan.value().passes[0];
    ASSERT_EQ(p0.uniform_bytes.size(), std::size_t{32});
    ASSERT_EQ(p0.textures.size(), std::size_t{2});
    EXPECT_NEAR(read_packed<float>(p0.uniform_bytes, 4), 640.0F / 360.0F, 1e-5F);
    EXPECT_NEAR(read_packed<float>(p0.uniform_bytes, 8), 640.0F, 1e-5F);
    EXPECT_NEAR(read_packed<float>(p0.uniform_bytes, 12), 360.0F, 1e-5F);
    EXPECT_NEAR(read_packed<float>(p0.uniform_bytes, 16), 1.5F, 1e-6F);

    // Pass 1: blur at 0.25x -> 320x180, UBO 32B, 1 texture (rt_ping).
    const auto& p1 = plan.value().passes[1];
    ASSERT_EQ(p1.uniform_bytes.size(), std::size_t{32});
    ASSERT_EQ(p1.textures.size(), std::size_t{1});
    EXPECT_EQ(p1.textures[0].source, TextureSource::prev_pass);
    EXPECT_EQ(p1.textures[0].resource_ref, std::string("rt_ping"));
    EXPECT_NEAR(read_packed<float>(p1.uniform_bytes, 0), 320.0F, 1e-5F);
    EXPECT_NEAR(read_packed<float>(p1.uniform_bytes, 4), 180.0F, 1e-5F);
    EXPECT_NEAR(read_packed<float>(p1.uniform_bytes, 8), 0.0F, 1e-6F);
    EXPECT_NEAR(read_packed<float>(p1.uniform_bytes, 12), 1.0F, 1e-6F);
    EXPECT_NEAR(read_packed<float>(p1.uniform_bytes, 16), 3.0F, 1e-6F);

    // Pass 2: combine at 1.0x -> 1280x720, UBO 16B, 3 textures.
    const auto& p2 = plan.value().passes[2];
    ASSERT_EQ(p2.uniform_bytes.size(), std::size_t{16});
    ASSERT_EQ(p2.textures.size(), std::size_t{3});
    EXPECT_EQ(p2.textures[2].source, TextureSource::prev_pass);
    EXPECT_EQ(p2.textures[2].resource_ref, std::string("rt_glow"));
    EXPECT_NEAR(read_packed<float>(p2.uniform_bytes, 0), 1280.0F, 1e-5F);
    EXPECT_NEAR(read_packed<float>(p2.uniform_bytes, 4), 720.0F, 1e-5F);
    EXPECT_NEAR(read_packed<float>(p2.uniform_bytes, 8), 1.2F, 1e-6F);
  }

  // 2. Reject > 16 passes (17 passes).
  {
    const EffectPackage too_many = make_scripted_package(kPerShaderMultiPassManifest, R"lua(
      function eval(sys, params)
        local passes = {}
        for i = 1, 16 do
          passes[i] = {
            shader = "extract", scale = 0.5, output = "rt_p",
            inputs = { u_tex_a = "input_a", u_tex_b = "input_b" },
            uniforms = { u_gain = 1.0 }
          }
        end
        passes[17] = {
          shader = "combine", output = "final",
          inputs = { u_tex_a = "input_a", u_tex_b = "input_b", u_glow = "rt_p" },
          uniforms = { u_glow_gain = 1.0 }
        }
        return { passes = passes }
      end
    )lua");
    EXPECT_EQ(evaluator.evaluate(too_many, sys, {}, true).error(), ErrorCode::invalid_argument);
  }

  // 3. Reject out-of-range scale (0.0 and 2.0).
  for (const char* bad_scale_script : {
           R"lua(
             function eval(sys, params)
               return { passes = {
                 { shader = "extract", scale = 0.0, output = "rt_a",
                   inputs = { u_tex_a = "input_a", u_tex_b = "input_b" }, uniforms = { u_gain = 1.0 } },
                 { shader = "combine", output = "final",
                   inputs = { u_tex_a = "input_a", u_tex_b = "input_b", u_glow = "rt_a" }, uniforms = { u_glow_gain = 1.0 } }
               } }
             end
           )lua",
           R"lua(
             function eval(sys, params)
               return { passes = {
                 { shader = "extract", scale = 2.0, output = "rt_a",
                   inputs = { u_tex_a = "input_a", u_tex_b = "input_b" }, uniforms = { u_gain = 1.0 } },
                 { shader = "combine", output = "final",
                   inputs = { u_tex_a = "input_a", u_tex_b = "input_b", u_glow = "rt_a" }, uniforms = { u_glow_gain = 1.0 } }
               } }
             end
           )lua",
       }) {
    const EffectPackage bad_scale = make_scripted_package(kPerShaderMultiPassManifest, bad_scale_script);
    EXPECT_EQ(evaluator.evaluate(bad_scale, sys, {}, true).error(), ErrorCode::invalid_argument);
  }

  // 4. Reject read-before-write "rt_missing" (including reading an RT before it is produced).
  {
    const EffectPackage rbw_pkg = make_scripted_package(kPerShaderMultiPassManifest, R"lua(
      function eval(sys, params)
        return { passes = {
          { shader = "blur", scale = 0.5, output = "rt_ping",
            inputs = { u_src = "rt_missing" },
            uniforms = { u_blur_dir = { 1.0, 0.0 }, u_blur_radius = 1.0 } },
          { shader = "combine", output = "final",
            inputs = { u_tex_a = "input_a", u_tex_b = "input_b", u_glow = "rt_ping" },
            uniforms = { u_glow_gain = 1.0 } }
        } }
      end
    )lua");
    EXPECT_EQ(evaluator.evaluate(rbw_pkg, sys, {}, true).error(), ErrorCode::invalid_argument);
  }

  // 5. Reject unknown shader name.
  {
    const EffectPackage unknown_shader = make_scripted_package(kPerShaderMultiPassManifest, R"lua(
      function eval(sys, params)
        return { passes = {
          { shader = "nonexistent_shader", output = "final",
            inputs = { u_tex_a = "input_a", u_tex_b = "input_b", u_glow = "builtin:black" },
            uniforms = { u_glow_gain = 0.0 } }
        } }
      end
    )lua");
    EXPECT_EQ(evaluator.evaluate(unknown_shader, sys, {}, true).error(), ErrorCode::invalid_argument);
  }

  // 6. Reject non-"final" last pass AND "final" on non-final pass.
  {
    const EffectPackage non_final_last = make_scripted_package(kPerShaderMultiPassManifest, R"lua(
      function eval(sys, params)
        return { passes = {
          { shader = "extract", scale = 0.5, output = "rt_orphan",
            inputs = { u_tex_a = "input_a", u_tex_b = "input_b" },
            uniforms = { u_gain = 1.0 } }
        } }
      end
    )lua");
    EXPECT_EQ(evaluator.evaluate(non_final_last, sys, {}, true).error(), ErrorCode::invalid_argument);

    const EffectPackage early_final = make_scripted_package(kPerShaderMultiPassManifest, R"lua(
      function eval(sys, params)
        return { passes = {
          { shader = "extract", scale = 0.5, output = "final",
            inputs = { u_tex_a = "input_a", u_tex_b = "input_b" },
            uniforms = { u_gain = 1.0 } },
          { shader = "combine", output = "final",
            inputs = { u_tex_a = "input_a", u_tex_b = "input_b", u_glow = "builtin:black" },
            uniforms = { u_glow_gain = 0.0 } }
        } }
      end
    )lua");
    EXPECT_EQ(evaluator.evaluate(early_final, sys, {}, true).error(), ErrorCode::invalid_argument);
  }
}

TEST(lua_effect_evaluator, GlowBurnWipePackageShortCircuitAndFivePassPingPong) {
  const std::filesystem::path pkg_path =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / "packages" /
      "glow_burn_wipe.yafx";
  ASSERT_TRUE(std::filesystem::exists(pkg_path));

  yacut::effect::EffectPackageRegistry registry;
  const auto loaded = registry.load_from_path(pkg_path);
  ASSERT_TRUE(loaded.has_value());
  const EffectPackage& pkg = *loaded.value();
  EXPECT_EQ(pkg.manifest.id, std::string("com.yacut.transition.glow_burn_wipe"));
  EXPECT_EQ(pkg.shaders.size(), std::size_t{3});
  EXPECT_TRUE(pkg.assets.contains("assets/noise_mask.png"));

  LuaEffectParamEvaluator evaluator;
  const SystemUniforms sys{
      .progress = 0.5F,
      .duration_sec = 1.2F,
      .width = 1280.0F,
      .height = 720.0F,
  };

  // 1. Conditional short-circuit: glow = 0.0 -> 1 pass (combine with builtin:black).
  {
    const EvaluatedArgs args{
        NamedEvaluatedArg{"intensity", 1.2},
        NamedEvaluatedArg{"glow", 0.0},
        NamedEvaluatedArg{"blur_passes", std::int64_t{2}},
    };
    const auto plan = evaluator.evaluate(pkg, sys, args, /*working_color_is_linear=*/true);
    ASSERT_TRUE(plan.has_value());
    EXPECT_TRUE(plan.value().warnings.empty());
    ASSERT_EQ(plan.value().passes.size(), std::size_t{1});

    const auto& p = plan.value().passes[0];
    EXPECT_EQ(p.shader_name, std::string("combine"));
    EXPECT_EQ(p.output, std::string("final"));
    EXPECT_NEAR(p.scale, 1.0F, 1e-6F);
    ASSERT_EQ(p.uniform_bytes.size(), std::size_t{48});
    EXPECT_NEAR(read_packed<float>(p.uniform_bytes, 8), 1280.0F, 1e-5F);
    EXPECT_NEAR(read_packed<float>(p.uniform_bytes, 12), 720.0F, 1e-5F);
    EXPECT_NEAR(read_packed<float>(p.uniform_bytes, 24), 0.0F, 1e-6F);  // u_glow_gain == 0
    ASSERT_EQ(p.textures.size(), std::size_t{4});
    EXPECT_EQ(p.textures[3].name, std::string("u_glow"));
    EXPECT_EQ(p.textures[3].source, TextureSource::builtin);
    EXPECT_EQ(p.textures[3].resource_ref, std::string("builtin:black"));
  }

  // 2. Multi-pass bloom chain: glow = 1.2, blur_passes = 2 -> 5 passes with ping-pong RTs and
  //    exact per-pass u_resolution scaling (0.5x = 640x360, 0.25x = 320x180, 1.0x = 1280x720).
  {
    const EvaluatedArgs args{
        NamedEvaluatedArg{"intensity", 1.2},
        NamedEvaluatedArg{"glow", 1.2},
        NamedEvaluatedArg{"blur_passes", std::int64_t{2}},
    };
    const auto plan = evaluator.evaluate(pkg, sys, args, /*working_color_is_linear=*/true);
    ASSERT_TRUE(plan.has_value());
    EXPECT_TRUE(plan.value().warnings.empty());
    ASSERT_EQ(plan.value().passes.size(), std::size_t{5});

    // Pass 0: glow_extract_h @ 0.5x -> rt_ping
    const auto& p0 = plan.value().passes[0];
    EXPECT_EQ(p0.shader_name, std::string("glow_extract_h"));
    EXPECT_NEAR(p0.scale, 0.5F, 1e-6F);
    EXPECT_EQ(p0.output, std::string("rt_ping"));
    ASSERT_EQ(p0.uniform_bytes.size(), std::size_t{48});
    EXPECT_NEAR(read_packed<float>(p0.uniform_bytes, 8), 640.0F, 1e-5F);
    EXPECT_NEAR(read_packed<float>(p0.uniform_bytes, 12), 360.0F, 1e-5F);
    ASSERT_EQ(p0.textures.size(), std::size_t{3});

    // Pass 1: blur_v @ 0.5x (rt_ping -> rt_glow)
    const auto& p1 = plan.value().passes[1];
    EXPECT_EQ(p1.shader_name, std::string("blur_v"));
    EXPECT_NEAR(p1.scale, 0.5F, 1e-6F);
    EXPECT_EQ(p1.output, std::string("rt_glow"));
    ASSERT_EQ(p1.uniform_bytes.size(), std::size_t{32});
    EXPECT_NEAR(read_packed<float>(p1.uniform_bytes, 8), 640.0F, 1e-5F);
    EXPECT_NEAR(read_packed<float>(p1.uniform_bytes, 12), 360.0F, 1e-5F);
    EXPECT_NEAR(read_packed<float>(p1.uniform_bytes, 16), 0.0F, 1e-6F);
    EXPECT_NEAR(read_packed<float>(p1.uniform_bytes, 20), 1.0F, 1e-6F);
    ASSERT_EQ(p1.textures.size(), std::size_t{1});
    EXPECT_EQ(p1.textures[0].source, TextureSource::prev_pass);
    EXPECT_EQ(p1.textures[0].resource_ref, std::string("rt_ping"));

    // Pass 2: blur_v @ 0.25x H (rt_glow -> rt_ping)
    const auto& p2 = plan.value().passes[2];
    EXPECT_EQ(p2.shader_name, std::string("blur_v"));
    EXPECT_NEAR(p2.scale, 0.25F, 1e-6F);
    EXPECT_EQ(p2.output, std::string("rt_ping"));
    ASSERT_EQ(p2.uniform_bytes.size(), std::size_t{32});
    EXPECT_NEAR(read_packed<float>(p2.uniform_bytes, 8), 320.0F, 1e-5F);
    EXPECT_NEAR(read_packed<float>(p2.uniform_bytes, 12), 180.0F, 1e-5F);
    EXPECT_NEAR(read_packed<float>(p2.uniform_bytes, 16), 1.0F, 1e-6F);
    EXPECT_NEAR(read_packed<float>(p2.uniform_bytes, 20), 0.0F, 1e-6F);
    ASSERT_EQ(p2.textures.size(), std::size_t{1});
    EXPECT_EQ(p2.textures[0].resource_ref, std::string("rt_glow"));

    // Pass 3: blur_v @ 0.25x V (rt_ping -> rt_glow)
    const auto& p3 = plan.value().passes[3];
    EXPECT_EQ(p3.shader_name, std::string("blur_v"));
    EXPECT_NEAR(p3.scale, 0.25F, 1e-6F);
    EXPECT_EQ(p3.output, std::string("rt_glow"));
    ASSERT_EQ(p3.uniform_bytes.size(), std::size_t{32});
    EXPECT_NEAR(read_packed<float>(p3.uniform_bytes, 8), 320.0F, 1e-5F);
    EXPECT_NEAR(read_packed<float>(p3.uniform_bytes, 12), 180.0F, 1e-5F);
    EXPECT_NEAR(read_packed<float>(p3.uniform_bytes, 16), 0.0F, 1e-6F);
    EXPECT_NEAR(read_packed<float>(p3.uniform_bytes, 20), 1.0F, 1e-6F);
    ASSERT_EQ(p3.textures.size(), std::size_t{1});
    EXPECT_EQ(p3.textures[0].resource_ref, std::string("rt_ping"));

    // Pass 4: combine @ 1.0x (u_glow = rt_glow -> final)
    const auto& p4 = plan.value().passes[4];
    EXPECT_EQ(p4.shader_name, std::string("combine"));
    EXPECT_NEAR(p4.scale, 1.0F, 1e-6F);
    EXPECT_EQ(p4.output, std::string("final"));
    ASSERT_EQ(p4.uniform_bytes.size(), std::size_t{48});
    EXPECT_NEAR(read_packed<float>(p4.uniform_bytes, 8), 1280.0F, 1e-5F);
    EXPECT_NEAR(read_packed<float>(p4.uniform_bytes, 12), 720.0F, 1e-5F);
    EXPECT_TRUE(read_packed<float>(p4.uniform_bytes, 24) > 1.0F);  // u_glow_gain > 0
    ASSERT_EQ(p4.textures.size(), std::size_t{4});
    EXPECT_EQ(p4.textures[3].source, TextureSource::prev_pass);
    EXPECT_EQ(p4.textures[3].resource_ref, std::string("rt_glow"));
  }
}
