// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "bench_harness.hpp"

#include <cstdlib>
#include <iostream>
#include <memory>

#include "yacut/core/color_management.hpp"
#include "yacut/core/color_math.hpp"
#include "yacut/editor/media_probe.hpp"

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
