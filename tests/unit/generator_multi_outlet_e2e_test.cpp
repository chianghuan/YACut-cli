// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "support/test_framework.hpp"
#include "yacut/core/animation/anim_track.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/draft/draft_loader.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/grabber.hpp"

#if defined(__APPLE__)
#include "yacut/platform/apple/apple_backends.hpp"
#elif defined(_WIN32)
#include "yacut/platform/windows/windows_backends.hpp"
#elif defined(YACUT_TEST_HAS_LINUX_BACKENDS)
#include "yacut/platform/linux/linux_backends.hpp"
#endif

namespace {

using namespace std::chrono_literals;
using yacut::core::AnimTrack;
using yacut::core::ColorRGBA;
using yacut::core::Expected;
using yacut::core::Status;
using yacut::draft::AssetOpener;
using yacut::draft::DraftChangeLevel;
using yacut::draft::DraftClipParams;
using yacut::draft::DraftParams;
using yacut::draft::DraftVectorNodeStyle;
using yacut::editor::EditorConfig;
using yacut::editor::GrabOptions;
using yacut::editor::GrabbedFrame;
using yacut::editor::WorkingColorSpace;
using yacut::editor::YACutEditor;

class FsOrDirAssetOpener final : public AssetOpener {
 public:
  Status open(std::string_view, std::string_view path) override {
    std::error_code ec;
    const std::filesystem::path p{std::string(path)};
    if ((std::filesystem::is_regular_file(p, ec) || std::filesystem::is_directory(p, ec)) && !ec) {
      return {};
    }
    return yacut::core::ErrorCode::container_open_failed;
  }
};

struct TempDirGuard {
  std::filesystem::path path;
  explicit TempDirGuard(std::string_view prefix) {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    path = std::filesystem::temp_directory_path() /
           (std::string(prefix) + "_" + std::to_string(stamp));
    std::filesystem::create_directories(path);
  }
  ~TempDirGuard() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

void write_text_file(const std::filesystem::path& path, std::string_view text) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(text.data(), static_cast<std::streamsize>(text.size()));
  out.flush();
}

std::string read_text_file(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::unique_ptr<YACutEditor> make_editor(
    const std::filesystem::path& resource_root, bool prefer_gpu = true,
    WorkingColorSpace color_space = WorkingColorSpace::bt709_sdr) {
  if (const char* force_cpu = std::getenv("YACUT_TEST_FORCE_CPU");
      force_cpu != nullptr && force_cpu[0] != '\0' && force_cpu[0] != '0') {
    prefer_gpu = false;
  }
  EditorConfig cfg;
  cfg.resource_root = resource_root.string();
  cfg.asset_opener = std::make_shared<FsOrDirAssetOpener>();
  cfg.prefer_gpu = prefer_gpu;
  cfg.working_color_space = color_space;
  auto created = YACutEditor::create(std::move(cfg));
  if (!created) {
    return nullptr;
  }
#if defined(__APPLE__)
  if (prefer_gpu) {
    yacut::platform::apple::register_apple_backends(created.value()->backends());
  }
#elif defined(_WIN32)
  if (prefer_gpu) {
    yacut::platform::windows::register_windows_backends(created.value()->backends());
  }
#elif defined(YACUT_TEST_HAS_LINUX_BACKENDS)
  if (prefer_gpu) {
    static_cast<void>(
        yacut::platform::linux_platform::register_linux_backends(created.value()->backends()));
  }
#endif
  return std::move(created.value());
}

struct RgbaPixel {
  std::uint8_t r = 0;
  std::uint8_t g = 0;
  std::uint8_t b = 0;
  std::uint8_t a = 0;
};

RgbaPixel sample_bgra(const GrabbedFrame& frame, std::uint32_t x, std::uint32_t y) noexcept {
  if (frame.width == 0U || frame.height == 0U || frame.pixels.empty()) {
    return {};
  }
  x = std::min(x, frame.width - 1U);
  y = std::min(y, frame.height - 1U);
  const std::size_t off =
      static_cast<std::size_t>(y) * static_cast<std::size_t>(frame.stride) +
      static_cast<std::size_t>(x) * 4U;
  if (off + 3U >= frame.pixels.size()) {
    return {};
  }
  // GrabbedFrame default format is BGRA8.
  return RgbaPixel{frame.pixels[off + 2U], frame.pixels[off + 1U], frame.pixels[off + 0U],
                   frame.pixels[off + 3U]};
}

std::size_t count_bright_pixels(const GrabbedFrame& frame, int threshold = 40) noexcept {
  std::size_t count = 0;
  for (std::uint32_t y = 0; y < frame.height; ++y) {
    for (std::uint32_t x = 0; x < frame.width; ++x) {
      const RgbaPixel p = sample_bgra(frame, x, y);
      if (static_cast<int>(p.r) + static_cast<int>(p.g) + static_cast<int>(p.b) > threshold) {
        ++count;
      }
    }
  }
  return count;
}

double max_horizontal_luma_gradient(const GrabbedFrame& frame, std::uint32_t y_row,
                                    std::uint32_t x_begin, std::uint32_t x_end) noexcept {
  double best = 0.0;
  const std::uint32_t start = std::max<std::uint32_t>(1U, x_begin);
  const std::uint32_t stop = std::min<std::uint32_t>(frame.width - 1U, x_end);
  for (std::uint32_t x = start; x < stop; ++x) {
    const RgbaPixel a = sample_bgra(frame, x - 1U, y_row);
    const RgbaPixel b = sample_bgra(frame, x, y_row);
    const double la = 0.299 * a.r + 0.587 * a.g + 0.114 * a.b;
    const double lb = 0.299 * b.r + 0.587 * b.g + 0.114 * b.b;
    best = std::max(best, std::fabs(lb - la));
  }
  return best;
}

std::filesystem::path test_data_dir() {
  return std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data";
}

// Proof 1: SVG generator 4x zoom sharpness + L1 vector_style trim_end & #id fill + hit_test().
TEST(GeneratorE2E, Svg4xSharpnessTrimAndHitTest) {
  TempDirGuard tmp("yacut_gen_svg_e2e");
  constexpr std::string_view kStickerSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 120 120" width="120" height="120">
  <polygon id="diag" points="0,0 120,0 0,120" fill="#FFFFFF"/>
  <rect id="badge" x="72" y="72" width="36" height="36" fill="#0000FF"/>
  <path id="stroke_line" d="M 10 108 L 110 108" fill="none" stroke="#00FF00" stroke-width="8"/>
</svg>
)svg";
  write_text_file(tmp.path / "sticker.svg", kStickerSvg);

  const std::string gen_draft = R"json({
    "version": 1,
    "canvas": { "width": 640, "height": 640 },
    "assets": { "s": { "path": "sticker.svg" } },
    "tracks": [{
      "id": "v1", "kind": "video",
      "clips": [{
        "id": "c_svg", "type": "graphic", "asset": "s",
        "timeline": { "start": 0, "end": 2000 }
      }]
    }],
    "params": {
      "clips": {
        "v1/c_svg": { "scale": 4.0 }
      }
    }
  })json";

  const std::string img_draft = R"json({
    "version": 1,
    "canvas": { "width": 640, "height": 640 },
    "assets": { "s": { "path": "sticker.svg" } },
    "tracks": [{
      "id": "v1", "kind": "video",
      "clips": [{
        "id": "c_img", "type": "image", "asset": "s",
        "timeline": { "start": 0, "end": 2000 }
      }]
    }],
    "params": {
      "clips": {
        "v1/c_img": { "sizing_mode": "native_size", "scale": 4.0 }
      }
    }
  })json";

  auto gen_ed = make_editor(tmp.path);
  ASSERT_TRUE(gen_ed != nullptr);
  ASSERT_TRUE(gen_ed->load(gen_draft).ok());
  ASSERT_TRUE(gen_ed->attach_grabber().ok());

  // 1a. Verify hit_test & tight OBB bounds (120 * 4 = 480 centered in 640 -> [80, 560]).
  const auto bounds = gen_ed->query_clip_bounds("v1", "c_svg", 500ms);
  ASSERT_TRUE(bounds.has_value());
  EXPECT_NEAR(bounds->bounds.width(), 480.0, 2.0);
  EXPECT_NEAR(bounds->bounds.height(), 480.0, 2.0);
  const auto hit_center = gen_ed->hit_test(500ms, 0.5, 0.5);
  ASSERT_TRUE(hit_center.has_value());
  EXPECT_EQ(hit_center->clip_id, "c_svg");
  const auto hit_outside = gen_ed->hit_test(500ms, 0.02, 0.02);
  EXPECT_FALSE(hit_outside.has_value());

  // 1b. Grab 4x zoomed generator vs 4x zoomed bitmap image and compare diagonal edge gradient.
  auto gen_frame = gen_ed->grabber().grab(500ms, GrabOptions{});
  ASSERT_TRUE(gen_frame.has_value());

  auto img_ed = make_editor(tmp.path);
  ASSERT_TRUE(img_ed != nullptr);
  ASSERT_TRUE(img_ed->load(img_draft).ok());
  ASSERT_TRUE(img_ed->attach_grabber().ok());
  auto img_frame = img_ed->grabber().grab(500ms, GrabOptions{});
  ASSERT_TRUE(img_frame.has_value());

  // Interior diagonal edge of 480x480 box centered in 640x640 crosses row y=320 around x=320
  // (scan x in [160, 480] to exclude the outer quad border at x=80).
  const double gen_grad = max_horizontal_luma_gradient(gen_frame.value(), 320U, 160U, 480U);
  const double img_grad = max_horizontal_luma_gradient(img_frame.value(), 320U, 160U, 480U);
  EXPECT_TRUE(gen_grad > img_grad + 20.0);

  // 1c. L1 vector_style hot update: trim_end 0.0 -> 1.0 and #badge fill blue -> red, zero rebuild!
  const std::uint64_t rebuilds_before = gen_ed->rebuild_count();
  auto set_style = [&](double trim_end, ColorRGBA badge_color) {
    ASSERT_TRUE(gen_ed->update_params([&](DraftParams& p) {
      DraftClipParams& cp = p.clips[{"v1", "c_svg"}];
      cp.transform.scale_x = AnimTrack<double>{4.0};
      cp.transform.scale_y = AnimTrack<double>{4.0};
      cp.vector_style.trim_end = AnimTrack<double>{trim_end};
      DraftVectorNodeStyle ov;
      ov.fill = AnimTrack<ColorRGBA>{badge_color};
      cp.vector_style.overrides["#badge"] = ov;
    }).ok());
    EXPECT_EQ(gen_ed->last_change_level(), DraftChangeLevel::l1_params);
    EXPECT_EQ(gen_ed->rebuild_count(), rebuilds_before);
  };

  set_style(0.0, ColorRGBA{1.0F, 0.0F, 0.0F, 1.0F});
  auto f_trim0 = gen_ed->grabber().grab(500ms, GrabOptions{});
  ASSERT_TRUE(f_trim0.has_value());

  set_style(1.0, ColorRGBA{1.0F, 0.0F, 0.0F, 1.0F});
  auto f_trim1 = gen_ed->grabber().grab(500ms, GrabOptions{});
  ASSERT_TRUE(f_trim1.has_value());

  // Badge center in 120x120 is (90, 90) -> in 640x640 with 4x centered box at (80, 80) -> (440, 440).
  const RgbaPixel badge_before = sample_bgra(gen_frame.value(), 440U, 440U);
  const RgbaPixel badge_after = sample_bgra(f_trim1.value(), 440U, 440U);
  EXPECT_TRUE(static_cast<int>(badge_before.b) > 180);
  EXPECT_TRUE(static_cast<int>(badge_after.r) > 180);
  EXPECT_TRUE(static_cast<int>(badge_after.b) < 60);

  // Stroke line is at local y=108 -> canvas y = 80 + 108*4 = 512, spanning x in [120, 520].
  auto count_green_stroke = [](const GrabbedFrame& f) {
    std::size_t n = 0;
    for (std::uint32_t x = 120; x <= 520; ++x) {
      const RgbaPixel px = sample_bgra(f, x, 512U);
      if (px.g > 150 && px.r < 60 && px.b < 60) {
        ++n;
      }
    }
    return n;
  };
  EXPECT_TRUE(count_green_stroke(f_trim1.value()) > count_green_stroke(f_trim0.value()) + 200U);
}

// Proof 2: fframes-style svg.render + anim.timeline + text.break_lines + "json" chart data
// + full Showcase Draft 30 E2E render.
TEST(GeneratorE2E, LuaSvgChartJsonAndShowcaseDraft30) {
  const std::filesystem::path data_root = test_data_dir();
  const std::string chart_draft = R"json({
    "version": 1,
    "canvas": { "width": 640, "height": 360 },
    "assets": { "chart": { "path": "packages/gen_chart_bar_src" } },
    "tracks": [{
      "id": "v1", "kind": "video",
      "clips": [{
        "id": "c_chart", "type": "graphic", "asset": "chart",
        "timeline": { "start": 0, "end": 3000 }
      }]
    }],
    "params": {
      "clips": {
        "v1/c_chart": {
          "args": {
            "title": "Revenue Breakdown Across Four Quarters",
            "items": {
              "type": "json",
              "value": [
                { "label": "Q1", "val": 30 },
                { "label": "Q2", "val": 95 }
              ]
            }
          }
        }
      }
    }
  })json";

  auto ed = make_editor(data_root);
  ASSERT_TRUE(ed != nullptr);
  ASSERT_TRUE(ed->load(chart_draft).ok());
  ASSERT_TRUE(ed->attach_grabber().ok());

  auto f_early = ed->grabber().grab(30ms, GrabOptions{});
  auto f_settled = ed->grabber().grab(1000ms, GrabOptions{});
  ASSERT_TRUE(f_early.has_value());
  ASSERT_TRUE(f_settled.has_value());
  auto count_cyan_bar_pixels = [](const GrabbedFrame& f) noexcept {
    std::size_t n = 0;
    for (std::uint32_t y = 0; y < f.height; ++y) {
      for (std::uint32_t x = 0; x < f.width; ++x) {
        const RgbaPixel p = sample_bgra(f, x, y);
        if (p.b > 180 && p.g > 140 && p.r < 120) {
          ++n;
        }
      }
    }
    return n;
  };
  EXPECT_TRUE(count_cyan_bar_pixels(f_settled.value()) > std::size_t{2000});
  EXPECT_TRUE(count_cyan_bar_pixels(f_settled.value()) >
              count_cyan_bar_pixels(f_early.value()) + 1000U);

  // Also grab frames from Showcase Draft 30 (pure path-based, zero inline code).
  const std::string showcase_json =
      read_text_file(data_root / "drafts" / "30-preview-generator-lua-vector-multi-outlet-720p.json");
  ASSERT_FALSE(showcase_json.empty());
  auto showcase_ed = make_editor(data_root);
  ASSERT_TRUE(showcase_ed != nullptr);
  ASSERT_TRUE(showcase_ed->load(showcase_json).ok());
  ASSERT_TRUE(showcase_ed->attach_grabber().ok());
  auto sf = showcase_ed->grabber().grab(800ms, GrabOptions{});
  ASSERT_TRUE(sf.has_value());
  EXPECT_EQ(sf.value().width, 1280U);
  EXPECT_EQ(sf.value().height, 720U);
  EXPECT_TRUE(count_bright_pixels(sf.value()) > std::size_t{10000});
}

// Proof 3: canvas.render + path:pos_tan + canvas.shader SkSL & canvas.noise + VectorPass -> ShaderPass HDR bloom.
TEST(GeneratorE2E, CanvasSkslNoiseAndVectorToShaderHdrBloom) {
  const std::filesystem::path data_root = test_data_dir();
  const std::string hdr_draft = R"json({
    "version": 1,
    "canvas": { "width": 480, "height": 320 },
    "assets": { "arrow": { "path": "packages/gen_hdr_arrow_bloom_src" } },
    "tracks": [{
      "id": "v1", "kind": "video",
      "clips": [{
        "id": "c_arrow", "type": "graphic", "asset": "arrow",
        "timeline": { "start": 0, "end": 2000 }
      }]
    }],
    "params": {
      "clips": {
        "v1/c_arrow": {
          "args": { "bloom_gain": 0.6 }
        }
      }
    }
  })json";

  auto ed = make_editor(data_root, /*prefer_gpu=*/true, WorkingColorSpace::bt2020_hdr);
  ASSERT_TRUE(ed != nullptr);
  ASSERT_TRUE(ed->load(hdr_draft).ok());
  ASSERT_TRUE(ed->attach_grabber().ok());

  auto frame = ed->grabber().grab(1000ms, GrabOptions{});
  ASSERT_TRUE(frame.has_value());

  // HDR bloom 完全依赖 GPU 自定义着色器（canvas.shader SkSL + ShaderPass）。
  // 无 GPU 的 CI runner（如 ubuntu-latest）不会注册任何平台后端，GeneratorOp 按契约回退
  // no-material（generator_op.cpp 的 fallback_desc），整段无输出，bloom 必然缺席。
  // 因此这里按既有 TransitionYafxE2E 的能力分流范式：有 GPU 校验 bloom 亮像素，
  // 无 GPU 只校验抓帧契约本身（帧有效且画布尺寸正确），不虚报渲染能力。
  if (ed->using_gpu_renderer()) {
    EXPECT_TRUE(count_bright_pixels(frame.value(), 60) > std::size_t{1500});
  } else {
    EXPECT_EQ(frame.value().width, 480U);
    EXPECT_EQ(frame.value().height, 320U);
  }
}

// Proof 4: Milestone 4 multi-outlet outputs=["final","mask"] (exports={final="input_a", mask="rt_mask"})
// single-eval 0-copy fan-out into MaskApplyOp.
TEST(GeneratorE2E, MultiOutletSingleEvalZeroCopyMatteFanOut) {
  TempDirGuard tmp("yacut_multi_outlet_e2e");
  write_text_file(
      tmp.path / "blue.svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 320 320" width="320" height="320"><rect width="320" height="320" fill="#0000FF"/></svg>)svg");
  write_text_file(
      tmp.path / "red.svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 320 320" width="320" height="320"><rect width="320" height="320" fill="#FF0000"/></svg>)svg");

  const std::filesystem::path pkg_dst = tmp.path / "fx_circle_matte_split_src";
  std::filesystem::copy(test_data_dir() / "packages" / "fx_circle_matte_split_src", pkg_dst,
                        std::filesystem::copy_options::recursive);

  const std::string draft = R"json({
    "version": 1,
    "canvas": { "width": 320, "height": 320 },
    "assets": {
      "blue_bg": { "path": "blue.svg" },
      "red_fg": { "path": "red.svg" },
      "fx_split": { "path": "fx_circle_matte_split_src" }
    },
    "tracks": [
      {
        "id": "v_bg", "kind": "video",
        "clips": [{
          "id": "c_bg", "type": "graphic", "asset": "blue_bg",
          "timeline": { "start": 0, "end": 2000 },
          "effects": [{ "id": "fx_matte_1", "asset": "fx_split" }]
        }]
      },
      {
        "id": "v_fg", "kind": "video",
        "matte": { "from_effect": "fx_matte_1", "port": "mask", "mode": "alpha" },
        "clips": [{
          "id": "c_fg", "type": "graphic", "asset": "red_fg",
          "timeline": { "start": 0, "end": 2000 }
        }]
      }
    ],
    "params": {
      "effects": {
        "fx_matte_1": { "args": { "radius": 0.25 } }
      }
    }
  })json";

  auto ed = make_editor(tmp.path);
  ASSERT_TRUE(ed != nullptr);
  ASSERT_TRUE(ed->load(draft).ok());

  // Verify single-eval fan-out in RenderPlan dump: fx_matte_1 appears once, referenced via :0 and :1.
  const std::string plan_dump = ed->dump_plan(500ms);
  const std::size_t first_fx = plan_dump.find("fx_matte_1");
  ASSERT_TRUE(first_fx != std::string::npos);
  EXPECT_EQ(plan_dump.find("fx_matte_1", first_fx + 1U), std::string::npos);
  EXPECT_TRUE(plan_dump.find(":1") != std::string::npos);

  ASSERT_TRUE(ed->attach_grabber().ok());
  auto frame = ed->grabber().grab(500ms, GrabOptions{});
  ASSERT_TRUE(frame.has_value());

  // Center (160, 160) is inside the circle mask -> RED from v_fg!
  const RgbaPixel center = sample_bgra(frame.value(), 160U, 160U);
  EXPECT_TRUE(static_cast<int>(center.r) > 200);
  EXPECT_TRUE(static_cast<int>(center.b) < 40);

  // Corner (16, 16) is outside the circle mask -> BLUE from v_bg (0-copy input_a passthrough)!
  const RgbaPixel corner = sample_bgra(frame.value(), 16U, 16U);
  EXPECT_TRUE(static_cast<int>(corner.b) > 200);
  EXPECT_TRUE(static_cast<int>(corner.r) < 40);
}

// Proof 5: FsStamp -> reload_from_path() -> SHA-256 disk hot-reload without touching draft.json.
TEST(GeneratorE2E, FsStampDiskHotReloadPreservesPipeline) {
  TempDirGuard tmp("yacut_fsstamp_hotreload");
  const std::filesystem::path pkg_dir = tmp.path / "live_gen_src";
  write_text_file(pkg_dir / "package.json", R"json({
    "schema_version": 1,
    "id": "com.yacut.test.live_hotreload",
    "version": "1.0.0",
    "kind": "generator",
    "script": { "engine": "lua54", "entry": "script.lua", "function": "eval" }
  })json");
  write_text_file(pkg_dir / "script.lua", R"lua(
function eval(sys, p)
  return canvas.render(sys.width, sys.height, function(c)
    c:draw_rect({ 0, 0, sys.width, sys.height }, { fill = "#FF0000FF" })
  end)
end
)lua");

  const std::string draft_json = R"json({
    "version": 1,
    "canvas": { "width": 160, "height": 160 },
    "assets": { "live": { "path": "live_gen_src" } },
    "tracks": [{
      "id": "v1", "kind": "video",
      "clips": [{
        "id": "c_live", "type": "graphic", "asset": "live",
        "timeline": { "start": 0, "end": 2000 }
      }]
    }]
  })json";

  auto ed = make_editor(tmp.path);
  ASSERT_TRUE(ed != nullptr);
  ASSERT_TRUE(ed->load(draft_json).ok());
  ASSERT_TRUE(ed->attach_grabber().ok());

  auto f_red = ed->grabber().grab(500ms, GrabOptions{});
  ASSERT_TRUE(f_red.has_value());
  const RgbaPixel p_red = sample_bgra(f_red.value(), 80U, 80U);
  EXPECT_TRUE(static_cast<int>(p_red.r) > 200);
  EXPECT_TRUE(static_cast<int>(p_red.g) < 40);

  const std::uint64_t rebuilds_before = ed->rebuild_count();

  // Modify script.lua on disk (different size & mtime) WITHOUT modifying draft_json!
  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  write_text_file(pkg_dir / "script.lua", R"lua(
-- updated on disk
function eval(sys, p)
  return canvas.render(sys.width, sys.height, function(c)
    c:draw_rect({ 0, 0, sys.width, sys.height }, { fill = "#00FF00FF" })
  end)
end
)lua");

  ASSERT_TRUE(ed->load(draft_json).ok());
  // Only Lua body changed -> zero pipeline rebuild (preserves hot video decode sessions)!
  EXPECT_EQ(ed->rebuild_count(), rebuilds_before);

  auto f_green = ed->grabber().grab(500ms, GrabOptions{});
  ASSERT_TRUE(f_green.has_value());
  const RgbaPixel p_green = sample_bgra(f_green.value(), 80U, 80U);
  EXPECT_TRUE(static_cast<int>(p_green.g) > 200);
  EXPECT_TRUE(static_cast<int>(p_green.r) < 40);
}

}  // namespace
