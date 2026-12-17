// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// 端到端抽帧（Grabber）与离线导出（单轨 MP4 / 多轨叠加 MP4 / 透明 Alpha 视频）基准。

#include "bench_harness.hpp"

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "yacut/editor/exporter.hpp"
#include "yacut/editor/grabber.hpp"

namespace yacut::bench {

void run_e2e_benchmarks(BenchContext& ctx) {
  const bool cpu_only = ctx.options().cpu_only;
  const std::string suffix = cpu_only ? "_cpu" : "_gpu";

  const auto single_draft = data_path("drafts/10-preview-video-embedded-audio-720p.json");
  const auto overlay_draft = data_path("drafts/12-preview-image-overlay-720p.json");

  // E1. 端到端 YACutGrabber 30 帧抽帧（720p H.264 草稿）
  if (ctx.matches("e2e_grab_30frames_720p" + suffix) && !ctx.options().list_only) {
    const std::string draft_json = read_text_file(single_draft);
    auto opener = std::make_shared<FileAssetOpener>();
    editor::EditorConfig cfg;
    cfg.resource_root = single_draft.parent_path().string();
    cfg.asset_opener = opener;
    cfg.prefer_gpu = !cpu_only;
    auto ed = editor::YACutEditor::create(cfg);
    if (ed) {
      register_desktop_backends(*ed.value(), cpu_only);
      if (ed.value()->load(draft_json).ok() && ed.value()->attach_grabber({}).ok()) {
        std::vector<std::chrono::nanoseconds> pts;
        for (int i = 0; i < 30; ++i) {
          pts.push_back(std::chrono::milliseconds(i * 100));
        }
        ctx.run(
            "e2e_grab_30frames_720p" + suffix, "grab", 1, 5,
            [&]() {
              for (const auto t : pts) {
                auto f = ed.value()->grabber().grab(t);
                if (!f) {
                  std::cerr << "e2e_grab_30frames_720p failed\n";
                  std::exit(1);
                }
                BenchContext::sink = BenchContext::sink + static_cast<double>(f.value().width);
              }
            },
            30.0, "fps");
      }
    }
  } else if (ctx.options().list_only) {
    ctx.run("e2e_grab_30frames_720p" + suffix, "grab", 0, 1, []() {});
  }

  // E2. 端到端离线导出（720p 单轨 H.264 + AAC MP4，3 秒 / 90 帧）
  {
    const std::string draft_json = read_text_file(single_draft);
    const std::string resource_root = single_draft.parent_path().string();
    const auto out_mp4 = (ctx.temp_dir() / "bench_export_single.mp4").string();

    ctx.run(
        "e2e_export_720p_3s_mp4" + suffix, "export", 1, 3,
        [&]() {
          auto opener = std::make_shared<FileAssetOpener>();
          editor::EditorConfig cfg;
          cfg.resource_root = resource_root;
          cfg.asset_opener = opener;
          cfg.prefer_gpu = !cpu_only;
          auto ed = editor::YACutEditor::create(cfg);
          if (!ed) {
            std::cerr << "export editor create failed\n";
            std::exit(1);
          }
          register_desktop_backends(*ed.value(), cpu_only);
          if (!ed.value()->load(draft_json).ok()) {
            std::cerr << "export editor load failed\n";
            std::exit(1);
          }
          editor::ExportConfig ecfg;
          ecfg.output_path = out_mp4;
          ecfg.video.width = 1280;
          ecfg.video.height = 720;
          ecfg.video.fps = core::RationalFps{30, 1};
          ecfg.export_in = std::chrono::nanoseconds{0};
          ecfg.export_out = std::chrono::seconds{3};
          if (!ed.value()->attach_exporter(ecfg).ok() || !ed.value()->exporter().start().ok() ||
              !ed.value()->exporter().wait().ok()) {
            std::cerr << "e2e_export_720p_3s_mp4 failed\n";
            std::exit(1);
          }
        },
        90.0, "fps");
  }

  // E3. 端到端多轨合成导出（3 层视频+双贴图叠加，1.5s–4.5s / 90 帧 MP4）
  {
    const std::string draft_json = read_text_file(overlay_draft);
    const std::string resource_root = overlay_draft.parent_path().string();
    const auto out_mp4 = (ctx.temp_dir() / "bench_export_multilayer.mp4").string();

    ctx.run(
        "e2e_export_multilayer_720p_3s_mp4" + suffix, "export", 1, 3,
        [&]() {
          auto opener = std::make_shared<FileAssetOpener>();
          editor::EditorConfig cfg;
          cfg.resource_root = resource_root;
          cfg.asset_opener = opener;
          cfg.prefer_gpu = !cpu_only;
          auto ed = editor::YACutEditor::create(cfg);
          if (!ed) {
            std::cerr << "multilayer export editor create failed\n";
            std::exit(1);
          }
          register_desktop_backends(*ed.value(), cpu_only);
          if (!ed.value()->load(draft_json).ok()) {
            std::cerr << "multilayer export editor load failed\n";
            std::exit(1);
          }
          editor::ExportConfig ecfg;
          ecfg.output_path = out_mp4;
          ecfg.video.width = 1280;
          ecfg.video.height = 720;
          ecfg.video.fps = core::RationalFps{30, 1};
          ecfg.export_in = std::chrono::milliseconds{1500};
          ecfg.export_out = std::chrono::milliseconds{4500};
          if (!ed.value()->attach_exporter(ecfg).ok() || !ed.value()->exporter().start().ok() ||
              !ed.value()->exporter().wait().ok()) {
            std::cerr << "e2e_export_multilayer_720p_3s_mp4 failed\n";
            std::exit(1);
          }
        },
        90.0, "fps");
  }

  // E4. 透明 Alpha 视频导出（720p 1 秒 / 30 帧：Apple ProRes 4444 .mov / 其余平台 VP9 Alpha .webm）
  {
    const std::string resource_root = data_path("media-720p").string();
    const std::string alpha_draft = R"json({
      "version": 1,
      "canvas": {"width": 1280, "height": 720},
      "assets": [{"id": "badge", "path": "badge-overlay.png"}],
      "tracks": [
        {
          "id": "v-alpha",
          "kind": "video",
          "clips": [
            {
              "id": "c-alpha",
              "type": "image",
              "asset": "badge",
              "layer": 0,
              "timeline": {"start": 0, "end": 1000},
              "attachments": [
                {"type": "transform", "scale": {"x": 0.6, "y": 0.6}, "translate": {"x": 0.2, "y": 0.2}}
              ]
            }
          ]
        }
      ]
    })json";

#if defined(__APPLE__)
    const auto out_alpha = (ctx.temp_dir() / "bench_export_alpha.mov").string();
#else
    const auto out_alpha = (ctx.temp_dir() / "bench_export_alpha.webm").string();
#endif

    ctx.run(
        "e2e_export_alpha_720p_1s" + suffix, "export", 1, 3,
        [&]() {
          auto opener = std::make_shared<FileAssetOpener>();
          editor::EditorConfig cfg;
          cfg.resource_root = resource_root;
          cfg.asset_opener = opener;
          cfg.prefer_gpu = !cpu_only;
          auto ed = editor::YACutEditor::create(cfg);
          if (!ed) {
            std::cerr << "alpha export editor create failed\n";
            std::exit(1);
          }
          register_desktop_backends(*ed.value(), cpu_only);
          if (!ed.value()->load(alpha_draft).ok()) {
            std::cerr << "alpha export editor load failed\n";
            std::exit(1);
          }
          editor::ExportConfig ecfg;
          ecfg.output_path = out_alpha;
          ecfg.video.width = 1280;
          ecfg.video.height = 720;
          ecfg.video.fps = core::RationalFps{30, 1};
          ecfg.video.preserve_alpha = true;
          ecfg.audio.enabled = false;
#if defined(__APPLE__)
          ecfg.container.format = "mov";
          ecfg.video.codec = hal::VideoCodec::prores;
          ecfg.video.profile = hal::VideoProfile::prores_4444;
#else
          ecfg.container.format = "webm";
          ecfg.video.codec = hal::VideoCodec::vp9;
#endif
          ecfg.export_in = std::chrono::nanoseconds{0};
          ecfg.export_out = std::chrono::seconds{1};
          if (!ed.value()->attach_exporter(ecfg).ok() || !ed.value()->exporter().start().ok() ||
              !ed.value()->exporter().wait().ok()) {
            std::cerr << "e2e_export_alpha_720p_1s failed\n";
            std::exit(1);
          }
        },
        30.0, "fps");
  }
}

}  // namespace yacut::bench
