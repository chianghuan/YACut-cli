// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>

#include "support/test_framework.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/grabber.hpp"
#include "yacut/editor/media_probe.hpp"
#include "yacut/hal/image_decoder.hpp"
#include "yacut/pipeline/lottie_decoder.hpp"

namespace {

struct TempLottieDir {
  std::filesystem::path path;
  explicit TempLottieDir(std::string_view tag) {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    path = std::filesystem::temp_directory_path() /
           ("yacut_lottie_" + std::string(tag) + "_" + std::to_string(stamp));
    std::filesystem::create_directories(path);
  }
  ~TempLottieDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

std::filesystem::path write_text(const std::filesystem::path& file, std::string_view text) {
  std::ofstream out(file, std::ios::binary | std::ios::trunc);
  out.write(text.data(), static_cast<std::streamsize>(text.size()));
  return file;
}

// 128x64, 30fps, 30 帧 (1.0s) 的最小有效 Lottie 动画：
// 一个 40x40 红色方块在透明画布上从左侧 (x=24, y=32) 线性移动至右侧 (x=104, y=32)。
constexpr std::string_view kMovingRedBoxLottieJson = R"json({
  "v": "5.7.4",
  "fr": 30,
  "ip": 0,
  "op": 30,
  "w": 128,
  "h": 64,
  "nm": "MovingRedBox",
  "ddd": 0,
  "assets": [],
  "layers": [
    {
      "ddd": 0,
      "ind": 1,
      "ty": 4,
      "nm": "Box",
      "sr": 1,
      "ks": {
        "o": {"a": 0, "k": 100},
        "r": {"a": 0, "k": 0},
        "p": {
          "a": 1,
          "k": [
            {"t": 0, "s": [24, 32, 0], "e": [104, 32, 0]},
            {"t": 30, "s": [104, 32, 0]}
          ]
        },
        "a": {"a": 0, "k": [0, 0, 0]},
        "s": {"a": 0, "k": [100, 100, 100]}
      },
      "ao": 0,
      "shapes": [
        {
          "ty": "rc",
          "d": 1,
          "s": {"a": 0, "k": [40, 40]},
          "p": {"a": 0, "k": [0, 0]},
          "r": {"a": 0, "k": 0},
          "nm": "Rect"
        },
        {
          "ty": "fl",
          "c": {"a": 0, "k": [1, 0, 0, 1]},
          "o": {"a": 0, "k": 100},
          "r": 1,
          "nm": "Fill"
        }
      ],
      "ip": 0,
      "op": 30,
      "st": 0
    }
  ]
})json";

class LocalAssetOpener final : public yacut::draft::AssetOpener {
 public:
  yacut::core::Status open(std::string_view, std::string_view path) override {
    std::error_code ec;
    const std::u8string u8(path.begin(), path.end());
    if (!std::filesystem::is_regular_file(std::filesystem::path(u8), ec) || ec) {
      return yacut::core::ErrorCode::container_open_failed;
    }
    return {};
  }
};

}  // namespace

TEST(LottieDecoder, ProbeRejectsPlainDraftJsonAndAcceptsValidLottie) {
  TempLottieDir dir("probe");
  const auto draft_path = write_text(
      dir.path / "draft.json",
      R"json({"version": 1, "canvas": {"width": 1280, "height": 720}, "tracks": []})json");
  EXPECT_FALSE(yacut::pipeline::probe_lottie_file(draft_path.string()).has_value());

  const auto lottie_path = write_text(dir.path / "anim.json", kMovingRedBoxLottieJson);
  const auto probed = yacut::editor::probe_media(lottie_path.string());
  ASSERT_TRUE(probed.has_value());
  EXPECT_EQ(probed.value().kind, yacut::editor::MediaKind::video);
  EXPECT_EQ(probed.value().container_format, "lottie");
  EXPECT_EQ(probed.value().width, 128U);
  EXPECT_EQ(probed.value().height, 64U);
  EXPECT_EQ(probed.value().duration, std::chrono::seconds(1));
  ASSERT_TRUE(probed.value().video.has_value());
  EXPECT_EQ(probed.value().video->codec_name, "lottie");
  EXPECT_TRUE(probed.value().video->has_alpha);
  EXPECT_EQ(probed.value().video->color.alpha, yacut::hal::AlphaMode::straight);
}

TEST(LottieDecoder, AnimationDecoderRendersMovingShapeWithTransparentBackground) {
  TempLottieDir dir("anim");
  const auto lottie_path = write_text(dir.path / "move.json", kMovingRedBoxLottieJson);

  yacut::pipeline::LottieAnimationDecoder dec;
  ASSERT_TRUE(dec.open(lottie_path.string()).ok());
  EXPECT_EQ(dec.width(), 128U);
  EXPECT_EQ(dec.height(), 64U);

  auto f0 = dec.render_at(std::chrono::milliseconds(0));
  ASSERT_TRUE(f0.has_value());
  ASSERT_TRUE(f0.value().valid());
  const auto* p0 = static_cast<const std::uint8_t*>(f0.value().payload());
  auto at = [](const std::uint8_t* buf, std::uint32_t x, std::uint32_t y) {
    return buf + (static_cast<std::size_t>(y) * 128U + x) * 4U;
  };
  // t=0: 红色方块中心在 (24, 32) -> BGRA = (0, 0, 255, 255)，右侧 (104, 32) 为透明 (0,0,0,0)
  EXPECT_EQ(at(p0, 24, 32)[2], 255U);
  EXPECT_EQ(at(p0, 24, 32)[3], 255U);
  EXPECT_EQ(at(p0, 104, 32)[3], 0U);

  auto f_end = dec.render_at(std::chrono::milliseconds(950));
  ASSERT_TRUE(f_end.has_value());
  ASSERT_TRUE(f_end.value().valid());
  const auto* p1 = static_cast<const std::uint8_t*>(f_end.value().payload());
  // t=0.95s: 红色方块已移至右侧 (104, 32)，左侧 (24, 32) 变为透明
  EXPECT_EQ(at(p1, 104, 32)[2], 255U);
  EXPECT_EQ(at(p1, 104, 32)[3], 255U);
  EXPECT_EQ(at(p1, 24, 32)[3], 0U);
}

TEST(LottieDecoder, ImageDecoderRendersFrame0AndRespectsMaxDimensions) {
  TempLottieDir dir("img");
  const auto lottie_path = write_text(dir.path / "sticker.json", kMovingRedBoxLottieJson);

  yacut::pipeline::LottieImageDecoder dec;
  yacut::hal::ImageDecodeOptions opts;
  opts.max_width = 64;
  opts.max_height = 64;
  auto res = dec.decode_file(lottie_path.string(), opts);
  ASSERT_TRUE(res.has_value());
  EXPECT_EQ(res.value().width, 64U);
  EXPECT_EQ(res.value().height, 32U);
  EXPECT_EQ(res.value().format, yacut::hal::PixelFormat::bgra8);
  EXPECT_EQ(res.value().color.alpha, yacut::hal::AlphaMode::straight);
}

TEST(LottieDecoder, EditorTimelineGrabsAnimatedLottieFrames) {
  TempLottieDir dir("e2e");
  const auto lottie_path = write_text(dir.path / "box.json", kMovingRedBoxLottieJson);

  yacut::editor::EditorConfig cfg;
  cfg.resource_root = dir.path.string();
  cfg.asset_opener = std::make_shared<LocalAssetOpener>();
  cfg.prefer_gpu = false;
  auto ed_res = yacut::editor::YACutEditor::create(std::move(cfg));
  ASSERT_TRUE(ed_res.has_value());
  auto& ed = *ed_res.value();

  const std::string draft = R"json({
    "version": 1,
    "canvas": {"width": 128, "height": 64},
    "assets": [{"id": "lot1", "path": "box.json"}],
    "tracks": [
      {
        "id": "v1",
        "kind": "video",
        "clips": [
          {
            "id": "c1",
            "type": "video",
            "asset": "lot1",
            "layer": 0,
            "timeline": {"start": 0, "end": 1000},
            "source": {"in": 0, "out": 1000}
          }
        ]
      }
    ]
  })json";
  ASSERT_TRUE(ed.load(draft).ok());
  ASSERT_TRUE(ed.attach_grabber().ok());

  auto g0 = ed.grabber().grab(std::chrono::milliseconds(0));
  ASSERT_TRUE(g0.has_value());
  auto g1 = ed.grabber().grab(std::chrono::milliseconds(900));
  ASSERT_TRUE(g1.has_value());

  auto px = [](const yacut::editor::GrabbedFrame& f, std::uint32_t x, std::uint32_t y) {
    return f.pixels.data() + static_cast<std::size_t>(y) * f.stride + x * 4U;
  };
  // t=0 左侧为红、右侧为黑底；t=900ms 左侧为黑底、右侧为红。
  EXPECT_TRUE(px(g0.value(), 24, 32)[2] > 200U);
  EXPECT_TRUE(px(g0.value(), 104, 32)[2] < 30U);
  EXPECT_TRUE(px(g1.value(), 104, 32)[2] > 200U);
  EXPECT_TRUE(px(g1.value(), 24, 32)[2] < 30U);
}

TEST(LottieDecoder, EditorTimelineLottieEosReturnsTransparent) {
  TempLottieDir dir("eos");
  const auto lottie_path = write_text(dir.path / "box.json", kMovingRedBoxLottieJson);

  yacut::editor::EditorConfig cfg;
  cfg.resource_root = dir.path.string();
  cfg.asset_opener = std::make_shared<LocalAssetOpener>();
  cfg.prefer_gpu = false;
  auto ed_res = yacut::editor::YACutEditor::create(std::move(cfg));
  ASSERT_TRUE(ed_res.has_value());
  auto& ed = *ed_res.value();

  // 1) 正放：1000ms 的 Lottie 放在 2000ms 时间线上，超过 1000ms 应返回透明/清屏黑底，不定格尾帧。
  const std::string forward_draft = R"json({
    "version": 1,
    "canvas": {"width": 128, "height": 64},
    "assets": [{"id": "lot1", "path": "box.json"}],
    "tracks": [
      {
        "id": "v1",
        "kind": "video",
        "clips": [
          {
            "id": "c1",
            "type": "video",
            "asset": "lot1",
            "layer": 0,
            "timeline": {"start": 0, "end": 2000},
            "source": {"in": 0}
          }
        ]
      }
    ]
  })json";
  ASSERT_TRUE(ed.load(forward_draft).ok());
  ASSERT_TRUE(ed.attach_grabber().ok());

  auto px = [](const yacut::editor::GrabbedFrame& f, std::uint32_t x, std::uint32_t y) {
    return f.pixels.data() + static_cast<std::size_t>(y) * f.stride + x * 4U;
  };

  auto g_in = ed.grabber().grab(std::chrono::milliseconds(900));
  ASSERT_TRUE(g_in.has_value());
  EXPECT_TRUE(px(g_in.value(), 104, 32)[2] > 200U);

  auto g_eos = ed.grabber().grab(std::chrono::milliseconds(1200));
  ASSERT_TRUE(g_eos.has_value());
  EXPECT_TRUE(px(g_eos.value(), 104, 32)[2] < 10U);
  EXPECT_TRUE(px(g_eos.value(), 24, 32)[2] < 10U);

  // 2) 倒放（语义 A）：source.in=500ms，timeline=[0, 1000)；t=100ms 对应 400ms 可见，t=700ms 对应 -200ms 越界透明。
  const std::string reverse_draft = R"json({
    "version": 1,
    "canvas": {"width": 128, "height": 64},
    "assets": [{"id": "lot1", "path": "box.json"}],
    "tracks": [
      {
        "id": "v1",
        "kind": "video",
        "clips": [
          {
            "id": "c1",
            "type": "video",
            "asset": "lot1",
            "layer": 0,
            "reversed": true,
            "timeline": {"start": 0, "end": 1000},
            "source": {"in": 500}
          }
        ]
      }
    ]
  })json";
  ASSERT_TRUE(ed.load(reverse_draft).ok());

  auto g_rev_in = ed.grabber().grab(std::chrono::milliseconds(450));
  ASSERT_TRUE(g_rev_in.has_value());
  EXPECT_TRUE(px(g_rev_in.value(), 24, 32)[2] > 200U);

  auto g_rev_eos = ed.grabber().grab(std::chrono::milliseconds(700));
  ASSERT_TRUE(g_rev_eos.has_value());
  EXPECT_TRUE(px(g_rev_eos.value(), 24, 32)[2] < 10U);
  EXPECT_TRUE(px(g_rev_eos.value(), 104, 32)[2] < 10U);
}
