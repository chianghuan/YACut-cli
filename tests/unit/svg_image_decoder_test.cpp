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
#include "yacut/pipeline/svg_image_decoder.hpp"

namespace {

struct TempSvgDir {
  std::filesystem::path path;
  explicit TempSvgDir(std::string_view tag) {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    path = std::filesystem::temp_directory_path() /
           ("yacut_svg_" + std::string(tag) + "_" + std::to_string(stamp));
    std::filesystem::create_directories(path);
  }
  ~TempSvgDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

std::filesystem::path write_text_file(const std::filesystem::path& file, std::string_view text) {
  std::ofstream out(file, std::ios::binary | std::ios::trunc);
  out.write(text.data(), static_cast<std::streamsize>(text.size()));
  return file;
}

class LocalAssetOpener final : public yacut::draft::AssetOpener {
 public:
  yacut::core::Expected<yacut::core::SourceId> open(std::string_view,
                                                    std::string_view path) override {
    std::error_code ec;
    const std::u8string u8(path.begin(), path.end());
    if (!std::filesystem::is_regular_file(std::filesystem::path(u8), ec) || ec) {
      return yacut::core::ErrorCode::container_open_failed;
    }
    return yacut::core::SourceId{++next_};
  }

 private:
  std::uint64_t next_ = 0;
};

}  // namespace

TEST(SvgImageDecoder, DecodesShapesAlphaAndStraightBgra8) {
  TempSvgDir dir("shapes");
  const std::filesystem::path svg_path = write_text_file(
      dir.path / "badge.svg",
      R"svg(<?xml version="1.0" encoding="UTF-8"?>
<svg xmlns="http://www.w3.org/2000/svg" width="120" height="60" viewBox="0 0 120 60">
  <rect x="0" y="0" width="40" height="60" fill="#FF0000"/>
  <rect x="40" y="0" width="40" height="60" fill="#0000FF" fill-opacity="0.5"/>
</svg>)svg");

  yacut::pipeline::SvgImageDecoder decoder;
  auto res = decoder.decode_file(svg_path.string());
  ASSERT_TRUE(res.has_value());
  const yacut::hal::DecodedImage& img = res.value();
  EXPECT_EQ(img.width, 120U);
  EXPECT_EQ(img.height, 60U);
  EXPECT_EQ(img.stride, 120U * 4U);
  EXPECT_EQ(img.format, yacut::hal::PixelFormat::bgra8);
  EXPECT_EQ(img.color.transfer, yacut::hal::TransferFunction::srgb);
  EXPECT_EQ(img.color.alpha, yacut::hal::AlphaMode::straight);
  ASSERT_TRUE(img.frame.valid());

  const auto* px = static_cast<const std::uint8_t*>(img.frame.payload());
  auto pixel_at = [&](std::uint32_t x, std::uint32_t y) {
    return px + static_cast<std::size_t>(y) * img.stride + static_cast<std::size_t>(x) * 4U;
  };

  // 左区 (20, 30)：纯红不透明 -> BGRA = (0, 0, 255, 255)
  const std::uint8_t* p_red = pixel_at(20, 30);
  EXPECT_EQ(p_red[0], 0U);
  EXPECT_EQ(p_red[1], 0U);
  EXPECT_EQ(p_red[2], 255U);
  EXPECT_EQ(p_red[3], 255U);

  // 中区 (60, 30)：半透明纯蓝 -> 直通 BGRA ≈ (255, 0, 0, 128)
  const std::uint8_t* p_blue = pixel_at(60, 30);
  EXPECT_TRUE(p_blue[0] >= 250U);
  EXPECT_EQ(p_blue[1], 0U);
  EXPECT_EQ(p_blue[2], 0U);
  EXPECT_TRUE(p_blue[3] >= 125U && p_blue[3] <= 130U);

  // 右区 (100, 30)：完全透明 -> BGRA = (0, 0, 0, 0)
  const std::uint8_t* p_empty = pixel_at(100, 30);
  EXPECT_EQ(p_empty[0], 0U);
  EXPECT_EQ(p_empty[1], 0U);
  EXPECT_EQ(p_empty[2], 0U);
  EXPECT_EQ(p_empty[3], 0U);
}

TEST(SvgImageDecoder, RespectsMaxDimensionsAndPreservesAspectRatio) {
  TempSvgDir dir("scale");
  const std::filesystem::path svg_path = write_text_file(
      dir.path / "wide.svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="400" height="200">
  <rect width="400" height="200" fill="#00FF00"/>
</svg>)svg");

  yacut::pipeline::SvgImageDecoder decoder;
  yacut::hal::ImageDecodeOptions opts;
  opts.max_width = 100;
  opts.max_height = 100;
  auto res = decoder.decode_file(svg_path.string(), opts);
  ASSERT_TRUE(res.has_value());
  EXPECT_EQ(res.value().width, 100U);
  EXPECT_EQ(res.value().height, 50U);
}

TEST(SvgImageDecoder, RejectsNonSvgAndMalformedInputCleanly) {
  TempSvgDir dir("invalid");
  yacut::pipeline::SvgImageDecoder decoder;

  // 不存在的文件
  auto missing = decoder.decode_file((dir.path / "nope.svg").string());
  EXPECT_FALSE(missing.has_value());

  // 非 SVG 二进制文件（如伪造 PNG 头）
  const std::filesystem::path bin_path =
      write_text_file(dir.path / "fake.png", "\x89PNG\r\n\x1a\nnot_an_svg");
  auto non_svg = decoder.decode_file(bin_path.string());
  EXPECT_FALSE(non_svg.has_value());
  EXPECT_EQ(non_svg.error(), yacut::core::ErrorCode::unsupported_format);

  // 空尺寸畸形 SVG
  const std::filesystem::path bad_svg =
      write_text_file(dir.path / "zero.svg", R"svg(<svg width="0" height="0"></svg>)svg");
  auto bad = decoder.decode_file(bad_svg.string());
  EXPECT_FALSE(bad.has_value());
}

TEST(SvgImageDecoder, ProbeMediaReportsSvgImageMetadata) {
  TempSvgDir dir("probe");
  const std::filesystem::path svg_path = write_text_file(
      dir.path / "logo.svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="320" height="180">
  <circle cx="160" cy="90" r="60" fill="#33AAFF"/>
</svg>)svg");

  auto probed = yacut::editor::probe_media(svg_path.string());
  ASSERT_TRUE(probed.has_value());
  EXPECT_EQ(probed.value().kind, yacut::editor::MediaKind::image);
  EXPECT_EQ(probed.value().container_format, "svg");
  EXPECT_EQ(probed.value().width, 320U);
  EXPECT_EQ(probed.value().height, 180U);
  ASSERT_TRUE(probed.value().video.has_value());
  EXPECT_EQ(probed.value().video->codec_name, "svg");
  EXPECT_TRUE(probed.value().video->has_alpha);
}

TEST(SvgImageDecoder, EditorDraftRendersSvgOverlayEndToEnd) {
  TempSvgDir dir("editor_e2e");
  const std::filesystem::path svg_path = write_text_file(
      dir.path / "overlay.svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="160" height="90">
  <rect width="160" height="90" fill="#00CC44"/>
</svg>)svg");

  const std::string draft_json = R"json({
    "version": 1,
    "canvas": { "width": 160, "height": 90 },
    "assets": [
      { "id": "svg1", "path": "overlay.svg" }
    ],
    "tracks": [
      {
        "id": "v1",
        "kind": "video",
        "clips": [
          {
            "id": "c1",
            "type": "image",
            "asset": "svg1",
            "layer": 0,
            "timeline": { "start": 0, "end": 1000 }
          }
        ]
      }
    ]
  })json";

  yacut::editor::EditorConfig cfg;
  cfg.resource_root = dir.path.string();
  cfg.asset_opener = std::make_shared<LocalAssetOpener>();
  cfg.prefer_gpu = false;
  auto created = yacut::editor::YACutEditor::create(std::move(cfg));
  ASSERT_TRUE(created.has_value());
  auto& editor = *created.value();
  ASSERT_TRUE(editor.load(draft_json).ok());
  ASSERT_TRUE(editor.retarget_to_grabber().ok());

  auto grabbed = editor.grabber().grab(std::chrono::milliseconds(500));
  ASSERT_TRUE(grabbed.has_value());
  EXPECT_EQ(grabbed.value().width, 160U);
  EXPECT_EQ(grabbed.value().height, 90U);
  ASSERT_TRUE(grabbed.value().pixels.size() >= 160U * 90U * 4U);

  // 中心像素应为绿色（#00CC44 经 sRGB -> Linear -> BT.709 SDR 映射，BGRA ≈ (54, 198, 0, 255)）
  const std::size_t off = (45U * 160U + 80U) * 4U;
  const auto& buf = grabbed.value().pixels;
  EXPECT_TRUE(buf[off + 0] >= 48U && buf[off + 0] <= 80U);
  EXPECT_TRUE(buf[off + 1] >= 185U && buf[off + 1] <= 215U);
  EXPECT_TRUE(buf[off + 2] <= 10U);
  EXPECT_EQ(buf[off + 3], 255U);
}
