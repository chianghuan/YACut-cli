// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "bench_harness.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "yacut/core/color_management.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/cube_lut.hpp"
#include "yacut/effect/effect_evaluator.hpp"
#include "yacut/effect/effect_package.hpp"
#include "yacut/effect/lua_effect_evaluator.hpp"
#include "yacut/hal/renderer.hpp"
#if defined(__APPLE__) && defined(YACUT_HAS_METAL)
#include <TargetConditionals.h>
#include "yacut/platform/apple/metal_renderer.hpp"
#endif
#if defined(YACUT_HAS_VULKAN)
#include "yacut/platform/vulkan/vulkan_renderer.hpp"
#endif

namespace yacut::bench {
namespace {

std::shared_ptr<const core::BakedColorLut3D> make_or_bake_aces_lut(
    bool output_odt, const hal::ColorInfo& io_color) {
  if (core::ocio_backend_available()) {
    core::ColorManagementConfig cfg;
    cfg.enabled = true;
    cfg.lut_edge_size = 65;
    auto backend = core::create_color_management_backend(cfg);
    if (backend) {
      auto lut = output_odt
                     ? backend.value()->bake_output_lut(hal::ColorPrimaries::aces_ap1, io_color)
                     : backend.value()->bake_input_lut(io_color, hal::ColorPrimaries::aces_ap1);
      if (lut && lut->valid()) {
        return lut;
      }
    }
  }
  auto synth = std::make_shared<core::BakedColorLut3D>();
  synth->edge_size = 65U;
  synth->shaper = core::ColorShaperMode::acescct;
  synth->rgba.resize(65U * 65U * 65U * 4U);
  const float inv = 1.0F / 64.0F;
  for (std::uint32_t b = 0; b < 65U; ++b) {
    for (std::uint32_t g = 0; g < 65U; ++g) {
      for (std::uint32_t r = 0; r < 65U; ++r) {
        const std::size_t idx = (static_cast<std::size_t>(b) * 65U + g) * 65U + r;
        synth->rgba[idx * 4U + 0U] = static_cast<float>(r) * inv;
        synth->rgba[idx * 4U + 1U] = static_cast<float>(g) * inv;
        synth->rgba[idx * 4U + 2U] = static_cast<float>(b) * inv;
        synth->rgba[idx * 4U + 3U] = 1.0F;
      }
    }
  }
  synth->compute_hash();
  return synth;
}

template <typename RendererT>
void run_gpu_renderer_suite(BenchContext& ctx, RendererT& renderer, const std::string& prefix) {
  if (!renderer.valid()) {
    return;
  }
  constexpr std::uint32_t W = 1920;
  constexpr std::uint32_t H = 1080;
  const hal::ColorInfo sdr_bt709{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                                 hal::MatrixCoefficients::bt709, hal::ColorRange::limited,
                                 hal::BitDepth::bit8};
  const hal::ColorInfo linear_bt709{
      hal::ColorPrimaries::bt709, hal::TransferFunction::linear,
      hal::MatrixCoefficients::identity, hal::ColorRange::full, hal::BitDepth::float16,
      hal::AlphaMode::premultiplied};

  // 1) NV12 -> RGBA16F + Readback (NV12 & BGRA8) + 65^3 3D LUT IDT/ODT
  {
    std::vector<std::uint8_t> nv12(static_cast<std::size_t>(W) * H * 3U / 2U, 128);
    for (std::size_t i = 0; i < static_cast<std::size_t>(W) * H; ++i) {
      nv12[i] = static_cast<std::uint8_t>(16U + (i % 219U));
    }
    hal::ExternalTexture ext;
    ext.native_handle = nv12.data();
    ext.kind = hal::TextureKind::cpu_buffer;
    ext.format = hal::PixelFormat::nv12;
    ext.width = W;
    ext.height = H;
    ext.color = sdr_bt709;
    auto imported = renderer.context().import_texture(ext);
    if (imported) {
      hal::ColorConvertRequest creq;
      creq.input = imported.value().frame;
      creq.output_width = W;
      creq.output_height = H;
      creq.output_format = hal::PixelFormat::rgba16f;
      creq.output_color = linear_bt709;

      ctx.run(
          prefix + "_cc_1080p_nv12_to_rgba16f", "gpu", 10, 80,
          [&]() {
            auto out = core::sync_wait(renderer.render(creq, core::VideoToken{}));
            if (!out || !renderer.context().wait_cpu(out.value().frame.sync())) {
              std::cerr << prefix << "_cc_1080p_nv12 failed\n";
              std::exit(1);
            }
          },
          1.0, "fps");

      auto converted = core::sync_wait(renderer.render(creq, core::VideoToken{}));
      if (converted && renderer.context().wait_cpu(converted.value().frame.sync())) {
        std::vector<std::uint8_t> y_buf(static_cast<std::size_t>(W) * H);
        std::vector<std::uint8_t> uv_buf(static_cast<std::size_t>(W) * H / 2U);
        hal::ReadbackTarget rb;
        rb.data = y_buf.data();
        rb.stride = W;
        rb.width = W;
        rb.height = H;
        rb.format = hal::PixelFormat::nv12;
        rb.uv_data = uv_buf.data();
        rb.uv_stride = W;
        rb.output_color = sdr_bt709;

        ctx.run(
            prefix + "_readback_1080p_rgba16f_to_nv12", "gpu", 3, 20,
            [&]() {
              if (!renderer.context().readback(converted.value().frame, rb).ok()) {
                std::cerr << prefix << "_readback_nv12 failed\n";
                std::exit(1);
              }
              BenchContext::sink = BenchContext::sink + static_cast<double>(y_buf[0]);
            },
            1.0, "fps");

        std::vector<std::uint8_t> bgra_buf(static_cast<std::size_t>(W) * H * 4U);
        hal::ReadbackTarget rb_bgra;
        rb_bgra.data = bgra_buf.data();
        rb_bgra.stride = static_cast<std::size_t>(W) * 4U;
        rb_bgra.width = W;
        rb_bgra.height = H;
        rb_bgra.format = hal::PixelFormat::bgra8;
        rb_bgra.output_color = hal::ColorInfo{
            hal::ColorPrimaries::bt709, hal::TransferFunction::srgb,
            hal::MatrixCoefficients::identity, hal::ColorRange::full, hal::BitDepth::bit8};

        ctx.run(
            prefix + "_readback_1080p_rgba16f_to_bgra8", "gpu", 3, 20,
            [&]() {
              if (!renderer.context().readback(converted.value().frame, rb_bgra).ok()) {
                std::cerr << prefix << "_readback_bgra8 failed\n";
                std::exit(1);
              }
              BenchContext::sink = BenchContext::sink + static_cast<double>(bgra_buf[0]);
            },
            1.0, "fps");
      }

      // 65^3 ACEScct 3D LUT IDT + ODT Readback
      auto idt_lut = make_or_bake_aces_lut(false, sdr_bt709);
      auto odt_lut = make_or_bake_aces_lut(true, sdr_bt709);
      if (idt_lut && odt_lut) {
        hal::ColorConvertRequest lut_req = creq;
        lut_req.output_color = hal::ColorInfo{
            hal::ColorPrimaries::aces_ap1, hal::TransferFunction::linear,
            hal::MatrixCoefficients::identity, hal::ColorRange::full, hal::BitDepth::float16,
            hal::AlphaMode::premultiplied};
        lut_req.color_lut = idt_lut;

        ctx.run(
            prefix + "_cc_1080p_nv12_with_aces2_65lut", "gpu", 10, 80,
            [&]() {
              auto out = core::sync_wait(renderer.render(lut_req, core::VideoToken{}));
              if (!out || !renderer.context().wait_cpu(out.value().frame.sync())) {
                std::cerr << prefix << "_cc_aces2_lut failed\n";
                std::exit(1);
              }
            },
            1.0, "fps");

        auto aces_frame = core::sync_wait(renderer.render(lut_req, core::VideoToken{}));
        if (aces_frame && renderer.context().wait_cpu(aces_frame.value().frame.sync())) {
          std::vector<std::uint8_t> bgra_buf(static_cast<std::size_t>(W) * H * 4U);
          hal::ReadbackTarget rb_odt;
          rb_odt.data = bgra_buf.data();
          rb_odt.stride = static_cast<std::size_t>(W) * 4U;
          rb_odt.width = W;
          rb_odt.height = H;
          rb_odt.format = hal::PixelFormat::bgra8;
          rb_odt.output_color = sdr_bt709;
          rb_odt.color_lut = odt_lut;

          const int odt_iters = (prefix == "vulkan") ? 10 : 20;
          ctx.run(
              prefix + "_readback_1080p_aces2_odt_lut", "gpu", 2, odt_iters,
              [&]() {
                if (!renderer.context().readback(aces_frame.value().frame, rb_odt).ok()) {
                  std::cerr << prefix << "_readback_aces2_odt failed\n";
                  std::exit(1);
                }
                BenchContext::sink = BenchContext::sink + static_cast<double>(bgra_buf[0]);
              },
              1.0, "fps");
        }
      }
    }
  }

  // 2) YUV420P -> RGBA16F (1080p)
  {
    std::vector<std::uint8_t> yuv(static_cast<std::size_t>(W) * H * 3U / 2U, 128);
    hal::ExternalTexture ext;
    ext.native_handle = yuv.data();
    ext.kind = hal::TextureKind::cpu_buffer;
    ext.format = hal::PixelFormat::yuv420p;
    ext.width = W;
    ext.height = H;
    ext.color = sdr_bt709;
    auto imported = renderer.context().import_texture(ext);
    if (imported) {
      hal::ColorConvertRequest creq;
      creq.input = imported.value().frame;
      creq.output_width = W;
      creq.output_height = H;
      creq.output_format = hal::PixelFormat::rgba16f;
      creq.output_color = linear_bt709;
      ctx.run(
          prefix + "_cc_1080p_yuv420p_to_rgba16f", "gpu", 10, 80,
          [&]() {
            auto out = core::sync_wait(renderer.render(creq, core::VideoToken{}));
            if (!out || !renderer.context().wait_cpu(out.value().frame.sync())) {
              std::cerr << prefix << "_cc_1080p_yuv420p failed\n";
              std::exit(1);
            }
          },
          1.0, "fps");
    }
  }

  // 3) YUVA420P -> RGBA16F (1080p)
  {
    std::vector<std::uint8_t> yuva(static_cast<std::size_t>(W) * H * 5U / 2U, 128);
    hal::ExternalTexture ext;
    ext.native_handle = yuva.data();
    ext.kind = hal::TextureKind::cpu_buffer;
    ext.format = hal::PixelFormat::yuva420p;
    ext.width = W;
    ext.height = H;
    ext.color = hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                               hal::MatrixCoefficients::bt709, hal::ColorRange::limited,
                               hal::BitDepth::bit8, hal::AlphaMode::straight};
    auto imported = renderer.context().import_texture(ext);
    if (imported) {
      hal::ColorConvertRequest creq;
      creq.input = imported.value().frame;
      creq.output_width = W;
      creq.output_height = H;
      creq.output_format = hal::PixelFormat::rgba16f;
      creq.output_color = linear_bt709;
      ctx.run(
          prefix + "_cc_1080p_yuva420p_to_rgba16f", "gpu", 10, 80,
          [&]() {
            auto out = core::sync_wait(renderer.render(creq, core::VideoToken{}));
            if (!out || !renderer.context().wait_cpu(out.value().frame.sync())) {
              std::cerr << prefix << "_cc_1080p_yuva420p failed\n";
              std::exit(1);
            }
          },
          1.0, "fps");
    }
  }

  // 4) Custom Shader Benchmarks (single-pass burn_wipe & 5-pass Multi-Pass glow_burn_wipe, 1080p RGBA16F)
  if (auto* csr = renderer.custom_shader_renderer()) {
    auto build_program_desc = [](const std::string& cache_key, const effect::ShaderArtifact& art,
                                 const effect::UniformBufferLayout& ubo,
                                 const std::vector<effect::EffectTextureSlot>& slots,
                                 hal::PixelFormat fmt) {
      hal::ShaderProgramDesc pdesc;
      pdesc.cache_key = cache_key;
      pdesc.vulkan_spv = art.vulkan_spv;
#if defined(__APPLE__) && defined(YACUT_HAS_METAL)
#if defined(TARGET_OS_SIMULATOR) && TARGET_OS_SIMULATOR
      // iOS 模拟器直接回退 metal_msl。
#elif defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE
      pdesc.metal_lib = art.metal_ios_lib;
#else
      pdesc.metal_lib = art.metal_macos_lib;
#endif
#endif
      pdesc.metal_msl = art.metal_msl;
      pdesc.entry_point = art.entry_point;
      pdesc.ubo_binding = ubo.binding;
      pdesc.ubo_size_bytes = ubo.size_bytes;
      pdesc.texture_bindings.reserve(slots.size());
      for (const auto& slot : slots) {
        pdesc.texture_bindings.push_back(slot.binding);
      }
      pdesc.output_format = fmt;
      return pdesc;
    };

    auto upload_1080p_rgba16f = [&](std::uint8_t b, std::uint8_t g,
                                    std::uint8_t r) -> core::FrameRef {
      std::vector<std::uint8_t> px(static_cast<std::size_t>(W) * H * 4U);
      for (std::size_t i = 0; i < static_cast<std::size_t>(W) * H; ++i) {
        px[i * 4U + 0U] = b;
        px[i * 4U + 1U] = g;
        px[i * 4U + 2U] = r;
        px[i * 4U + 3U] = 255;
      }
      hal::ExternalTexture ext;
      ext.native_handle = px.data();
      ext.kind = hal::TextureKind::cpu_buffer;
      ext.format = hal::PixelFormat::bgra8;
      ext.width = W;
      ext.height = H;
      ext.color = hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::srgb,
                                 hal::MatrixCoefficients::identity, hal::ColorRange::full,
                                 hal::BitDepth::bit8, hal::AlphaMode::straight};
      auto imp = renderer.context().import_texture(ext);
      if (!imp) {
        return {};
      }
      hal::ColorConvertRequest creq;
      creq.input = imp.value().frame;
      creq.output_width = W;
      creq.output_height = H;
      creq.output_format = hal::PixelFormat::rgba16f;
      creq.output_color = linear_bt709;
      auto conv = core::sync_wait(renderer.render(creq, core::VideoToken{}));
      if (!conv || !renderer.context().wait_cpu(conv.value().frame.sync())) {
        return {};
      }
      return conv.value().frame;
    };

    const core::FrameRef tex_a = upload_1080p_rgba16f(40, 60, 210);
    const core::FrameRef tex_b = upload_1080p_rgba16f(210, 100, 35);

    constexpr std::uint32_t kNoiseEdge = 256;
    std::vector<std::uint8_t> noise_rgba(
        static_cast<std::size_t>(kNoiseEdge) * kNoiseEdge * 4U, 255U);
    for (std::uint32_t y = 0; y < kNoiseEdge; ++y) {
      for (std::uint32_t x = 0; x < kNoiseEdge; ++x) {
        const auto v = static_cast<std::uint8_t>((x * 131U + y * 197U) & 0xFFU);
        const std::size_t off = (static_cast<std::size_t>(y) * kNoiseEdge + x) * 4U;
        noise_rgba[off + 0U] = v;
        noise_rgba[off + 1U] = v;
        noise_rgba[off + 2U] = v;
        noise_rgba[off + 3U] = 255U;
      }
    }
    hal::StaticTextureDesc noise_desc;
    noise_desc.rgba8_pixels = noise_rgba;
    noise_desc.width = kNoiseEdge;
    noise_desc.height = kNoiseEdge;
    noise_desc.color_mode = hal::StaticTextureColorMode::data;
    auto tex_noise = csr->upload_static_texture(noise_desc);

    effect::EffectPackageRegistry registry;
    const std::filesystem::path packages_dir =
        std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / "packages";

    // 4a) Single-pass burn_wipe.yafx (1080p RGBA16F)
    if (tex_a.valid() && tex_b.valid() && tex_noise) {
      auto pkg_res = registry.load_from_path(packages_dir / "burn_wipe.yafx");
      if (pkg_res) {
        const effect::EffectPackage& pkg = *pkg_res.value();
        const hal::ShaderProgramDesc pdesc = build_program_desc(
            pkg.sha256 + ":bench_entry", pkg.entry_shader, pkg.manifest.shader_uniform_buffer(""),
            pkg.manifest.shader_textures(""), hal::PixelFormat::rgba16f);
        auto prog = csr->load_program(pdesc);
        if (prog) {
          effect::DirectUniformEvaluator evaluator;
          effect::SystemUniforms sys;
          sys.progress = 0.5F;
          sys.duration_sec = 1.0F;
          sys.width = static_cast<float>(W);
          sys.height = static_cast<float>(H);
          auto eval_plan = evaluator.evaluate(pkg, sys, {}, /*working_color_is_linear=*/true);

          if (eval_plan && !eval_plan.value().passes.empty()) {
            const auto& pass = eval_plan.value().passes[0];
            std::array<hal::ShaderTextureBinding, 3> bindings{{
                {1U, tex_a, hal::SamplerFilter::linear, hal::SamplerAddress::clamp_to_edge},
                {2U, tex_b, hal::SamplerFilter::linear, hal::SamplerAddress::clamp_to_edge},
                {3U, tex_noise.value(), hal::SamplerFilter::linear, hal::SamplerAddress::repeat},
            }};
            hal::CustomShaderRequest sreq;
            sreq.program = prog.value();
            sreq.textures = bindings;
            sreq.uniform_bytes = pass.uniform_bytes;
            sreq.output = hal::TextureDescriptor{hal::TextureKind::native_texture,
                                                 hal::PixelFormat::rgba16f, W, H};
            sreq.output_color = linear_bt709;

            ctx.run(
                prefix + "_custom_shader_burn_wipe_1080p", "gpu", 10, 80,
                [&]() {
                  auto out = core::sync_wait(csr->render(sreq, core::VideoToken{}));
                  if (!out || !renderer.context().wait_cpu(out.value().frame.sync())) {
                    std::cerr << prefix << "_custom_shader_burn_wipe_1080p failed\n";
                    std::exit(1);
                  }
                },
                1.0, "fps");
          }
          csr->unload_program(prog.value());
        }
      }
    }

    // 4b) Multi-Pass glow_burn_wipe.yafx (5 passes, 1080p RGBA16F)
    if (tex_a.valid() && tex_b.valid() && tex_noise) {
      auto mp_pkg_res = registry.load_from_path(packages_dir / "glow_burn_wipe.yafx");
      if (mp_pkg_res) {
        const effect::EffectPackage& mp_pkg = *mp_pkg_res.value();
        std::unordered_map<std::string, hal::ShaderProgramHandle> mp_progs;
        bool all_loaded = !mp_pkg.shaders.empty();
        for (const auto& [shader_name, art] : mp_pkg.shaders) {
          const hal::ShaderProgramDesc pdesc = build_program_desc(
              mp_pkg.sha256 + ":bench:" + shader_name, art,
              mp_pkg.manifest.shader_uniform_buffer(shader_name),
              mp_pkg.manifest.shader_textures(shader_name), hal::PixelFormat::rgba16f);
          auto loaded = csr->load_program(pdesc);
          if (!loaded || loaded.value() == hal::kInvalidShaderProgram) {
            all_loaded = false;
            break;
          }
          mp_progs.emplace(shader_name, loaded.value());
        }

        if (all_loaded) {
          effect::LuaEffectParamEvaluator lua_eval;
          effect::SystemUniforms sys{
              .progress = 0.5F,
              .duration_sec = 1.2F,
              .width = static_cast<float>(W),
              .height = static_cast<float>(H),
          };
          const effect::EvaluatedArgs mp_args{
              {"intensity", 1.2},
              {"glow", 1.2},
              {"blur_passes", std::int64_t{2}},
          };
          auto mp_plan = lua_eval.evaluate(mp_pkg, sys, mp_args, /*working_color_is_linear=*/true);

          if (mp_plan && mp_plan.value().passes.size() == 5U) {
            const auto& passes = mp_plan.value().passes;
            ctx.run(
                prefix + "_custom_shader_multipass_glow_1080p", "gpu", 10, 80,
                [&]() {
                  std::unordered_map<std::string, core::FrameRef> rts;
                  core::FrameRef last_out;
                  for (const effect::PassDispatch& pass : passes) {
                    const bool is_final = pass.output.empty() || pass.output == "final";
                    const float scale = is_final ? 1.0F : pass.scale;
                    const std::uint32_t pw = effect::scale_pass_dimension(W, scale);
                    const std::uint32_t ph = effect::scale_pass_dimension(H, scale);

                    std::vector<hal::ShaderTextureBinding> bindings;
                    bindings.reserve(pass.textures.size());
                    for (const auto& tb : pass.textures) {
                      core::FrameRef tex;
                      switch (tb.source) {
                        case effect::TextureSource::input_a:
                          tex = tex_a;
                          break;
                        case effect::TextureSource::input_b:
                          tex = tex_b;
                          break;
                        case effect::TextureSource::package_asset:
                          tex = tex_noise.value();
                          break;
                        case effect::TextureSource::prev_pass:
                          tex = rts.at(tb.resource_ref);
                          break;
                        case effect::TextureSource::builtin: {
                          hal::BuiltinTextureKind kind = hal::BuiltinTextureKind::black;
                          if (tb.resource_ref == "builtin:white" || tb.resource_ref == "white") {
                            kind = hal::BuiltinTextureKind::white;
                          } else if (tb.resource_ref == "builtin:transparent" ||
                                     tb.resource_ref == "transparent") {
                            kind = hal::BuiltinTextureKind::transparent;
                          }
                          auto bi = csr->builtin_texture(kind);
                          if (!bi || !bi.value().valid()) {
                            std::cerr << prefix << "_custom_shader_multipass_glow_1080p builtin failed\n";
                            std::exit(1);
                          }
                          tex = std::move(bi.value());
                          break;
                        }
                      }
                      bindings.push_back(hal::ShaderTextureBinding{
                          .binding = tb.binding,
                          .texture = std::move(tex),
                          .filter = (tb.filter == effect::SamplerFilter::nearest)
                                        ? hal::SamplerFilter::nearest
                                        : hal::SamplerFilter::linear,
                          .address = (tb.address == effect::SamplerAddress::repeat)
                                         ? hal::SamplerAddress::repeat
                                         : hal::SamplerAddress::clamp_to_edge,
                      });
                    }

                    hal::CustomShaderRequest sreq;
                    sreq.program = mp_progs.at(pass.shader_name);
                    sreq.textures = bindings;
                    sreq.uniform_bytes = pass.uniform_bytes;
                    sreq.output = hal::TextureDescriptor{hal::TextureKind::native_texture,
                                                         hal::PixelFormat::rgba16f, pw, ph};
                    sreq.output_color = linear_bt709;

                    auto out = core::sync_wait(csr->render(sreq, core::VideoToken{}));
                    if (!out || !out.value().frame.valid()) {
                      std::cerr << prefix << "_custom_shader_multipass_glow_1080p failed\n";
                      std::exit(1);
                    }
                    last_out = std::move(out.value().frame);
                    if (!is_final) {
                      rts.insert_or_assign(pass.output, last_out);
                    }
                  }
                  if (!last_out.valid() || !renderer.context().wait_cpu(last_out.sync())) {
                    std::cerr << prefix << "_custom_shader_multipass_glow_1080p wait failed\n";
                    std::exit(1);
                  }
                },
                1.0, "fps");
          }
        }
        for (const auto& [_, handle] : mp_progs) {
          csr->unload_program(handle);
        }
      }
    }
  }
}

}  // namespace

void run_gpu_benchmarks(BenchContext& ctx) {
  if (ctx.options().cpu_only) {
    return;
  }
#if defined(YACUT_HAS_VULKAN)
  {
    platform::vulkan::VulkanRenderer renderer;
    run_gpu_renderer_suite(ctx, renderer, "vulkan");
  }
#endif
#if defined(__APPLE__) && defined(YACUT_HAS_METAL)
  {
    platform::apple::MetalRenderer renderer;
    run_gpu_renderer_suite(ctx, renderer, "metal");
  }
#endif
}

}  // namespace yacut::bench
