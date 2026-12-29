// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "support/test_framework.hpp"
#include "yacut/config.hpp"
#include "yacut/core/platform/atomic_file.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/exporter.hpp"
#include "yacut/editor/grabber.hpp"
#include "yacut/editor/media_grabber.hpp"

namespace {

using namespace yacut;

class LocalOpener final : public draft::AssetOpener {
 public:
  core::Status open(std::string_view, std::string_view path) override {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(core::utf8_to_path(path), ec) || ec) {
      return core::ErrorCode::container_open_failed;
    }
    return {};
  }
};

std::filesystem::path find_test_font() {
  static constexpr const char* kCandidates[] = {
#if defined(_WIN32)
      "C:/Windows/Fonts/arial.ttf",
      "C:/Windows/Fonts/segoeui.ttf",
      "C:/Windows/Fonts/tahoma.ttf",
#elif defined(__APPLE__)
      "/System/Library/Fonts/Supplemental/Arial.ttf",
      "/System/Library/Fonts/Helvetica.ttc",
#else
      "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
      "/usr/share/fonts/TTF/DejaVuSans.ttf",
      "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
#endif
  };
  for (const char* path : kCandidates) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(path, ec)) {
      return std::filesystem::path(path);
    }
  }
  return {};
}

std::filesystem::path make_test_dir(std::string_view name) {
  std::filesystem::path base = std::filesystem::temp_directory_path();
  if (const char* env_dir = std::getenv("YACUT_TEST_OUTPUT_DIR");
      env_dir != nullptr && *env_dir != '\0') {
    base = core::utf8_to_path(env_dir);
  }
  const std::filesystem::path dir = base / "text_subtitle_e2e_tests" / core::utf8_to_path(name);
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir, ec);
  return dir;
}

// 写出极简 24-bit 无压缩 BMP，零外部依赖用于构造确定性纯色图层夹具。
void write_solid_bmp(const std::filesystem::path& path, std::uint32_t width, std::uint32_t height,
                     std::uint8_t r, std::uint8_t g, std::uint8_t b) {
  const std::uint32_t row_stride = ((width * 3U + 3U) / 4U) * 4U;
  const std::uint32_t img_bytes = row_stride * height;
  const std::uint32_t file_size = 54U + img_bytes;
  std::vector<std::uint8_t> buf(file_size, 0U);
  buf[0] = 'B';
  buf[1] = 'M';
  auto put_u32 = [&](std::size_t off, std::uint32_t v) {
    buf[off + 0] = static_cast<std::uint8_t>(v & 0xFFU);
    buf[off + 1] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
    buf[off + 2] = static_cast<std::uint8_t>((v >> 16U) & 0xFFU);
    buf[off + 3] = static_cast<std::uint8_t>((v >> 24U) & 0xFFU);
  };
  auto put_u16 = [&](std::size_t off, std::uint16_t v) {
    buf[off + 0] = static_cast<std::uint8_t>(v & 0xFFU);
    buf[off + 1] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
  };
  put_u32(2, file_size);
  put_u32(10, 54U);
  put_u32(14, 40U);
  put_u32(18, width);
  put_u32(22, height);
  put_u16(26, 1U);
  put_u16(28, 24U);
  put_u32(34, img_bytes);
  for (std::uint32_t y = 0; y < height; ++y) {
    std::uint8_t* row = buf.data() + 54U + static_cast<std::size_t>(y) * row_stride;
    for (std::uint32_t x = 0; x < width; ++x) {
      row[x * 3U + 0] = b;
      row[x * 3U + 1] = g;
      row[x * 3U + 2] = r;
    }
  }
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
}

template <typename Fn>
void for_each_pixel(const editor::GrabbedFrame& frame, Fn&& fn) {
  for (std::uint32_t y = 0; y < frame.height; ++y) {
    const std::uint8_t* row = frame.pixels.data() + static_cast<std::size_t>(y) * frame.stride;
    for (std::uint32_t x = 0; x < frame.width; ++x) {
      fn(x, y, row[x * 4U + 2U], row[x * 4U + 1U], row[x * 4U + 0U]);
    }
  }
}

std::size_t count_pixels_matching(const editor::GrabbedFrame& frame,
                                  const std::function<bool(std::uint8_t r, std::uint8_t g,
                                                           std::uint8_t b)>& pred) {
  std::size_t count = 0;
  for_each_pixel(frame, [&](std::uint32_t, std::uint32_t, std::uint8_t r, std::uint8_t g,
                            std::uint8_t b) {
    if (pred(r, g, b)) {
      ++count;
    }
  });
  return count;
}

std::unique_ptr<editor::YACutEditor> create_loaded_editor(const std::filesystem::path& dir,
                                                          std::string_view draft_json) {
  editor::EditorConfig ed_cfg{};
  ed_cfg.asset_opener = std::make_shared<LocalOpener>();
  ed_cfg.resource_root = core::path_to_utf8(dir);
  ed_cfg.prefer_gpu = false;
  auto created = editor::YACutEditor::create(ed_cfg);
  if (!created.has_value()) {
    return nullptr;
  }
  auto ed = std::move(created.value());
  if (!ed->load(draft_json).ok()) {
    return nullptr;
  }
  return ed;
}

std::size_t count_diff_pixels(const editor::GrabbedFrame& a, const editor::GrabbedFrame& b,
                              int threshold = 20) {
  if (a.width != b.width || a.height != b.height) {
    return 0;
  }
  std::size_t diff = 0;
  for (std::uint32_t y = 0; y < a.height; ++y) {
    const std::uint8_t* ra = a.pixels.data() + static_cast<std::size_t>(y) * a.stride;
    const std::uint8_t* rb = b.pixels.data() + static_cast<std::size_t>(y) * b.stride;
    for (std::uint32_t x = 0; x < a.width; ++x) {
      const int db = std::abs(static_cast<int>(ra[x * 4U + 0]) - static_cast<int>(rb[x * 4U + 0]));
      const int dg = std::abs(static_cast<int>(ra[x * 4U + 1]) - static_cast<int>(rb[x * 4U + 1]));
      const int dr = std::abs(static_cast<int>(ra[x * 4U + 2]) - static_cast<int>(rb[x * 4U + 2]));
      if (std::max({dr, dg, db}) >= threshold) {
        ++diff;
      }
    }
  }
  return diff;
}

core::Status run_export_sync(editor::YACutEditor& ed, const editor::ExportConfig& cfg) {
  if (const core::Status st = ed.attach_exporter(cfg); !st.ok()) {
    return st;
  }
  core::Status st = ed.exporter().start();
  if (st.ok()) {
    st = ed.exporter().wait();
  }
  static_cast<void>(ed.detach_target());
  return st;
}

}  // namespace

TEST(TextSubtitleE2E, Stage1TextLayeredBetweenImageClipsAndBounds) {
  const std::filesystem::path font_src = find_test_font();
  if (font_src.empty()) {
    return;
  }
  const std::filesystem::path dir = make_test_dir("stage1_layered");
  const std::string font_name = "test_font" + font_src.extension().string();
  std::filesystem::copy_file(font_src, dir / font_name,
                             std::filesystem::copy_options::overwrite_existing);
  write_solid_bmp(dir / "bg_blue.bmp", 320, 180, 0, 0, 220);
  write_solid_bmp(dir / "fg_green.bmp", 320, 180, 0, 220, 0);

  // layer 0: 蓝底图；layer 1: 居中亮红文字 "HELLO"；layer 2: 右半区半幅绿图遮挡右侧文字。
  const std::string draft_json =
      R"json({"version":1,"canvas":{"width":320,"height":180},"assets":{)json"
      R"json("bg":{"path":"bg_blue.bmp"},)json"
      R"json("fg":{"path":"fg_green.bmp"},)json"
      R"json("f1":{"path":")json" +
      font_name +
      R"json(","kind":"font"}},)json"
      R"json("tracks":[)json"
      R"json({"id":"v_bg","kind":"video","clips":[{"id":"c_bg","type":"image","asset":"bg","layer":0,"timeline":{"start":0,"end":1000}}]},)json"
      R"json({"id":"v_txt","kind":"video","clips":[{"id":"c_txt","type":"text","layer":1,"timeline":{"start":0,"end":1000},"text":"HELLO","font_asset":"f1"}]},)json"
      R"json({"id":"v_fg","kind":"video","clips":[{"id":"c_fg","type":"image","asset":"fg","layer":2,"timeline":{"start":0,"end":1000}}]})json"
      R"json(],"params":{"clips":{)json"
      R"json("c_txt":{"text_style":{"font_size":64,"color":"#FF0000FF"}},)json"
      R"json("c_fg":{"scale_x":0.5,"scale_y":1.0,"x":0.25,"y":0.0})json"
      R"json(}}})json";

  auto ed_ptr = create_loaded_editor(dir, draft_json);
  ASSERT_TRUE(ed_ptr != nullptr);
  editor::YACutEditor& ed = *ed_ptr;
  EXPECT_EQ(ed.duration(), std::chrono::milliseconds(1000));

  ASSERT_TRUE(ed.attach_grabber().ok());
  auto grabbed = ed.grabber().grab(std::chrono::milliseconds(200));
  ASSERT_TRUE(grabbed.has_value());
  const editor::GrabbedFrame& frame = grabbed.value();
  EXPECT_EQ(frame.width, 320U);
  EXPECT_EQ(frame.height, 180U);

  // 左侧半区应可见蓝底与亮红文字（layer 0 + layer 1）；右侧半区被 layer 2 绿图完全覆盖。
  std::size_t left_red_text = 0;
  std::size_t left_blue_bg = 0;
  std::size_t right_green_fg = 0;
  std::size_t right_red_leaked = 0;
  for_each_pixel(frame, [&](std::uint32_t x, std::uint32_t, std::uint8_t r, std::uint8_t g,
                            std::uint8_t b) {
    if (x < 150U) {
      if (r > 180U && g < 60U) ++left_red_text;
      if (b > 180U && r < 40U && g < 40U) ++left_blue_bg;
    } else if (x > 170U) {
      if (g > 180U && r < 40U && b < 40U) ++right_green_fg;
      if (r > 150U) ++right_red_leaked;
    }
  });
  EXPECT_TRUE(left_red_text > 40U);
  EXPECT_TRUE(left_blue_bg > 5000U);
  EXPECT_TRUE(right_green_fg > 10000U);
  EXPECT_EQ(right_red_leaked, 0U);

  // 字体已预加载后，query_clip_bounds 返回 native_size 紧凑 OBB（宽度远小于全画布或居中合理）。
  auto bounds = ed.query_clip_bounds("v_txt", "c_txt", std::chrono::milliseconds(200));
  ASSERT_TRUE(bounds.has_value());
  EXPECT_TRUE(bounds->bounds.width() > 20.0);
  EXPECT_TRUE(bounds->bounds.height() > 20.0);
  EXPECT_TRUE(bounds->bounds.height() < 140.0);

  // L1 update_params() 热更文案与颜色：零重建（rebuild_count 不变），Grabber 立即生效。
  const std::uint64_t rebuilds_before = ed.rebuild_count();
  ASSERT_TRUE(ed.update_params(R"json({"clips":{"c_txt":{"text_style":{"text":"WORLD","color":"#FFFF00FF"}}}})json")
                  .ok());
  EXPECT_EQ(ed.rebuild_count(), rebuilds_before);
  EXPECT_EQ(ed.last_change_level(), draft::DraftChangeLevel::l1_params);

  auto updated = ed.grabber().grab(std::chrono::milliseconds(200));
  ASSERT_TRUE(updated.has_value());
  const std::size_t yellow_pixels = count_pixels_matching(
      updated.value(), [](std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        return r > 180U && g > 180U && b < 80U;
      });
  EXPECT_TRUE(yellow_pixels > 40U);

  ASSERT_TRUE(ed.detach_target().ok());
}

TEST(TextSubtitleE2E, Stage2SubtitleBurnInVsCleanFeedAndSubtitleOnlyDuration) {
  const std::filesystem::path font_src = find_test_font();
  if (font_src.empty()) {
    return;
  }
  const std::filesystem::path dir = make_test_dir("stage2_burnin");
  const std::string font_name = "test_font" + font_src.extension().string();
  std::filesystem::copy_file(font_src, dir / font_name,
                             std::filesystem::copy_options::overwrite_existing);

  // 纯字幕草稿（无视频轨）：duration 必须 > 0，且支持 Grabber 与 Exporter burn_in / none 导出。
  const std::string sub_only_draft =
      R"json({"version":1,"canvas":{"width":320,"height":180},"assets":{)json"
      R"json("f1":{"path":")json" +
      font_name +
      R"json(","kind":"font"}},)json"
      R"json("tracks":[{"id":"sub_main","kind":"subtitle","language":"en","clips":[)json"
      R"json({"id":"s1","type":"text","timeline":{"start":0,"end":600},"text":"SUBTITLE TEST","font_asset":"f1"})json"
      R"json(]}],"params":{"tracks":{"sub_main":{"text_style":{"font_size":36,"color":"#FFFFFFFF"}}}}})json";

  auto ed_ptr = create_loaded_editor(dir, sub_only_draft);
  ASSERT_TRUE(ed_ptr != nullptr);
  editor::YACutEditor& ed = *ed_ptr;
  EXPECT_EQ(ed.duration(), std::chrono::milliseconds(600));

  // 1) YACutGrabber 抓帧验证 Post-ODT 字幕渲染到黑底空帧上。
  ASSERT_TRUE(ed.attach_grabber().ok());
  auto grabbed = ed.grabber().grab(std::chrono::milliseconds(200));
  ASSERT_TRUE(grabbed.has_value());
  const std::size_t white_sub_pixels = count_pixels_matching(
      grabbed.value(), [](std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        return r > 180U && g > 180U && b > 180U;
      });
  EXPECT_TRUE(white_sub_pixels > 60U);
  ASSERT_TRUE(ed.detach_target().ok());

  // 2) YACutExporter：burn_in vs none (Clean Feed) 导出对比。
#if YACUT_ALLOW_GPL_CODECS
  const std::filesystem::path burn_path = dir / "burn_in.mp4";
  const std::filesystem::path clean_path = dir / "clean_feed.mp4";
#else
  const std::filesystem::path burn_path = dir / "burn_in.mov";
  const std::filesystem::path clean_path = dir / "clean_feed.mov";
#endif

  editor::ExportConfig burn_cfg{};
  burn_cfg.output_path = core::path_to_utf8(burn_path);
  burn_cfg.audio.enabled = false;
#if !YACUT_ALLOW_GPL_CODECS
  burn_cfg.container.format = "mov";
  burn_cfg.video.codec = hal::VideoCodec::prores;
  burn_cfg.video.profile = hal::VideoProfile::prores_422;
#endif
  burn_cfg.subtitle.mode = editor::SubtitleExportMode::burn_in;
  ASSERT_TRUE(run_export_sync(ed, burn_cfg).ok());
  ASSERT_TRUE(std::filesystem::exists(burn_path));

  editor::ExportConfig clean_cfg = burn_cfg;
  clean_cfg.output_path = core::path_to_utf8(clean_path);
  clean_cfg.subtitle.mode = editor::SubtitleExportMode::none;
  ASSERT_TRUE(run_export_sync(ed, clean_cfg).ok());
  ASSERT_TRUE(std::filesystem::exists(clean_path));

  // 解码两个成片对比 t=200ms 画面：burn_in 必须包含白色字幕像素，clean_feed 全黑。
  auto burn_mg = editor::MediaGrabber::open(core::path_to_utf8(burn_path));
  auto clean_mg = editor::MediaGrabber::open(core::path_to_utf8(clean_path));
  ASSERT_TRUE(burn_mg.has_value());
  ASSERT_TRUE(clean_mg.has_value());
  auto f_burn = burn_mg.value()->grab(std::chrono::milliseconds(200));
  auto f_clean = clean_mg.value()->grab(std::chrono::milliseconds(200));
  ASSERT_TRUE(f_burn.has_value());
  ASSERT_TRUE(f_clean.has_value());

  const std::size_t burn_bright = count_pixels_matching(
      f_burn.value(), [](std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        return r > 150U && g > 150U && b > 150U;
      });
  const std::size_t clean_bright = count_pixels_matching(
      f_clean.value(), [](std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        return r > 150U && g > 150U && b > 150U;
      });
  EXPECT_TRUE(burn_bright > 40U);
  EXPECT_EQ(clean_bright, 0U);
  EXPECT_TRUE(count_diff_pixels(f_burn.value(), f_clean.value()) > 40U);
}
