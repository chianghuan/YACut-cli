// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "bench_harness.hpp"

#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "yacut/core/color_management.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/cube_lut.hpp"
#include "yacut/hal/renderer.hpp"
#if defined(__APPLE__) && defined(YACUT_HAS_METAL)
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
