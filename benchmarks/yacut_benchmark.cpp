// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// YACut 性能回归基准测试套件（A/B 对比 + 新特性吞吐量基线）。

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <numeric>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/core/color_math.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/exporter.hpp"
#include "yacut/editor/grabber.hpp"
#include "yacut/editor/media_probe.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/platform/common/cpu_renderer.hpp"
#if defined(_WIN32)
#include "yacut/platform/windows/windows_backends.hpp"
#endif
#if defined(YACUT_HAS_VULKAN)
#include "yacut/platform/vulkan/vulkan_renderer.hpp"
#endif
#if defined(YACUT_BENCH_NEW_FEATURES)
#include "yacut/core/color_management.hpp"
#include "yacut/editor/lottie_decoder.hpp"
#endif

namespace {

using Clock = std::chrono::steady_clock;

struct BenchResult {
  std::string name;
  int iterations = 0;
  double median_ms = 0.0;
  double mean_ms = 0.0;
  double p95_ms = 0.0;
  double min_ms = 0.0;
  double unit_scale = 1.0;
  std::string unit_label;
};

template <typename Fn>
BenchResult run_bench(std::string name, int warmup, int iterations, Fn&& fn,
                      double unit_scale = 1.0, std::string unit_label = "ops/s") {
  for (int i = 0; i < warmup; ++i) {
    fn();
  }
  std::vector<double> samples;
  samples.reserve(static_cast<std::size_t>(iterations));
  for (int i = 0; i < iterations; ++i) {
    const auto t0 = Clock::now();
    fn();
    const auto t1 = Clock::now();
    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    samples.push_back(ms);
  }
  std::sort(samples.begin(), samples.end());
  const double sum = std::accumulate(samples.begin(), samples.end(), 0.0);
  const std::size_t n = samples.size();
  const double median = (n % 2 == 1) ? samples[n / 2] : 0.5 * (samples[n / 2 - 1] + samples[n / 2]);
  const std::size_t p95_idx = std::min(n - 1, static_cast<std::size_t>(std::ceil(n * 0.95) - 1));
  return BenchResult{std::move(name), iterations, median, sum / static_cast<double>(n),
                     samples[p95_idx], samples.front(), unit_scale, std::move(unit_label)};
}

std::filesystem::path data_path(const char* relative) {
  return std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / relative;
}

std::string read_text(const std::filesystem::path& p) {
  std::ifstream in(p, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

class FileAssetOpener final : public yacut::draft::AssetOpener {
 public:
  yacut::core::Expected<yacut::core::SourceId> open(std::string_view /*asset_id*/,
                                                    std::string_view resolved_path) override {
    if (!std::filesystem::exists(std::filesystem::path(resolved_path))) {
      return yacut::core::ErrorCode::container_open_failed;
    }
    return next_id_++;
  }

 private:
  yacut::core::SourceId next_id_ = 1;
};

struct TempDir {
  std::filesystem::path path;
  explicit TempDir(const char* tag) {
    path = std::filesystem::temp_directory_path() /
           (std::string("yacut_bench_") + tag + "_" +
            std::to_string(Clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

void register_desktop_backends(yacut::editor::YACutEditor& editor) {
#if defined(_WIN32)
  static_cast<void>(yacut::platform::windows::register_windows_backends(editor.backends()));
#else
  (void)editor;
#endif
}

volatile double g_sink = 0.0;

#if defined(YACUT_BENCH_NEW_FEATURES)
std::string make_bench_lottie_json(int w, int h) {
  std::ostringstream os;
  os << R"({"v":"5.7.4","fr":30,"ip":0,"op":60,"w":)" << w << R"(,"h":)" << h
     << R"(,"nm":"BenchAnim","ddd":0,"assets":[],"layers":[)"
     << R"({"ddd":0,"ind":1,"ty":4,"nm":"MovingRect","sr":1,"ks":{)"
     << R"("o":{"a":0,"k":85},)"
     << R"("r":{"a":1,"k":[{"t":0,"s":[0],"e":[360]},{"t":60}]},)"
     << R"("p":{"a":1,"k":[{"t":0,"s":[120,180,0],"e":[520,180,0]},{"t":60}]},)"
     << R"("a":{"a":0,"k":[0,0,0]},"s":{"a":0,"k":[100,100,100]}},)"
     << R"("shapes":[{"ty":"gr","it":[)"
     << R"({"ty":"rc","d":1,"s":{"a":0,"k":[180,120]},"p":{"a":0,"k":[0,0]},"r":{"a":0,"k":18}},)"
     << R"({"ty":"fl","c":{"a":0,"k":[0.15,0.72,0.95,1]},"o":{"a":0,"k":100}},)"
     << R"({"ty":"tr","p":{"a":0,"k":[0,0]},"a":{"a":0,"k":[0,0]},"s":{"a":0,"k":[100,100]},"r":{"a":0,"k":0},"o":{"a":0,"k":100}})"
     << R"(]}],"ip":0,"op":60,"st":0},)"
     << R"({"ddd":0,"ind":2,"ty":4,"nm":"Circle","sr":1,"ks":{)"
     << R"("o":{"a":0,"k":90},"r":{"a":0,"k":0},)"
     << R"("p":{"a":1,"k":[{"t":0,"s":[500,120,0],"e":[140,260,0]},{"t":60}]},)"
     << R"("a":{"a":0,"k":[0,0,0]},"s":{"a":0,"k":[100,100,100]}},)"
     << R"("shapes":[{"ty":"gr","it":[)"
     << R"({"ty":"el","d":1,"s":{"a":0,"k":[120,120]},"p":{"a":0,"k":[0,0]}},)"
     << R"({"ty":"fl","c":{"a":0,"k":[0.98,0.35,0.25,1]},"o":{"a":0,"k":100}},)"
     << R"({"ty":"tr","p":{"a":0,"k":[0,0]},"a":{"a":0,"k":[0,0]},"s":{"a":0,"k":[100,100]},"r":{"a":0,"k":0},"o":{"a":0,"k":100}})"
     << R"(]}],"ip":0,"op":60,"st":0}]})";
  return os.str();
}
#endif

}  // namespace

int main(int argc, char** argv) {
  bool csv_mode = false;
  bool run_new_features = false;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--csv") {
      csv_mode = true;
    } else if (arg == "--new-features") {
      run_new_features = true;
    }
  }

  std::vector<BenchResult> results;
  TempDir tmp("run");

  // ---------------------------------------------------------------------------
  // B1. probe_media: MP4 与 PNG（验证新增 Lottie 探测零回归）
  // ---------------------------------------------------------------------------
  {
    const auto mp4_path = data_path("media-720p/BigBuckBunny-720p-av.mp4").string();
    const auto png_path = data_path("media-720p/badge-overlay.png").string();
    results.push_back(run_bench(
        "probe_media_mp4", 3, 25,
        [&]() {
          auto p = yacut::editor::probe_media(mp4_path);
          if (!p) {
            std::cerr << "probe_media_mp4 failed\n";
            std::exit(1);
          }
          g_sink = g_sink + static_cast<double>(p.value().duration.count());
        },
        1.0, "probes/s"));
    results.push_back(run_bench(
        "probe_media_png", 3, 30,
        [&]() {
          auto p = yacut::editor::probe_media(png_path);
          if (!p) {
            std::cerr << "probe_media_png failed\n";
            std::exit(1);
          }
          g_sink = g_sink + static_cast<double>(p.value().video ? p.value().video->width : 0U);
        },
        1.0, "probes/s"));
  }

  // ---------------------------------------------------------------------------
  // B2. YACutEditor::create + load 冷启动（验证 OCIO 延迟加载零回归）
  // ---------------------------------------------------------------------------
  {
    const auto draft_path = data_path("drafts/10-preview-video-embedded-audio-720p.json");
    const std::string draft_json = read_text(draft_path);
    const std::string resource_root = draft_path.parent_path().string();
    results.push_back(run_bench(
        "editor_create_and_load_sdr", 5, 50,
        [&]() {
          auto opener = std::make_shared<FileAssetOpener>();
          yacut::editor::EditorConfig cfg;
          cfg.resource_root = resource_root;
          cfg.asset_opener = opener;
          auto ed = yacut::editor::YACutEditor::create(cfg);
          if (!ed || !ed.value()->load(draft_json).ok()) {
            std::cerr << "editor_create_and_load_sdr failed\n";
            std::exit(1);
          }
          g_sink = g_sink + static_cast<double>(ed.value()->duration().count());
        },
        1.0, "loads/s"));
  }

  // ---------------------------------------------------------------------------
  // B3. color_math 微基准（gamut_matrix）
  // ---------------------------------------------------------------------------
  {
    results.push_back(run_bench(
        "color_math_gamut_matrix_100k", 2, 15,
        [&]() {
          double acc = 0.0;
          for (int i = 0; i < 100000; ++i) {
            const auto m = yacut::core::color_math::gamut_matrix(
                yacut::hal::ColorPrimaries::bt2020, yacut::hal::ColorPrimaries::bt709);
            acc += static_cast<double>(m.m[0][0] + m.m[1][1] + m.m[2][2]);
          }
          g_sink = acc;
        },
        100000.0, "mats/s"));
  }

  // ---------------------------------------------------------------------------
  // B4–B6. Vulkan GPU 1080p 色转（NV12 / YUV420P / YUVA420P）与 RGBA16F 回读（NV12 / BGRA8）
  // ---------------------------------------------------------------------------
#if defined(YACUT_HAS_VULKAN)
  {
    yacut::platform::vulkan::VulkanRenderer renderer;
    if (renderer.valid()) {
      constexpr std::uint32_t W = 1920;
      constexpr std::uint32_t H = 1080;
      const yacut::hal::ColorInfo linear_bt709{
          yacut::hal::ColorPrimaries::bt709, yacut::hal::TransferFunction::linear,
          yacut::hal::MatrixCoefficients::identity, yacut::hal::ColorRange::full,
          yacut::hal::BitDepth::float16, yacut::hal::AlphaMode::premultiplied};

      // 4a. NV12 -> RGBA16F
      {
        std::vector<std::uint8_t> nv12(static_cast<std::size_t>(W) * H * 3U / 2U, 128);
        for (std::size_t i = 0; i < static_cast<std::size_t>(W) * H; ++i) {
          nv12[i] = static_cast<std::uint8_t>(16U + (i % 219U));
        }
        yacut::hal::ExternalTexture ext;
        ext.native_handle = nv12.data();
        ext.kind = yacut::hal::TextureKind::cpu_buffer;
        ext.format = yacut::hal::PixelFormat::nv12;
        ext.width = W;
        ext.height = H;
        ext.color = yacut::hal::ColorInfo{
            yacut::hal::ColorPrimaries::bt709, yacut::hal::TransferFunction::sdr,
            yacut::hal::MatrixCoefficients::bt709, yacut::hal::ColorRange::limited,
            yacut::hal::BitDepth::bit8};
        auto imported = renderer.context().import_texture(ext);
        if (imported) {
          yacut::hal::ColorConvertRequest creq;
          creq.input = imported.value().frame;
          creq.output_width = W;
          creq.output_height = H;
          creq.output_format = yacut::hal::PixelFormat::rgba16f;
          creq.output_color = linear_bt709;

          results.push_back(run_bench(
              "vulkan_cc_1080p_nv12_to_rgba16f", 10, 80,
              [&]() {
                auto out = yacut::core::sync_wait(
                    renderer.render(creq, yacut::core::VideoToken{}));
                if (!out || !renderer.context().wait_cpu(out.value().frame.sync())) {
                  std::cerr << "vulkan_cc_1080p_nv12 failed\n";
                  std::exit(1);
                }
              },
              1.0, "fps"));

          // 5a. RGBA16F -> NV12 Readback (1080p)
          auto converted =
              yacut::core::sync_wait(renderer.render(creq, yacut::core::VideoToken{}));
          if (converted && renderer.context().wait_cpu(converted.value().frame.sync())) {
            std::vector<std::uint8_t> y_buf(static_cast<std::size_t>(W) * H);
            std::vector<std::uint8_t> uv_buf(static_cast<std::size_t>(W) * H / 2U);
            yacut::hal::ReadbackTarget rb;
            rb.data = y_buf.data();
            rb.stride = W;
            rb.width = W;
            rb.height = H;
            rb.format = yacut::hal::PixelFormat::nv12;
            rb.uv_data = uv_buf.data();
            rb.uv_stride = W;
            rb.output_color = yacut::hal::ColorInfo{
                yacut::hal::ColorPrimaries::bt709, yacut::hal::TransferFunction::sdr,
                yacut::hal::MatrixCoefficients::bt709, yacut::hal::ColorRange::limited,
                yacut::hal::BitDepth::bit8};

            results.push_back(run_bench(
                "vulkan_readback_1080p_rgba16f_to_nv12", 3, 20,
                [&]() {
                  if (!renderer.context().readback(converted.value().frame, rb).ok()) {
                    std::cerr << "vulkan_readback_nv12 failed\n";
                    std::exit(1);
                  }
                  g_sink = g_sink + static_cast<double>(y_buf[0]);
                },
                1.0, "fps"));

            // 5b. RGBA16F -> BGRA8 Readback (1080p)
            std::vector<std::uint8_t> bgra_buf(static_cast<std::size_t>(W) * H * 4U);
            yacut::hal::ReadbackTarget rb_bgra;
            rb_bgra.data = bgra_buf.data();
            rb_bgra.stride = static_cast<std::size_t>(W) * 4U;
            rb_bgra.width = W;
            rb_bgra.height = H;
            rb_bgra.format = yacut::hal::PixelFormat::bgra8;
            rb_bgra.output_color = yacut::hal::ColorInfo{
                yacut::hal::ColorPrimaries::bt709, yacut::hal::TransferFunction::srgb,
                yacut::hal::MatrixCoefficients::identity, yacut::hal::ColorRange::full,
                yacut::hal::BitDepth::bit8};

            results.push_back(run_bench(
                "vulkan_readback_1080p_rgba16f_to_bgra8", 3, 20,
                [&]() {
                  if (!renderer.context().readback(converted.value().frame, rb_bgra).ok()) {
                    std::cerr << "vulkan_readback_bgra8 failed\n";
                    std::exit(1);
                  }
                  g_sink = g_sink + static_cast<double>(bgra_buf[0]);
                },
                1.0, "fps"));
          }
        }
      }

      // 4b. YUV420P -> RGBA16F (1080p)
      {
        std::vector<std::uint8_t> yuv(static_cast<std::size_t>(W) * H * 3U / 2U, 128);
        yacut::hal::ExternalTexture ext;
        ext.native_handle = yuv.data();
        ext.kind = yacut::hal::TextureKind::cpu_buffer;
        ext.format = yacut::hal::PixelFormat::yuv420p;
        ext.width = W;
        ext.height = H;
        ext.color = yacut::hal::ColorInfo{
            yacut::hal::ColorPrimaries::bt709, yacut::hal::TransferFunction::sdr,
            yacut::hal::MatrixCoefficients::bt709, yacut::hal::ColorRange::limited,
            yacut::hal::BitDepth::bit8};
        auto imported = renderer.context().import_texture(ext);
        if (imported) {
          yacut::hal::ColorConvertRequest creq;
          creq.input = imported.value().frame;
          creq.output_width = W;
          creq.output_height = H;
          creq.output_format = yacut::hal::PixelFormat::rgba16f;
          creq.output_color = linear_bt709;
          results.push_back(run_bench(
              "vulkan_cc_1080p_yuv420p_to_rgba16f", 10, 80,
              [&]() {
                auto out = yacut::core::sync_wait(
                    renderer.render(creq, yacut::core::VideoToken{}));
                if (!out || !renderer.context().wait_cpu(out.value().frame.sync())) {
                  std::cerr << "vulkan_cc_1080p_yuv420p failed\n";
                  std::exit(1);
                }
              },
              1.0, "fps"));
        }
      }

      // 4c. YUVA420P -> RGBA16F (1080p)
      {
        std::vector<std::uint8_t> yuva(static_cast<std::size_t>(W) * H * 5U / 2U, 128);
        yacut::hal::ExternalTexture ext;
        ext.native_handle = yuva.data();
        ext.kind = yacut::hal::TextureKind::cpu_buffer;
        ext.format = yacut::hal::PixelFormat::yuva420p;
        ext.width = W;
        ext.height = H;
        ext.color = yacut::hal::ColorInfo{
            yacut::hal::ColorPrimaries::bt709, yacut::hal::TransferFunction::sdr,
            yacut::hal::MatrixCoefficients::bt709, yacut::hal::ColorRange::limited,
            yacut::hal::BitDepth::bit8, yacut::hal::AlphaMode::straight};
        auto imported = renderer.context().import_texture(ext);
        if (imported) {
          yacut::hal::ColorConvertRequest creq;
          creq.input = imported.value().frame;
          creq.output_width = W;
          creq.output_height = H;
          creq.output_format = yacut::hal::PixelFormat::rgba16f;
          creq.output_color = linear_bt709;
          results.push_back(run_bench(
              "vulkan_cc_1080p_yuva420p_to_rgba16f", 10, 80,
              [&]() {
                auto out = yacut::core::sync_wait(
                    renderer.render(creq, yacut::core::VideoToken{}));
                if (!out || !renderer.context().wait_cpu(out.value().frame.sync())) {
                  std::cerr << "vulkan_cc_1080p_yuva420p failed\n";
                  std::exit(1);
                }
              },
              1.0, "fps"));
        }
      }
    }
  }
#endif

  // ---------------------------------------------------------------------------
  // B7. 端到端 YACutGrabber 30 帧抽帧（720p H.264 草稿，Vulkan GPU）
  // ---------------------------------------------------------------------------
  {
    const auto draft_path = data_path("drafts/10-preview-video-embedded-audio-720p.json");
    const std::string draft_json = read_text(draft_path);
    const std::string resource_root = draft_path.parent_path().string();

    auto opener = std::make_shared<FileAssetOpener>();
    yacut::editor::EditorConfig cfg;
    cfg.resource_root = resource_root;
    cfg.asset_opener = opener;
    auto ed = yacut::editor::YACutEditor::create(cfg);
    if (ed) {
      register_desktop_backends(*ed.value());
      if (ed.value()->load(draft_json).ok() && ed.value()->attach_grabber({}).ok()) {
        std::vector<std::chrono::nanoseconds> pts;
        for (int i = 0; i < 30; ++i) {
          pts.push_back(std::chrono::milliseconds(i * 100));
        }
        results.push_back(run_bench(
            "e2e_grab_30frames_720p_gpu", 1, 5,
            [&]() {
              for (const auto t : pts) {
                auto f = ed.value()->grabber().grab(t);
                if (!f) {
                  std::cerr << "e2e_grab_30frames_720p_gpu failed\n";
                  std::exit(1);
                }
                g_sink = g_sink + static_cast<double>(f.value().width);
              }
            },
            30.0, "fps"));
      }
    }
  }

  // ---------------------------------------------------------------------------
  // B8. 端到端离线导出（720p H.264 + AAC MP4，Vulkan GPU，3 秒区间 / 90 帧）
  // ---------------------------------------------------------------------------
  {
    const auto draft_path = data_path("drafts/10-preview-video-embedded-audio-720p.json");
    const std::string draft_json = read_text(draft_path);
    const std::string resource_root = draft_path.parent_path().string();
    const auto out_mp4 = (tmp.path / "bench_export.mp4").string();

    results.push_back(run_bench(
        "e2e_export_720p_3s_mp4_gpu", 1, 3,
        [&]() {
          auto opener = std::make_shared<FileAssetOpener>();
          yacut::editor::EditorConfig cfg;
          cfg.resource_root = resource_root;
          cfg.asset_opener = opener;
          auto ed = yacut::editor::YACutEditor::create(cfg);
          if (!ed) {
            std::cerr << "export editor create failed\n";
            std::exit(1);
          }
          register_desktop_backends(*ed.value());
          if (!ed.value()->load(draft_json).ok()) {
            std::cerr << "export editor load failed\n";
            std::exit(1);
          }
          yacut::editor::ExportConfig ecfg;
          ecfg.output_path = out_mp4;
          ecfg.video.width = 1280;
          ecfg.video.height = 720;
          ecfg.video.fps = yacut::core::RationalFps{30, 1};
          ecfg.export_in = std::chrono::nanoseconds{0};
          ecfg.export_out = std::chrono::seconds{3};
          if (!ed.value()->attach_exporter(ecfg).ok() || !ed.value()->exporter().start().ok() ||
              !ed.value()->exporter().wait().ok()) {
            std::cerr << "e2e_export_720p_3s_mp4_gpu failed\n";
            std::exit(1);
          }
        },
        90.0, "fps"));
  }

  // ---------------------------------------------------------------------------
  // 新特性基准（仅 HEAD --new-features 运行）
  // ---------------------------------------------------------------------------
#if defined(YACUT_BENCH_NEW_FEATURES)
  if (run_new_features) {
    // N1. Lottie 640x360 & 1920x1080 逐帧光栅化吞吐
    {
      const auto lottie_640 = (tmp.path / "bench_640.json").string();
      {
        std::ofstream out(lottie_640, std::ios::binary);
        out << make_bench_lottie_json(640, 360);
      }
      yacut::editor::LottieAnimationDecoder dec640;
      if (dec640.open(lottie_640, 640U).ok()) {
        std::uint64_t frame_idx = 0;
        results.push_back(run_bench(
            "new_lottie_render_640x360", 5, 60,
            [&]() {
              auto f = dec640.render_at(
                  std::chrono::microseconds((frame_idx++ % 60U) * 33'333ULL));
              if (!f) {
                std::cerr << "new_lottie_render_640x360 failed\n";
                std::exit(1);
              }
              const auto* tex = f.value().as<yacut::hal::GpuTexture>();
              g_sink = g_sink + static_cast<double>(tex != nullptr ? tex->width : 0U);
            },
            1.0, "fps"));
      }

      const auto lottie_1080 = (tmp.path / "bench_1080.json").string();
      {
        std::ofstream out(lottie_1080, std::ios::binary);
        out << make_bench_lottie_json(1920, 1080);
      }
      yacut::editor::LottieAnimationDecoder dec1080;
      if (dec1080.open(lottie_1080, 1920U).ok()) {
        std::uint64_t frame_idx = 0;
        results.push_back(run_bench(
            "new_lottie_render_1080p", 5, 40,
            [&]() {
              auto f = dec1080.render_at(
                  std::chrono::microseconds((frame_idx++ % 60U) * 33'333ULL));
              if (!f) {
                std::cerr << "new_lottie_render_1080p failed\n";
                std::exit(1);
              }
              const auto* tex = f.value().as<yacut::hal::GpuTexture>();
              g_sink = g_sink + static_cast<double>(tex != nullptr ? tex->width : 0U);
            },
            1.0, "fps"));
      }
    }

    // N2. OCIO v2.5 ACES 2.0 初始化 + 65^3 LUT 烘焙（冷烘焙 vs 缓存命中）+ Vulkan 3D LUT 1080p
    {
      yacut::core::ColorManagementConfig cm_cfg;
      cm_cfg.enabled = true;
      cm_cfg.lut_edge_size = 65;

      results.push_back(run_bench(
          "new_ocio_aces2_init_and_bake_cold", 1, 5,
          [&]() {
            auto backend = yacut::core::create_color_management_backend(cm_cfg);
            if (!backend) {
              std::cerr << "ocio init failed\n";
              std::exit(1);
            }
            const yacut::hal::ColorInfo src_color{
                yacut::hal::ColorPrimaries::bt709, yacut::hal::TransferFunction::srgb,
                yacut::hal::MatrixCoefficients::identity, yacut::hal::ColorRange::full,
                yacut::hal::BitDepth::bit8};
            auto lut = backend.value()->bake_input_lut(
                src_color, yacut::hal::ColorPrimaries::aces_ap1);
            if (!lut) {
              std::cerr << "ocio bake failed\n";
              std::exit(1);
            }
            g_sink = g_sink + static_cast<double>(lut->hash);
          },
          1.0, "bakes/s"));

      auto backend = yacut::core::create_color_management_backend(cm_cfg);
      if (backend) {
        const yacut::hal::ColorInfo src_color{
            yacut::hal::ColorPrimaries::bt709, yacut::hal::TransferFunction::sdr,
            yacut::hal::MatrixCoefficients::bt709, yacut::hal::ColorRange::limited,
            yacut::hal::BitDepth::bit8};
        auto idt_lut = backend.value()->bake_input_lut(
            src_color, yacut::hal::ColorPrimaries::aces_ap1);
        auto odt_lut = backend.value()->bake_output_lut(
            yacut::hal::ColorPrimaries::aces_ap1, src_color);

        results.push_back(run_bench(
            "new_ocio_aces2_lut_cache_hit", 10, 1000,
            [&]() {
              auto lut = backend.value()->bake_input_lut(
                  src_color, yacut::hal::ColorPrimaries::aces_ap1);
              g_sink = g_sink + static_cast<double>(lut->hash);
            },
            1.0, "lookups/s"));

#if defined(YACUT_HAS_VULKAN)
        yacut::platform::vulkan::VulkanRenderer renderer;
        if (renderer.valid() && idt_lut && odt_lut) {
          constexpr std::uint32_t W = 1920;
          constexpr std::uint32_t H = 1080;
          std::vector<std::uint8_t> nv12(static_cast<std::size_t>(W) * H * 3U / 2U, 128);
          yacut::hal::ExternalTexture ext;
          ext.native_handle = nv12.data();
          ext.kind = yacut::hal::TextureKind::cpu_buffer;
          ext.format = yacut::hal::PixelFormat::nv12;
          ext.width = W;
          ext.height = H;
          ext.color = src_color;
          auto imported = renderer.context().import_texture(ext);
          if (imported) {
            yacut::hal::ColorConvertRequest creq;
            creq.input = imported.value().frame;
            creq.output_width = W;
            creq.output_height = H;
            creq.output_format = yacut::hal::PixelFormat::rgba16f;
            creq.output_color = yacut::hal::ColorInfo{
                yacut::hal::ColorPrimaries::aces_ap1, yacut::hal::TransferFunction::linear,
                yacut::hal::MatrixCoefficients::identity, yacut::hal::ColorRange::full,
                yacut::hal::BitDepth::float16, yacut::hal::AlphaMode::premultiplied};
            creq.color_lut = idt_lut;

            results.push_back(run_bench(
                "new_vulkan_cc_1080p_nv12_with_aces2_65lut", 10, 80,
                [&]() {
                  auto out = yacut::core::sync_wait(
                      renderer.render(creq, yacut::core::VideoToken{}));
                  if (!out || !renderer.context().wait_cpu(out.value().frame.sync())) {
                    std::cerr << "vulkan_cc_aces2_lut failed\n";
                    std::exit(1);
                  }
                },
                1.0, "fps"));

            auto converted =
                yacut::core::sync_wait(renderer.render(creq, yacut::core::VideoToken{}));
            if (converted && renderer.context().wait_cpu(converted.value().frame.sync())) {
              std::vector<std::uint8_t> bgra_buf(static_cast<std::size_t>(W) * H * 4U);
              yacut::hal::ReadbackTarget rb;
              rb.data = bgra_buf.data();
              rb.stride = static_cast<std::size_t>(W) * 4U;
              rb.width = W;
              rb.height = H;
              rb.format = yacut::hal::PixelFormat::bgra8;
              rb.output_color = src_color;
              rb.color_lut = odt_lut;

              results.push_back(run_bench(
                  "new_vulkan_readback_1080p_aces2_odt_lut", 2, 10,
                  [&]() {
                    if (!renderer.context().readback(converted.value().frame, rb).ok()) {
                      std::cerr << "vulkan_readback_aces2_odt failed\n";
                      std::exit(1);
                    }
                    g_sink = g_sink + static_cast<double>(bgra_buf[0]);
                  },
                  1.0, "fps"));
            }
          }
        }
#endif
      }
    }
  }
#else
  (void)run_new_features;
#endif

  if (csv_mode) {
    std::cout << "name,iterations,median_ms,mean_ms,p95_ms,min_ms,throughput,unit\n";
    for (const auto& r : results) {
      const double tp = (r.median_ms > 0.0) ? (r.unit_scale * 1000.0 / r.median_ms) : 0.0;
      std::cout << r.name << "," << r.iterations << "," << std::fixed << std::setprecision(4)
                << r.median_ms << "," << r.mean_ms << "," << r.p95_ms << "," << r.min_ms << ","
                << std::setprecision(2) << tp << "," << r.unit_label << "\n";
    }
  } else {
    std::cout << std::left << std::setw(44) << "Benchmark" << std::right << std::setw(8) << "Iters"
              << std::setw(12) << "Median(ms)" << std::setw(12) << "Mean(ms)" << std::setw(12)
              << "P95(ms)" << "  " << std::setw(22) << "Throughput" << "\n";
    std::cout << std::string(112, '-') << "\n";
    for (const auto& r : results) {
      const double tp = (r.median_ms > 0.0) ? (r.unit_scale * 1000.0 / r.median_ms) : 0.0;
      std::ostringstream tps;
      tps << std::fixed << std::setprecision(1) << tp << " " << r.unit_label;
      std::cout << std::left << std::setw(44) << r.name << std::right << std::setw(8)
                << r.iterations << std::setw(12) << std::fixed << std::setprecision(3)
                << r.median_ms << std::setw(12) << r.mean_ms << std::setw(12) << r.p95_ms << "  "
                << std::setw(22) << tps.str() << "\n";
    }
  }
  return 0;
}
