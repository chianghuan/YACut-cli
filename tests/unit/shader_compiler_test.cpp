// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "support/test_framework.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/runtime/video_token.hpp"
#include "yacut/effect/effect_evaluator.hpp"
#include "yacut/effect/effect_manifest.hpp"
#include "yacut/effect/effect_package.hpp"
#include "yacut/effect/lua_effect_evaluator.hpp"
#include "yacut/effect/shader_compiler.hpp"
#include "yacut/effect/spirv_validator.hpp"
#include "yacut/hal/renderer.hpp"

#if defined(YACUT_HAS_CLI_CORE)
#include "yacut/cli/cli.hpp"
#endif

#if defined(YACUT_HAS_APPLE_METAL_TEST)
#include "yacut/editor/effect_gpu_cache.hpp"
#include "yacut/platform/apple/imageio_image_decoder.hpp"
#include "yacut/platform/apple/metal_renderer.hpp"
#endif

namespace {

using nlohmann::json;
using yacut::core::AnimValueType;
using yacut::core::ColorRGBA;
using yacut::core::ErrorCode;
using yacut::core::FrameRef;
using yacut::core::VideoToken;
using yacut::effect::DirectUniformEvaluator;
using yacut::effect::EffectEvalPlan;
using yacut::effect::EffectKind;
using yacut::effect::EffectPackage;
using yacut::effect::EffectPackageRegistry;
using yacut::effect::EffectPackMode;
using yacut::effect::EffectParamDecl;
using yacut::effect::EvaluatedArgs;
using yacut::effect::GlslSourceSyntax;
using yacut::effect::InlineEffectSpec;
using yacut::effect::LuaEffectParamEvaluator;
using yacut::effect::NamedEvaluatedArg;
using yacut::effect::PassDispatch;
using yacut::effect::PassTextureBinding;
using yacut::effect::ShaderCompileDiagnostic;
using yacut::effect::ShaderCompileRequest;
using yacut::effect::SystemUniforms;
using yacut::effect::TextureColorMode;
using yacut::effect::TextureSource;
using yacut::effect::UniformFieldType;

struct ScopedTempDir {
  std::filesystem::path path;

  explicit ScopedTempDir(std::string_view tag) {
    static std::atomic<std::uint64_t> seq{0U};
    const std::uint64_t id = seq.fetch_add(1U, std::memory_order_relaxed);
    path = std::filesystem::temp_directory_path() /
           ("yacut_shader_compiler_test_" + std::string(tag) + "_" + std::to_string(id));
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
    std::filesystem::create_directories(path, ec);
  }

  ~ScopedTempDir() {
    if (!path.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
    }
  }
};

std::filesystem::path packages_dir() {
  return std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / "packages";
}

void write_text_file(const std::filesystem::path& path, std::string_view content) {
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
  ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
}

#if defined(YACUT_HAS_APPLE_METAL_TEST)

using yacut::editor::EffectGpuCache;
using yacut::hal::AlphaMode;
using yacut::hal::BitDepth;
using yacut::hal::BuiltinTextureKind;
using yacut::hal::ColorConvertRequest;
using yacut::hal::ColorInfo;
using yacut::hal::ColorPrimaries;
using yacut::hal::ColorRange;
using yacut::hal::CustomShaderRequest;
using yacut::hal::ExternalTexture;
using yacut::hal::IImageDecoder;
using yacut::hal::MatrixCoefficients;
using yacut::hal::PixelFormat;
using yacut::hal::ReadbackTarget;
using yacut::hal::SamplerAddress;
using yacut::hal::SamplerFilter;
using yacut::hal::ShaderTextureBinding;
using yacut::hal::TextureDescriptor;
using yacut::hal::TextureKind;
using yacut::hal::TransferFunction;
using yacut::platform::apple::ImageIOImageDecoder;
using yacut::platform::apple::MetalRenderer;

ColorInfo linear_working_color() {
  return ColorInfo{ColorPrimaries::bt709, TransferFunction::linear, MatrixCoefficients::identity,
                   ColorRange::full, BitDepth::float16, AlphaMode::premultiplied};
}

SamplerFilter map_hal_filter(yacut::effect::SamplerFilter f) noexcept {
  return f == yacut::effect::SamplerFilter::nearest ? SamplerFilter::nearest
                                                    : SamplerFilter::linear;
}

SamplerAddress map_hal_address(yacut::effect::SamplerAddress a) noexcept {
  switch (a) {
    case yacut::effect::SamplerAddress::repeat:
      return SamplerAddress::repeat;
    case yacut::effect::SamplerAddress::mirrored_repeat:
      return SamplerAddress::mirrored_repeat;
    case yacut::effect::SamplerAddress::clamp_to_edge:
    default:
      return SamplerAddress::clamp_to_edge;
  }
}

std::vector<std::uint8_t> make_test_gradient_bgra(std::uint32_t w, std::uint32_t h, bool clip_a) {
  std::vector<std::uint8_t> bgra(static_cast<std::size_t>(w) * h * 4U, 255U);
  for (std::uint32_t y = 0U; y < h; ++y) {
    const float v = h > 1U ? static_cast<float>(y) / static_cast<float>(h - 1U) : 0.0F;
    for (std::uint32_t x = 0U; x < w; ++x) {
      const float u = w > 1U ? static_cast<float>(x) / static_cast<float>(w - 1U) : 0.0F;
      const std::size_t idx = (static_cast<std::size_t>(y) * w + x) * 4U;
      if (clip_a) {
        bgra[idx + 0U] = static_cast<std::uint8_t>(std::lround(30.0F + 25.0F * (1.0F - u)));
        bgra[idx + 1U] = static_cast<std::uint8_t>(std::lround(40.0F + 35.0F * u));
        bgra[idx + 2U] = static_cast<std::uint8_t>(std::lround(190.0F - 50.0F * v));
        bgra[idx + 3U] = 255U;
      } else {
        bgra[idx + 0U] = static_cast<std::uint8_t>(std::lround(180.0F - 40.0F * u));
        bgra[idx + 1U] = static_cast<std::uint8_t>(std::lround(55.0F + 60.0F * v));
        bgra[idx + 2U] = static_cast<std::uint8_t>(std::lround(25.0F + 20.0F * u));
        bgra[idx + 3U] = 255U;
      }
    }
  }
  return bgra;
}

FrameRef upload_bgra_to_linear_f16(MetalRenderer& renderer, const std::vector<std::uint8_t>& bgra,
                                   std::uint32_t w, std::uint32_t h) {
  ExternalTexture ext;
  ext.native_handle = bgra.data();
  ext.kind = TextureKind::cpu_buffer;
  ext.format = PixelFormat::bgra8;
  ext.width = w;
  ext.height = h;
  ext.color = ColorInfo{ColorPrimaries::bt709, TransferFunction::srgb, MatrixCoefficients::identity,
                        ColorRange::full, BitDepth::bit8, AlphaMode::straight};
  auto imported = renderer.context().import_texture(ext);
  if (!imported) {
    return {};
  }
  ColorConvertRequest creq;
  creq.input = imported.value().frame;
  creq.output_width = w;
  creq.output_height = h;
  creq.output_format = PixelFormat::rgba16f;
  creq.output_color = linear_working_color();
  auto converted =
      yacut::core::sync_wait(renderer.color_convert_renderer()->render(creq, VideoToken{}));
  if (!converted || !renderer.context().wait_cpu(converted.value().frame.sync())) {
    return {};
  }
  return converted.value().frame;
}

std::vector<std::uint8_t> readback_srgb_bgra8(MetalRenderer& renderer, const FrameRef& frame,
                                              std::uint32_t w, std::uint32_t h) {
  std::vector<std::uint8_t> out(static_cast<std::size_t>(w) * h * 4U, 0U);
  ReadbackTarget rb;
  rb.data = out.data();
  rb.stride = static_cast<std::size_t>(w) * 4U;
  rb.width = w;
  rb.height = h;
  rb.format = PixelFormat::bgra8;
  rb.output_color = ColorInfo{ColorPrimaries::bt709, TransferFunction::srgb,
                              MatrixCoefficients::identity, ColorRange::full, BitDepth::bit8};
  if (!renderer.context().readback(frame, rb).ok()) {
    return {};
  }
  return out;
}

BuiltinTextureKind parse_builtin_kind(std::string_view ref) noexcept {
  if (ref == "white" || ref == "builtin:white") return BuiltinTextureKind::white;
  if (ref == "transparent" || ref == "builtin:transparent") return BuiltinTextureKind::transparent;
  return BuiltinTextureKind::black;
}

TextureColorMode lookup_asset_color_mode(const EffectPackage& pkg, std::string_view pass_shader,
                                         std::uint32_t binding, std::string_view path) noexcept {
  for (const auto& slot : pkg.manifest.shader_textures(pass_shader)) {
    if (slot.binding == binding) {
      return slot.color_mode;
    }
  }
  for (const auto& slot : pkg.manifest.textures) {
    if (slot.path == path) {
      return slot.color_mode;
    }
  }
  return TextureColorMode::data;
}

// 完整执行单 Pass / 多 Pass EffectPackage（支持 "rt_*" 临时纹理乒乓、package_asset 与 builtin 占位纹理），
// 回读 sRGB BGRA8 像素缓冲用于对比离线预编译包与明文即时编译包的真实 GPU 渲染输出。
std::vector<std::uint8_t> execute_package_on_gpu(MetalRenderer& renderer, const EffectPackage& pkg,
                                                 const FrameRef& input_a, const FrameRef& input_b,
                                                 std::uint32_t w, std::uint32_t h, float progress,
                                                 const EvaluatedArgs& args = {}) {
  auto* csr = renderer.custom_shader_renderer();
  if (csr == nullptr) {
    return {};
  }

  std::vector<std::unique_ptr<IImageDecoder>> decoders;
  decoders.push_back(std::make_unique<ImageIOImageDecoder>());
  EffectGpuCache cache(renderer, decoders);

  LuaEffectParamEvaluator evaluator;
  const SystemUniforms sys{
      .progress = progress,
      .duration_sec = 1.2F,
      .width = static_cast<float>(w),
      .height = static_cast<float>(h),
  };
  const auto plan = evaluator.evaluate(pkg, sys, args, /*working_color_is_linear=*/true);
  if (!plan || plan.value().passes.empty()) {
    return {};
  }

  const ColorInfo work_color = linear_working_color();
  std::unordered_map<std::string, FrameRef> named_rts;
  FrameRef prev_output;
  FrameRef final_output;

  for (const PassDispatch& pass : plan.value().passes) {
    const auto prog = cache.get_or_load_program(pkg, pass.shader_name, PixelFormat::rgba16f);
    if (!prog) {
      return {};
    }

    std::vector<ShaderTextureBinding> bindings;
    bindings.reserve(pass.textures.size());
    for (const PassTextureBinding& tb : pass.textures) {
      FrameRef tex;
      switch (tb.source) {
        case TextureSource::input_a:
          tex = input_a;
          break;
        case TextureSource::input_b:
          tex = input_b;
          break;
        case TextureSource::package_asset: {
          std::string rel = tb.resource_ref;
          if (rel.starts_with("pkg:")) {
            rel.erase(0U, 4U);
          }
          const TextureColorMode cm =
              lookup_asset_color_mode(pkg, pass.shader_name, tb.binding, rel);
          auto loaded_tex = cache.get_or_load_asset_texture(pkg, rel, cm, work_color);
          if (!loaded_tex) return {};
          tex = loaded_tex.value();
          break;
        }
        case TextureSource::prev_pass: {
          if (!tb.resource_ref.empty() && tb.resource_ref != "prev_pass") {
            const auto it = named_rts.find(tb.resource_ref);
            if (it == named_rts.end()) return {};
            tex = it->second;
          } else {
            tex = prev_output;
          }
          break;
        }
        case TextureSource::builtin: {
          auto btex = cache.get_builtin_texture(parse_builtin_kind(tb.resource_ref));
          if (!btex) return {};
          tex = btex.value();
          break;
        }
      }
      if (!tex.valid()) {
        return {};
      }
      bindings.push_back(ShaderTextureBinding{
          .binding = tb.binding,
          .texture = std::move(tex),
          .filter = map_hal_filter(tb.filter),
          .address = map_hal_address(tb.address),
      });
    }

    const std::uint32_t out_w =
        std::max(1U, static_cast<std::uint32_t>(std::lround(static_cast<float>(w) * pass.scale)));
    const std::uint32_t out_h =
        std::max(1U, static_cast<std::uint32_t>(std::lround(static_cast<float>(h) * pass.scale)));

    CustomShaderRequest req;
    req.program = prog.value();
    req.textures = bindings;
    req.uniform_bytes = pass.uniform_bytes;
    req.output = TextureDescriptor{TextureKind::native_texture, PixelFormat::rgba16f, out_w, out_h};
    req.output_color = work_color;

    auto rendered = yacut::core::sync_wait(csr->render(req, VideoToken{}));
    if (!rendered || !rendered.value().frame.valid()) {
      return {};
    }

    prev_output = rendered.value().frame;
    if (pass.output.empty() || pass.output == "final") {
      final_output = rendered.value().frame;
    } else {
      named_rts[pass.output] = rendered.value().frame;
    }
  }

  if (!final_output.valid()) {
    final_output = prev_output;
  }
  if (!final_output.valid()) {
    return {};
  }
  return readback_srgb_bgra8(renderer, final_output, w, h);
}

double max_normalized_pixel_diff(const std::vector<std::uint8_t>& a,
                                 const std::vector<std::uint8_t>& b) {
  if (a.size() != b.size() || a.empty()) {
    return 1.0;
  }
  int max_diff = 0;
  for (std::size_t i = 0U; i < a.size(); ++i) {
    const int d = std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i]));
    if (d > max_diff) {
      max_diff = d;
    }
  }
  return static_cast<double>(max_diff) / 255.0;
}

double mean_normalized_pixel_diff(const std::vector<std::uint8_t>& a,
                                  const std::vector<std::uint8_t>& b) {
  if (a.size() != b.size() || a.empty()) {
    return 1.0;
  }
  double sum = 0.0;
  for (std::size_t i = 0U; i < a.size(); ++i) {
    sum += static_cast<double>(std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i]))) / 255.0;
  }
  return sum / static_cast<double>(a.size());
}

#endif  // defined(YACUT_HAS_APPLE_METAL_TEST)

}  // namespace

// 1. 真包零打包裸源码目录直读对账（单 Pass burn_wipe_lua_src + 多 Pass glow_burn_wipe_src + 其余样本包）
TEST(shader_compiler, BareSourceDirectoriesMatchPrecompiledYafxReflectionAndGpuRender) {
  struct PackagePair {
    const char* src_dir;
    const char* precompiled_yafx;
  };
  const std::array<PackagePair, 5> kPairs{{
      {"burn_wipe_lua_src", "burn_wipe_lua.yafx"},
      {"glow_burn_wipe_src", "glow_burn_wipe.yafx"},
      {"burn_wipe_src", "burn_wipe.yafx"},
      {"cross_dissolve_src", "cross_dissolve.yafx"},
      {"retro_prism_src", "retro_prism.yafx"},
  }};

  for (const auto& pair : kPairs) {
    std::vector<ShaderCompileDiagnostic> diags;
    const auto src_pkg =
        yacut::effect::load_effect_package(packages_dir() / pair.src_dir, &diags);
    ASSERT_TRUE(src_pkg.has_value());
    EXPECT_TRUE(diags.empty());

    const auto yafx_pkg =
        yacut::effect::load_effect_package(packages_dir() / pair.precompiled_yafx);
    ASSERT_TRUE(yafx_pkg.has_value());

    const auto& sm = src_pkg.value().manifest;
    const auto& ym = yafx_pkg.value().manifest;
    EXPECT_EQ(sm.id, ym.id);
    EXPECT_EQ(sm.version, ym.version);
    EXPECT_EQ(sm.kind, ym.kind);
    EXPECT_EQ(sm.params, ym.params);
    EXPECT_EQ(sm.script, ym.script);
    EXPECT_EQ(sm.shader_uniform_buffer(""), ym.shader_uniform_buffer(""));
    EXPECT_EQ(sm.shader_textures(""), ym.shader_textures(""));
    EXPECT_EQ(src_pkg.value().shaders.size(), yafx_pkg.value().shaders.size());
    EXPECT_FALSE(src_pkg.value().entry_shader.vulkan_spv.empty());
#if defined(__APPLE__) || (defined(YACUT_HAS_SPIRV_CROSS_MSL) && YACUT_HAS_SPIRV_CROSS_MSL)
    EXPECT_FALSE(src_pkg.value().entry_shader.metal_msl.empty());
#endif

    for (const auto& [sname, _] : ym.shaders) {
      ASSERT_TRUE(sm.shaders.contains(sname));
      EXPECT_EQ(sm.shader_uniform_buffer(sname), ym.shader_uniform_buffer(sname));
      EXPECT_EQ(sm.shader_textures(sname), ym.shader_textures(sname));
      ASSERT_TRUE(src_pkg.value().shaders.contains(sname));
      EXPECT_FALSE(src_pkg.value().shaders.at(sname).vulkan_spv.empty());
#if defined(__APPLE__) || (defined(YACUT_HAS_SPIRV_CROSS_MSL) && YACUT_HAS_SPIRV_CROSS_MSL)
      EXPECT_FALSE(src_pkg.value().shaders.at(sname).metal_msl.empty());
#endif
    }
  }

#if defined(YACUT_HAS_APPLE_METAL_TEST)
  MetalRenderer renderer;
  if (renderer.valid()) {
    constexpr std::uint32_t kW = 96U;
    constexpr std::uint32_t kH = 64U;
    const auto bgra_a = make_test_gradient_bgra(kW, kH, /*clip_a=*/true);
    const auto bgra_b = make_test_gradient_bgra(kW, kH, /*clip_a=*/false);
    const FrameRef tex_a = upload_bgra_to_linear_f16(renderer, bgra_a, kW, kH);
    const FrameRef tex_b = upload_bgra_to_linear_f16(renderer, bgra_b, kW, kH);
    ASSERT_TRUE(tex_a.valid() && tex_b.valid());

    // 1a. burn_wipe_lua_src vs burn_wipe_lua.yafx GPU 渲染像素对账
    const auto burn_src =
        yacut::effect::load_effect_package(packages_dir() / "burn_wipe_lua_src");
    const auto burn_yafx =
        yacut::effect::load_effect_package(packages_dir() / "burn_wipe_lua.yafx");
    ASSERT_TRUE(burn_src.has_value() && burn_yafx.has_value());

    for (const float p : {0.25F, 0.50F, 0.75F}) {
      const auto px_src =
          execute_package_on_gpu(renderer, burn_src.value(), tex_a, tex_b, kW, kH, p);
      const auto px_ref =
          execute_package_on_gpu(renderer, burn_yafx.value(), tex_a, tex_b, kW, kH, p);
      ASSERT_FALSE(px_src.empty());
      ASSERT_EQ(px_src.size(), px_ref.size());
      EXPECT_TRUE(mean_normalized_pixel_diff(px_src, px_ref) < 1e-3);
      EXPECT_TRUE(max_normalized_pixel_diff(px_src, px_ref) < 1e-2);
      if (p >= 0.50F) {
        // 确认转场中后段确实渲染出了非原图 A 的燃烧混合效果
        EXPECT_TRUE(mean_normalized_pixel_diff(px_src, bgra_a) > 0.05);
      }
    }

    // 1b. 多 Pass glow_burn_wipe_src vs glow_burn_wipe.yafx GPU 渲染像素对账（含半分辨率/1/4 分辨率模糊链与条件短路）
    const auto glow_src =
        yacut::effect::load_effect_package(packages_dir() / "glow_burn_wipe_src");
    const auto glow_yafx =
        yacut::effect::load_effect_package(packages_dir() / "glow_burn_wipe.yafx");
    ASSERT_TRUE(glow_src.has_value() && glow_yafx.has_value());

    const EvaluatedArgs glow_active_args{
        NamedEvaluatedArg{"intensity", 1.2},
        NamedEvaluatedArg{"glow", 1.5},
        NamedEvaluatedArg{"blur_passes", std::int64_t{3}},
    };
    const EvaluatedArgs glow_short_circuit_args{
        NamedEvaluatedArg{"glow", 0.0},
    };

    for (const auto& eval_args : {glow_active_args, glow_short_circuit_args}) {
      const auto px_src = execute_package_on_gpu(renderer, glow_src.value(), tex_a, tex_b, kW, kH,
                                                 0.50F, eval_args);
      const auto px_ref = execute_package_on_gpu(renderer, glow_yafx.value(), tex_a, tex_b, kW, kH,
                                                 0.50F, eval_args);
      ASSERT_FALSE(px_src.empty());
      ASSERT_EQ(px_src.size(), px_ref.size());
      EXPECT_TRUE(mean_normalized_pixel_diff(px_src, px_ref) < 1e-3);
      EXPECT_TRUE(max_normalized_pixel_diff(px_src, px_ref) < 1e-2);
    }
  }
#endif
}

// 2. Body-Only 极简模板模式、std140 16B 对齐反射、compile_inline_effect_package 与精准行号回映
TEST(shader_compiler, BodyOnlyInlineCompilationGpuRenderAndExactLineMapping) {
  static constexpr std::string_view kBodyOnlyShader = R"GLSL(vec3 apply_gain(vec3 rgb, float g) {
  return rgb * g;
}

vec4 effect_main(vec2 uv) {
  vec4 src = texture(u_input, uv);
  vec3 tinted = mix(src.rgb, u_tint.rgb, clamp(u_mix_amount, 0.0, 1.0));
  if (u_invert_flag) {
    tinted = vec3(1.0) - tinted;
  }
  return vec4(apply_gain(tinted, 1.0 + 0.0 * (u_progress + u_aspect)), src.a);
}
)GLSL";

  EXPECT_EQ(yacut::effect::detect_glsl_source_syntax(kBodyOnlyShader), GlslSourceSyntax::body_only);
  EXPECT_EQ(yacut::effect::detect_glsl_source_syntax("/* header */\n// comment\n#version 450\nvoid main(){}"),
            GlslSourceSyntax::full_glsl_450);

  InlineEffectSpec spec;
  spec.id = "com.yacut.inline.tint_invert";
  spec.version = "1.0.0";
  spec.kind = EffectKind::filter;
  spec.glsl_source = std::string(kBodyOnlyShader);
  spec.params = {
      EffectParamDecl{.name = "mix_amount", .type = AnimValueType::f64, .default_value = 0.5},
      EffectParamDecl{.name = "invert_flag", .type = AnimValueType::boolean, .default_value = false},
      EffectParamDecl{.name = "tint",
                      .type = AnimValueType::color_rgba,
                      .default_value = ColorRGBA{0.2F, 0.8F, 0.4F, 1.0F}},
  };

  std::vector<ShaderCompileDiagnostic> diags;
  const auto pkg_res = yacut::effect::compile_inline_effect_package(spec, &diags);
  ASSERT_TRUE(pkg_res.has_value());
  EXPECT_TRUE(diags.empty());

  const EffectPackage& pkg = pkg_res.value();
  const auto& ubo = pkg.manifest.shader_uniform_buffer("");
  // std140: u_progress(0,4), u_duration_sec(4,4), u_resolution(8,8), u_aspect(16,4),
  // u_mix_amount(20,4), u_invert_flag(24,4), pad(28..32), u_tint(32,16) -> total 48 bytes (16B aligned).
  EXPECT_EQ(ubo.binding, 0U);
  EXPECT_EQ(ubo.size_bytes % 16U, 0U);
  EXPECT_EQ(ubo.size_bytes, 48U);
  ASSERT_EQ(ubo.fields.size(), std::size_t{7});
  EXPECT_TRUE(ubo.fields[0].is_system);
  EXPECT_EQ(ubo.fields[4].name, std::string("u_mix_amount"));
  EXPECT_EQ(ubo.fields[4].param, std::string("mix_amount"));
  EXPECT_EQ(ubo.fields[5].name, std::string("u_invert_flag"));
  // GLSL std140 UBO 将 bool 成员编译为 32-bit uint/bool，DirectUniformEvaluator 对 u32/boolean 均支持 bool 打包。
  EXPECT_TRUE(ubo.fields[5].type == UniformFieldType::boolean ||
              ubo.fields[5].type == UniformFieldType::u32);
  EXPECT_EQ(ubo.fields[5].param, std::string("invert_flag"));
  EXPECT_EQ(ubo.fields[6].name, std::string("u_tint"));
  EXPECT_EQ(ubo.fields[6].offset, 32U);
  EXPECT_EQ(ubo.fields[6].param, std::string("tint"));

  // 自动推导默认纹理槽：u_input @ binding 1 -> TextureSource::input_a
  const auto& tex_slots = pkg.manifest.shader_textures("");
  ASSERT_EQ(tex_slots.size(), std::size_t{1});
  EXPECT_EQ(tex_slots[0].binding, 1U);
  EXPECT_EQ(tex_slots[0].name, std::string("u_input"));
  EXPECT_EQ(tex_slots[0].source, TextureSource::input_a);

  // 检验 SHA-256 对源码修改敏感且未修改时确定性一致
  InlineEffectSpec modified_spec = spec;
  modified_spec.glsl_source += "\n// modified\n";
  const auto pkg_mod = yacut::effect::compile_inline_effect_package(modified_spec);
  const auto pkg_same = yacut::effect::compile_inline_effect_package(spec);
  ASSERT_TRUE(pkg_mod.has_value() && pkg_same.has_value());
  EXPECT_EQ(pkg.sha256, pkg_same.value().sha256);
  EXPECT_NE(pkg.sha256, pkg_mod.value().sha256);

#if defined(YACUT_HAS_APPLE_METAL_TEST)
  MetalRenderer renderer;
  if (renderer.valid()) {
    const std::vector<std::uint8_t> white_bgra(std::size_t{16} * 16U * 4U, 255U);
    const FrameRef tex_white = upload_bgra_to_linear_f16(renderer, white_bgra, 16U, 16U);
    ASSERT_TRUE(tex_white.valid());

    // mix_amount=1.0, invert_flag=false -> 输出 tint = sRGB(0.2, 0.8, 0.4)
    const EvaluatedArgs tint_only_args{
        NamedEvaluatedArg{"mix_amount", 1.0},
        NamedEvaluatedArg{"invert_flag", false},
        NamedEvaluatedArg{"tint", ColorRGBA{0.2F, 0.8F, 0.4F, 1.0F}},
    };
    const auto out_bgra = execute_package_on_gpu(renderer, pkg, tex_white, FrameRef{}, 16U, 16U,
                                                 0.5F, tint_only_args);
    ASSERT_EQ(out_bgra.size(), std::size_t{16} * 16U * 4U);
    // BGRA8: B ≈ 0.4*255=102, G ≈ 0.8*255=204, R ≈ 0.2*255=51, A = 255
    EXPECT_NEAR(out_bgra[0], 102, 3);
    EXPECT_NEAR(out_bgra[1], 204, 3);
    EXPECT_NEAR(out_bgra[2], 51, 3);
    EXPECT_EQ(out_bgra[3], 255U);
  }
#endif

  // 故意在 Body-Only 用户源码第 3 行制造语法/语义错误，验证返回的 diagnostic.line == 3！
  static constexpr std::string_view kBrokenLine3BodyOnly =
      "vec4 effect_main(vec2 uv) {\n"
      "  vec4 c = texture(u_input, uv);\n"
      "  float broken = undeclared_symbol_on_line_3 + ;\n"
      "  return c;\n"
      "}\n";

  ShaderCompileRequest bad_req;
  bad_req.glsl_source = kBrokenLine3BodyOnly;
  bad_req.shader_name = "inline_broken.frag";
  bad_req.effect_kind = EffectKind::filter;

  std::vector<ShaderCompileDiagnostic> err_diags;
  const auto bad_res = yacut::effect::compile_glsl_shader(bad_req, &err_diags);
  EXPECT_FALSE(bad_res.has_value());
  ASSERT_FALSE(err_diags.empty());
  EXPECT_EQ(err_diags[0].shader_name, std::string("inline_broken.frag"));
  EXPECT_EQ(err_diags[0].line, 3);
  EXPECT_TRUE(err_diags[0].column > 0);
  EXPECT_FALSE(err_diags[0].message.empty());
}

// 3. 安全门禁拦截测试：float64 / 非法扩展与能力 / 超 16KB UBO / 超 8 路纹理 / 超 64K 词 SPIR-V 炸弹
TEST(shader_compiler, SecurityGatesRejectDisallowedCapabilitiesExtensionsAndQuotas) {
  auto expect_rejected = [](std::string_view glsl_src, ErrorCode expected_err) {
    ShaderCompileRequest req;
    req.glsl_source = glsl_src;
    req.shader_name = "gate_test.frag";
    req.standalone_shader_check = true;
    std::vector<ShaderCompileDiagnostic> diags;
    const auto res = yacut::effect::compile_glsl_shader(req, &diags);
    EXPECT_FALSE(res.has_value());
    if (!res.has_value()) {
      EXPECT_EQ(res.error(), expected_err);
    }
    EXPECT_FALSE(diags.empty());
  };

  // 3a. Float64 (double) capability 拦截
  expect_rejected(R"GLSL(#version 450
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;
void main() {
  double d = double(v_uv.x) * 2.0LF;
  out_color = vec4(float(d), 0.0, 0.0, 1.0);
}
)GLSL",
                  ErrorCode::unsupported_format);

  // 3b. 非法扩展（GL_EXT_nonuniform_qualifier -> OpExtension SPV_EXT_descriptor_indexing）拦截
  expect_rejected(R"GLSL(#version 450
#extension GL_EXT_nonuniform_qualifier : require
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;
layout(set = 0, binding = 1) uniform sampler2D u_tex[];
void main() {
  int idx = int(v_uv.x * 2.0);
  out_color = texture(u_tex[nonuniformEXT(idx)], v_uv);
}
)GLSL",
                  ErrorCode::unsupported_format);

  // 3c. UBO 超过 16 KB (1025 * 16 = 16,400 bytes > 16,384 bytes) 拦截
  expect_rejected(R"GLSL(#version 450
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;
layout(set = 0, binding = 0, std140) uniform Params {
  vec4 u_big_table[1025];
};
void main() {
  out_color = u_big_table[0] + vec4(v_uv, 0.0, 0.0);
}
)GLSL",
                  ErrorCode::unsupported_format);

  // 3d. 纹理槽超过 8 路（9 路 sampler2D）拦截
  expect_rejected(R"GLSL(#version 450
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;
layout(set = 0, binding = 1) uniform sampler2D t1;
layout(set = 0, binding = 2) uniform sampler2D t2;
layout(set = 0, binding = 3) uniform sampler2D t3;
layout(set = 0, binding = 4) uniform sampler2D t4;
layout(set = 0, binding = 5) uniform sampler2D t5;
layout(set = 0, binding = 6) uniform sampler2D t6;
layout(set = 0, binding = 7) uniform sampler2D t7;
layout(set = 0, binding = 8) uniform sampler2D t8;
layout(set = 0, binding = 9) uniform sampler2D t9;
void main() {
  out_color = texture(t1, v_uv) + texture(t2, v_uv) + texture(t3, v_uv) +
              texture(t4, v_uv) + texture(t5, v_uv) + texture(t6, v_uv) +
              texture(t7, v_uv) + texture(t8, v_uv) + texture(t9, v_uv);
}
)GLSL",
                  ErrorCode::unsupported_format);

  // 3e. SSBO (storage buffer) 拦截
  expect_rejected(R"GLSL(#version 450
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;
layout(set = 0, binding = 1) buffer IllegalSsbo {
  vec4 data[];
};
void main() {
  out_color = data[0];
}
)GLSL",
                  ErrorCode::unsupported_format);

  // 3f. SPIR-V 超大词数（> 65,536 words）防展开炸弹护栏
  {
    constexpr std::size_t kBombWords = yacut::effect::kMaxSpirvWords + 1U;
    std::vector<std::uint32_t> words(kBombWords, (1U << 16U) | 0U /* OpNop */);
    words[0] = yacut::effect::kSpirvMagic;
    words[1] = yacut::effect::kMaxSpirvVersion;
    words[2] = 0U;
    words[3] = 8U;
    words[4] = 0U;
    const std::span<const std::byte> spv_bytes(reinterpret_cast<const std::byte*>(words.data()),
                                               words.size() * sizeof(std::uint32_t));
    std::string detail;
    const auto st = yacut::effect::validate_spirv_binary(spv_bytes, 0U, 0U, &detail);
    EXPECT_FALSE(st.ok());
    EXPECT_EQ(st.error(), ErrorCode::unsupported_format);
    EXPECT_TRUE(detail.find("word count") != std::string::npos);
  }
}

// 4. CLI `yacut effect check` & `yacut effect pack`（precompiled 与 source 双模式确定性往返与 GPU 对账）
TEST(shader_compiler, CliEffectCheckAndPackPrecompiledAndSourceRoundtrips) {
  ScopedTempDir tmp("cli_pack");

  // 4a. C++ 层 pack_effect_package_to_zip_bytes 双模式确定性与往返加载校验
  const std::filesystem::path glow_src_dir = packages_dir() / "glow_burn_wipe_src";
  const auto pre_bytes_1 =
      yacut::effect::pack_effect_package_to_zip_bytes(glow_src_dir, EffectPackMode::precompiled);
  const auto pre_bytes_2 =
      yacut::effect::pack_effect_package_to_zip_bytes(glow_src_dir, EffectPackMode::precompiled);
  ASSERT_TRUE(pre_bytes_1.has_value() && pre_bytes_2.has_value());
  // 固定时间戳 + 字典序条目确保两次打包字节流 100% 一致
  EXPECT_EQ(pre_bytes_1.value(), pre_bytes_2.value());

  const auto src_mode_bytes_1 =
      yacut::effect::pack_effect_package_to_zip_bytes(glow_src_dir, EffectPackMode::source);
  const auto src_mode_bytes_2 =
      yacut::effect::pack_effect_package_to_zip_bytes(glow_src_dir, EffectPackMode::source);
  ASSERT_TRUE(src_mode_bytes_1.has_value() && src_mode_bytes_2.has_value());
  EXPECT_EQ(src_mode_bytes_1.value(), src_mode_bytes_2.value());
  // source 模式不含 .spv / .metal，包体积应小于 precompiled 模式
  EXPECT_TRUE(src_mode_bytes_1.value().size() < pre_bytes_1.value().size());

  const auto loaded_pre = yacut::effect::load_effect_package_from_zip_bytes(pre_bytes_1.value());
  const auto loaded_src =
      yacut::effect::load_effect_package_from_zip_bytes(src_mode_bytes_1.value());
  ASSERT_TRUE(loaded_pre.has_value() && loaded_src.has_value());
  EXPECT_EQ(loaded_pre.value().manifest.shader_uniform_buffer("combine"),
            loaded_src.value().manifest.shader_uniform_buffer("combine"));
  EXPECT_EQ(loaded_pre.value().manifest.shader_uniform_buffer("blur_v"),
            loaded_src.value().manifest.shader_uniform_buffer("blur_v"));

#if defined(YACUT_HAS_CLI_CORE)
  using yacut::cli::ExitCode;

  // 4b. `yacut effect check` 校验裸目录、预编译 .yafx 与单文件 .frag
  {
    const auto res = yacut::cli::run_args(std::array<std::string, 4>{
        "effect", "check", glow_src_dir.generic_string(), "--json"});
    ASSERT_EQ(res.exit_code, ExitCode::ok);
    const json env = json::parse(res.stdout_text);
    EXPECT_TRUE(env.at("ok").get<bool>());
    EXPECT_EQ(env.at("command").get<std::string>(), std::string("effect check"));
    EXPECT_EQ(env.at("data").at("id").get<std::string>(),
              std::string("com.yacut.transition.glow_burn_wipe"));
    EXPECT_EQ(env.at("data").at("kind").get<std::string>(), std::string("transition"));
    EXPECT_EQ(env.at("data").at("passes").size(), std::size_t{3});
  }

  // 单文件 Body-Only .frag 检查（正常 + 第 3 行错误精准 JSON 诊断）
  {
    const std::filesystem::path good_frag = tmp.path / "good_body.frag";
    write_text_file(good_frag,
                    "vec4 effect_main(vec2 uv) {\n"
                    "  return texture(u_input, uv) * u_progress;\n"
                    "}\n");
    const auto ok_res = yacut::cli::run_args(
        std::array<std::string, 4>{"effect", "check", good_frag.generic_string(), "--json"});
    ASSERT_EQ(ok_res.exit_code, ExitCode::ok);
    const json ok_json = json::parse(ok_res.stdout_text);
    EXPECT_EQ(ok_json.at("data").at("target_type").get<std::string>(), std::string("shader"));
    EXPECT_EQ(ok_json.at("data").at("passes")[0].at("syntax").get<std::string>(),
              std::string("body_only"));

    const std::filesystem::path bad_frag = tmp.path / "bad_body.frag";
    write_text_file(bad_frag,
                    "vec4 effect_main(vec2 uv) {\n"
                    "  vec2 p = uv;\n"
                    "  return vec4(missing_var_line_3);\n"
                    "}\n");
    const auto err_res = yacut::cli::run_args(
        std::array<std::string, 4>{"effect", "check", bad_frag.generic_string(), "--json"});
    EXPECT_EQ(err_res.exit_code, ExitCode::validation_error);
    const json err_json = json::parse(err_res.stdout_text);
    EXPECT_FALSE(err_json.at("ok").get<bool>());
    const json& diags = err_json.at("data").at("diagnostics");
    ASSERT_FALSE(diags.empty());
    EXPECT_EQ(diags[0].at("shader").get<std::string>(), std::string("bad_body.frag"));
    EXPECT_EQ(diags[0].at("line").get<int>(), 3);
    EXPECT_TRUE(diags[0].at("column").get<int>() > 0);
  }

  // 4c. `yacut effect pack` 双模式 CLI 打包落盘与注册表加载 + GPU 对账
  const std::filesystem::path burn_src_dir = packages_dir() / "burn_wipe_lua_src";
  const std::filesystem::path packed_pre_path = tmp.path / "burn_precompiled.yafx";
  const std::filesystem::path packed_src_path = tmp.path / "burn_source.yafx";

  {
    const auto r_pre = yacut::cli::run_args(std::array<std::string, 8>{
        "effect", "pack", burn_src_dir.generic_string(), "-o", packed_pre_path.generic_string(),
        "--mode", "precompiled", "--json"});
    ASSERT_EQ(r_pre.exit_code, ExitCode::ok);
    const json j_pre = json::parse(r_pre.stdout_text);
    EXPECT_TRUE(j_pre.at("ok").get<bool>());
    EXPECT_EQ(j_pre.at("data").at("mode").get<std::string>(), std::string("precompiled"));

    const auto r_src = yacut::cli::run_args(std::array<std::string, 8>{
        "effect", "pack", burn_src_dir.generic_string(), "-o", packed_src_path.generic_string(),
        "--mode", "source", "--json"});
    ASSERT_EQ(r_src.exit_code, ExitCode::ok);
    const json j_src = json::parse(r_src.stdout_text);
    EXPECT_TRUE(j_src.at("ok").get<bool>());
    EXPECT_EQ(j_src.at("data").at("mode").get<std::string>(), std::string("source"));
  }

  EffectPackageRegistry registry;
  const auto reg_pre = registry.load_from_path(packed_pre_path);
  const auto reg_src = registry.load_from_path(packed_src_path);
  ASSERT_TRUE(reg_pre.has_value() && reg_src.has_value());
  EXPECT_EQ(reg_pre.value()->manifest.shader_uniform_buffer(""),
            reg_src.value()->manifest.shader_uniform_buffer(""));

  // 4d. `yacut effect check` 拦截 Lua 5.4 脚本语法错误并返回行号诊断
  {
    const std::filesystem::path bad_lua_pkg = tmp.path / "bad_lua_pkg";
    write_text_file(bad_lua_pkg / "package.json", R"JSON({
      "schema_version": 1,
      "id": "com.yacut.test.bad_lua",
      "version": "1.0.0",
      "kind": "filter",
      "entry_shader": { "glsl": "shaders/main.frag" },
      "script": { "engine": "lua54", "entry": "scripts/eval.lua", "function": "eval" }
    })JSON");
    write_text_file(bad_lua_pkg / "shaders/main.frag",
                    "vec4 effect_main(vec2 uv) { return texture(u_input, uv); }\n");
    write_text_file(bad_lua_pkg / "scripts/eval.lua",
                    "function eval(sys, params)\n"
                    "  local x = 1 +\n"
                    "  return {}\n"
                    "end\n");

    const auto bad_lua_res = yacut::cli::run_args(
        std::array<std::string, 4>{"effect", "check", bad_lua_pkg.generic_string(), "--json"});
    EXPECT_EQ(bad_lua_res.exit_code, ExitCode::validation_error);
    const json bad_lua_json = json::parse(bad_lua_res.stdout_text);
    EXPECT_FALSE(bad_lua_json.at("ok").get<bool>());
    const json& lua_diags = bad_lua_json.at("data").at("diagnostics");
    ASSERT_FALSE(lua_diags.empty());
    EXPECT_EQ(lua_diags[0].at("shader").get<std::string>(), std::string("scripts/eval.lua"));
    EXPECT_TRUE(lua_diags[0].at("line").get<int>() >= 2);
  }

  // 4e. Body-Only transition 模式自动推导双路纹理（binding 1 = input_a, binding 2 = input_b）
  {
    InlineEffectSpec tr_spec;
    tr_spec.id = "com.yacut.inline.body_dissolve";
    tr_spec.kind = EffectKind::transition;
    tr_spec.glsl_source =
        "vec4 effect_main(vec2 uv) {\n"
        "  return mix(texture(u_tex_a, uv), texture(u_tex_b, uv), u_progress);\n"
        "}\n";
    const auto tr_pkg = yacut::effect::compile_inline_effect_package(tr_spec);
    ASSERT_TRUE(tr_pkg.has_value());
    const auto& tr_tex = tr_pkg.value().manifest.shader_textures("");
    ASSERT_EQ(tr_tex.size(), std::size_t{2});
    EXPECT_EQ(tr_tex[0].binding, 1U);
    EXPECT_EQ(tr_tex[0].source, TextureSource::input_a);
    EXPECT_EQ(tr_tex[1].binding, 2U);
    EXPECT_EQ(tr_tex[1].source, TextureSource::input_b);
  }

#if defined(YACUT_HAS_APPLE_METAL_TEST)
  MetalRenderer renderer;
  if (renderer.valid()) {
    constexpr std::uint32_t kW = 64U;
    constexpr std::uint32_t kH = 48U;
    const FrameRef tex_a =
        upload_bgra_to_linear_f16(renderer, make_test_gradient_bgra(kW, kH, true), kW, kH);
    const FrameRef tex_b =
        upload_bgra_to_linear_f16(renderer, make_test_gradient_bgra(kW, kH, false), kW, kH);
    ASSERT_TRUE(tex_a.valid() && tex_b.valid());

    const auto px_pre =
        execute_package_on_gpu(renderer, *reg_pre.value(), tex_a, tex_b, kW, kH, 0.5F);
    const auto px_src =
        execute_package_on_gpu(renderer, *reg_src.value(), tex_a, tex_b, kW, kH, 0.5F);
    ASSERT_FALSE(px_pre.empty());
    ASSERT_EQ(px_pre.size(), px_src.size());
    EXPECT_TRUE(mean_normalized_pixel_diff(px_pre, px_src) < 1e-3);
    EXPECT_TRUE(max_normalized_pixel_diff(px_pre, px_src) < 1e-3);
  }
#endif
#endif
}
