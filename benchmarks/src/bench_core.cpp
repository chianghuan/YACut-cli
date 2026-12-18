// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "bench_harness.hpp"

#include <cstdlib>
#include <iostream>
#include <memory>

#include "yacut/core/color_management.hpp"
#include "yacut/core/color_math.hpp"
#include "yacut/editor/media_probe.hpp"
#include "yacut/effect/effect_evaluator.hpp"
#include "yacut/effect/effect_manifest.hpp"
#include "yacut/effect/effect_package.hpp"
#include "yacut/effect/lua_effect_evaluator.hpp"
#include "yacut/effect/sha256.hpp"

namespace yacut::bench {

void run_core_benchmarks(BenchContext& ctx) {
  // B1. probe_media: MP4 与 PNG
  {
    const auto mp4_path = data_path("media-720p/BigBuckBunny-720p-av.mp4").string();
    const auto png_path = data_path("media-720p/badge-overlay.png").string();
    ctx.run(
        "probe_media_mp4", "core", 3, 25,
        [&]() {
          auto p = editor::probe_media(mp4_path);
          if (!p) {
            std::cerr << "probe_media_mp4 failed\n";
            std::exit(1);
          }
          BenchContext::sink = BenchContext::sink + static_cast<double>(p.value().duration.count());
        },
        1.0, "probes/s");

    ctx.run(
        "probe_media_png", "core", 3, 30,
        [&]() {
          auto p = editor::probe_media(png_path);
          if (!p) {
            std::cerr << "probe_media_png failed\n";
            std::exit(1);
          }
          BenchContext::sink =
              BenchContext::sink + static_cast<double>(p.value().video ? p.value().video->width : 0U);
        },
        1.0, "probes/s");
  }

  // B2. YACutEditor::create + load 冷启动（验证 OCIO 延迟加载零启动开销）
  {
    const auto draft_path = data_path("drafts/10-preview-video-embedded-audio-720p.json");
    const std::string draft_json = read_text_file(draft_path);
    const std::string resource_root = draft_path.parent_path().string();
    ctx.run(
        "editor_create_and_load_sdr", "core", 5, 50,
        [&]() {
          auto opener = std::make_shared<FileAssetOpener>();
          editor::EditorConfig cfg;
          cfg.resource_root = resource_root;
          cfg.asset_opener = opener;
          auto ed = editor::YACutEditor::create(cfg);
          if (!ed || !ed.value()->load(draft_json).ok()) {
            std::cerr << "editor_create_and_load_sdr failed\n";
            std::exit(1);
          }
          BenchContext::sink =
              BenchContext::sink + static_cast<double>(ed.value()->duration().count());
        },
        1.0, "loads/s");
  }

  // B3. color_math 微基准（gamut_matrix：编译期常量折叠 + O(1) 运行时查找表）
  {
    ctx.run(
        "color_math_gamut_matrix_100k", "core", 2, 15,
        [&]() {
          double acc = 0.0;
          for (int i = 0; i < 100000; ++i) {
            const auto m = core::color_math::gamut_matrix(hal::ColorPrimaries::bt2020,
                                                          hal::ColorPrimaries::bt709);
            acc += static_cast<double>(m.m[0][0] + m.m[1][1] + m.m[2][2]);
          }
          BenchContext::sink = acc;
        },
        100000.0, "mats/s");
  }

  // B3b. DirectUniformEvaluator 每帧 std140 UBO 打包与 sRGB->Linear 色彩转换吞吐基准
  {
    constexpr std::string_view kBenchManifest = R"json({
      "schema_version": 1,
      "id": "com.yacut.transition.burn_wipe",
      "version": "1.0.0",
      "kind": "transition",
      "entry_shader": { "metal_msl": "shaders/main.metal", "entry_point": "frag_main" },
      "params": [
        { "name": "intensity",  "type": "f64",  "default": 0.8 },
        { "name": "edge_width", "type": "f64",  "default": 0.08 },
        { "name": "edge_color", "type": "rgba", "default": [1.0, 0.45, 0.1, 1.0] }
      ],
      "textures": [
        { "binding": 1, "name": "u_tex_a", "source": "input_a" },
        { "binding": 2, "name": "u_tex_b", "source": "input_b" },
        { "binding": 3, "name": "u_noise", "source": "package_asset", "path": "assets/noise_mask.png" }
      ],
      "uniform_buffer": {
        "binding": 0,
        "size_bytes": 48,
        "fields": [
          { "name": "u_progress",     "type": "f32",  "offset": 0,  "size": 4,  "system": true },
          { "name": "u_duration_sec", "type": "f32",  "offset": 4,  "size": 4,  "system": true },
          { "name": "u_resolution",   "type": "vec2", "offset": 8,  "size": 8,  "system": true },
          { "name": "u_intensity",    "type": "f32",  "offset": 16, "size": 4,  "param": "intensity" },
          { "name": "u_edge_width",   "type": "f32",  "offset": 20, "size": 4,  "param": "edge_width" },
          { "name": "u_edge_color",   "type": "vec4", "offset": 32, "size": 16, "param": "edge_color" }
        ]
      }
    })json";

    auto parsed = effect::parse_effect_manifest(kBenchManifest);
    if (!parsed) {
      std::cerr << "effect_direct_uniform_eval manifest parse failed\n";
      std::exit(1);
    }
    effect::EffectPackage pkg;
    pkg.manifest = std::move(parsed.value());
    effect::DirectUniformEvaluator evaluator;
    const effect::EvaluatedArgs args{
        effect::NamedEvaluatedArg{"intensity", 1.25},
        effect::NamedEvaluatedArg{"edge_width", 0.09},
        effect::NamedEvaluatedArg{"edge_color", core::ColorRGBA{1.0F, 0.45F, 0.1F, 1.0F}},
    };

    ctx.run(
        "effect_direct_uniform_eval_100k", "core", 2, 10,
        [&]() {
          std::uint64_t acc = 0;
          effect::SystemUniforms sys{.progress = 0.0F, .duration_sec = 1.2F, .width = 1920.0F, .height = 1080.0F};
          for (int i = 0; i < 100000; ++i) {
            sys.progress = static_cast<float>(i & 1023) * (1.0F / 1023.0F);
            auto plan = evaluator.evaluate(pkg, sys, args, /*working_color_is_linear=*/true);
            if (!plan || plan.value().passes.empty()) {
              std::cerr << "effect_direct_uniform_eval failed\n";
              std::exit(1);
            }
            acc += static_cast<std::uint64_t>(
                std::to_integer<std::uint8_t>(plan.value().passes[0].uniform_bytes[32]));
          }
          BenchContext::sink = BenchContext::sink + static_cast<double>(acc);
        },
        100000.0, "frames/s");
  }

  // B3c. LuaEffectParamEvaluator 每帧 Lua 5.4 沙箱求值 + std140 UBO 打包吞吐基准
  {
    constexpr std::string_view kLuaBenchManifest = R"json({
      "schema_version": 1,
      "id": "com.yacut.transition.burn_wipe_lua_bench",
      "version": "1.0.0",
      "kind": "transition",
      "entry_shader": { "metal_msl": "shaders/main.metal", "entry_point": "frag_main" },
      "script": { "engine": "lua54", "entry": "scripts/eval.lua", "function": "eval" },
      "params": [
        { "name": "intensity",  "type": "f64",  "default": 1.0 },
        { "name": "edge_color", "type": "rgba", "default": [1.0, 0.45, 0.1, 1.0] }
      ],
      "textures": [
        { "binding": 1, "name": "u_tex_a", "source": "input_a" },
        { "binding": 2, "name": "u_tex_b", "source": "input_b" },
        { "binding": 3, "name": "u_noise", "source": "package_asset", "path": "assets/noise_mask.png" }
      ],
      "uniform_buffer": {
        "binding": 0,
        "size_bytes": 48,
        "fields": [
          { "name": "u_progress",       "type": "f32",  "offset": 0,  "size": 4,  "system": true },
          { "name": "u_duration_sec",   "type": "f32",  "offset": 4,  "size": 4,  "system": true },
          { "name": "u_resolution",     "type": "vec2", "offset": 8,  "size": 8,  "system": true },
          { "name": "u_burn_threshold", "type": "f32",  "offset": 16, "size": 4 },
          { "name": "u_edge_width",     "type": "f32",  "offset": 20, "size": 4 },
          { "name": "u_glow_gain",      "type": "f32",  "offset": 24, "size": 4 },
          { "name": "u_edge_color",     "type": "vec4", "offset": 32, "size": 16, "param": "edge_color" }
        ]
      }
    })json";

    constexpr std::string_view kLuaBenchScript = R"lua(
      function eval(sys, params)
        local p = sys.progress
        local k = params.intensity
        local c = params.edge_color
        local s = math.sin(p * math.pi)
        return {
          u_burn_threshold = p * p * (3.0 - 2.0 * p),
          u_edge_width     = (0.07 + 0.03 * math.min(sys.aspect, 2.0) * 0.5) * k * s,
          u_glow_gain      = 1.6 * k * (0.4 + 0.6 * s),
          u_edge_color     = { c[1], c[2], c[3], c[4] }
        }
      end
    )lua";

    auto parsed = effect::parse_effect_manifest(kLuaBenchManifest);
    if (!parsed) {
      std::cerr << "effect_lua_uniform_eval manifest parse failed\n";
      std::exit(1);
    }
    effect::EffectPackage pkg;
    pkg.manifest = std::move(parsed.value());
    pkg.script_source = std::string(kLuaBenchScript);
    pkg.sha256 = effect::sha256_hex(pkg.script_source);

    effect::LuaEffectParamEvaluator evaluator;
    const effect::EvaluatedArgs args{
        effect::NamedEvaluatedArg{"intensity", 1.25},
        effect::NamedEvaluatedArg{"edge_color", core::ColorRGBA{1.0F, 0.45F, 0.1F, 1.0F}},
    };

    ctx.run(
        "effect_lua_uniform_eval_100k", "core", 2, 10,
        [&]() {
          std::uint64_t acc = 0;
          effect::SystemUniforms sys{.progress = 0.0F,
                                     .duration_sec = 1.2F,
                                     .width = 1920.0F,
                                     .height = 1080.0F};
          for (int i = 0; i < 100000; ++i) {
            sys.progress = static_cast<float>(i & 1023) * (1.0F / 1023.0F);
            auto plan = evaluator.evaluate(pkg, sys, args, /*working_color_is_linear=*/true);
            if (!plan || plan.value().passes.empty()) {
              std::cerr << "effect_lua_uniform_eval failed: " << evaluator.last_error_message()
                        << "\n";
              std::exit(1);
            }
            acc += static_cast<std::uint64_t>(
                std::to_integer<std::uint8_t>(plan.value().passes[0].uniform_bytes[32]));
          }
          BenchContext::sink = BenchContext::sink + static_cast<double>(acc);
        },
        100000.0, "frames/s");
  }

  // B4. OCIO v2.5 ACES 2.0 冷烘焙 + 缓存命中（仅启用 OpenColorIO 的桌面构建运行）
  if (core::ocio_backend_available()) {
    core::ColorManagementConfig cm_cfg;
    cm_cfg.enabled = true;
    cm_cfg.lut_edge_size = 65;

    ctx.run(
        "ocio_aces2_init_and_bake_cold", "ocio", 1, 5,
        [&]() {
          auto backend = core::create_color_management_backend(cm_cfg);
          if (!backend) {
            std::cerr << "ocio init failed\n";
            std::exit(1);
          }
          const hal::ColorInfo srgb_color{
              hal::ColorPrimaries::bt709, hal::TransferFunction::srgb,
              hal::MatrixCoefficients::identity, hal::ColorRange::full, hal::BitDepth::bit8};
          auto lut = backend.value()->bake_input_lut(srgb_color, hal::ColorPrimaries::aces_ap1);
          if (!lut) {
            std::cerr << "ocio bake failed\n";
            std::exit(1);
          }
          BenchContext::sink = BenchContext::sink + static_cast<double>(lut->hash);
        },
        1.0, "bakes/s");

    auto backend = core::create_color_management_backend(cm_cfg);
    if (backend) {
      const hal::ColorInfo src_color{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                                     hal::MatrixCoefficients::bt709, hal::ColorRange::limited,
                                     hal::BitDepth::bit8};
      static_cast<void>(backend.value()->bake_input_lut(src_color, hal::ColorPrimaries::aces_ap1));

      ctx.run(
          "ocio_aces2_lut_cache_hit", "ocio", 10, 1000,
          [&]() {
            auto lut = backend.value()->bake_input_lut(src_color, hal::ColorPrimaries::aces_ap1);
            if (!lut) {
              std::cerr << "ocio cache lookup failed\n";
              std::exit(1);
            }
            BenchContext::sink = BenchContext::sink + static_cast<double>(lut->hash);
          },
          1.0, "lookups/s");
    }
  }
}

}  // namespace yacut::bench
