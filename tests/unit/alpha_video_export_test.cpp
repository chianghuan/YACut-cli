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
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/exporter.hpp"
#include "yacut/editor/media_probe.hpp"
#include "yacut/ffmpeg/media_stream_reader.hpp"
#include "yacut/ffmpeg/soft_video_decoder.hpp"
#include "yacut/ffmpeg/soft_video_encoder.hpp"
#include "yacut/hal/video_decoder.hpp"
#include "yacut/hal/video_encoder.hpp"

namespace {

struct TempAlphaDir {
  std::filesystem::path path;
  explicit TempAlphaDir(std::string_view tag) {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    path = std::filesystem::temp_directory_path() /
           ("yacut_alpha_export_" + std::string(tag) + "_" + std::to_string(stamp));
    std::filesystem::create_directories(path);
  }
  ~TempAlphaDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

std::filesystem::path write_text(const std::filesystem::path& file, std::string_view text) {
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

// 120x60 SVG：左 1/3 不透明红，中 1/3 50% 半透明纯蓝，右 1/3 全透明。
constexpr std::string_view kAlphaTriBandSvg = R"svg(<?xml version="1.0" encoding="UTF-8"?>
<svg xmlns="http://www.w3.org/2000/svg" width="120" height="60" viewBox="0 0 120 60">
  <rect x="0" y="0" width="40" height="60" fill="#FF0000"/>
  <rect x="40" y="0" width="40" height="60" fill="#0000FF" fill-opacity="0.5"/>
</svg>)svg";

struct DecodedAlphaSample {
  std::uint8_t left_alpha = 0;
  std::uint8_t mid_alpha = 0;
  std::uint8_t right_alpha = 255;
  yacut::hal::DecodedPixelFormat pix_fmt = yacut::hal::DecodedPixelFormat::yuv420p;
};

// 从导出的透明视频文件解出首帧并直接读取 Alpha 平面验证三区（不透明 / 半透明 / 全透明）。
yacut::core::Expected<DecodedAlphaSample> decode_first_frame_alpha(
    const std::filesystem::path& video_path) {
  yacut::ffmpeg::ReaderOptions ropts;
  ropts.subscribed_kinds = 1U << static_cast<unsigned>(yacut::hal::StreamKind::video);
  yacut::ffmpeg::MediaStreamReader reader(ropts);
  auto opened = reader.open(video_path.string());
  if (!opened) {
    return opened.error();
  }
  const yacut::ffmpeg::StreamInfo* vstream = nullptr;
  for (const auto& s : opened.value().streams) {
    if (s.kind == yacut::hal::StreamKind::video) {
      vstream = &s;
      break;
    }
  }
  if (vstream == nullptr) {
    return yacut::core::ErrorCode::container_open_failed;
  }

  yacut::ffmpeg::FFmpegSoftVideoDecoder dec;
  yacut::hal::DecoderConfig dcfg;
  dcfg.selected_capabilities.codec = vstream->video.codec_name;
  dcfg.width = vstream->video.width;
  dcfg.height = vstream->video.height;
  dcfg.fps_numerator = 30;
  dcfg.fps_denominator = 1;
  dcfg.bitstream_format = vstream->video.bitstream_format;
  dcfg.has_alpha = vstream->video.has_alpha;
  dcfg.codec_tag = vstream->video.codec_tag;
  dcfg.source_pixel_format = vstream->video.pixel_format_name;
  dcfg.output_color = vstream->video.color;
  dcfg.extradata = vstream->video.extradata;
  if (const auto st = dec.configure(dcfg); !st.ok()) {
    return st.error();
  }

  yacut::core::VideoToken tok;
  for (int i = 0; i < 32; ++i) {
    auto pkt = yacut::core::sync_wait(reader.next_packet(yacut::hal::StreamKind::video));
    if (!pkt) {
      static_cast<void>(dec.signal_end_of_stream());
    } else if (!dec.submit_packet(pkt.value()).ok()) {
      return yacut::core::ErrorCode::decode_failed;
    }
    auto fr = yacut::core::sync_wait(dec.retrieve(tok));
    if (fr && fr.value().frame.valid()) {
      const auto& df = fr.value();
      const auto* bytes = static_cast<const std::uint8_t*>(df.frame.payload());
      const std::uint32_t w = df.width;
      const std::uint32_t h = df.height;
      DecodedAlphaSample out;
      out.pix_fmt = df.pixel_format;
      if (df.pixel_format == yacut::hal::DecodedPixelFormat::yuva444p10le) {
        const auto* u16 = reinterpret_cast<const std::uint16_t*>(bytes);
        const std::size_t plane_samples = static_cast<std::size_t>(w) * h;
        const std::uint16_t* a_plane = u16 + plane_samples * 3U;
        auto sample_u8 = [&](std::uint32_t x, std::uint32_t y) -> std::uint8_t {
          const std::uint16_t v10 = a_plane[static_cast<std::size_t>(y) * w + x];
          return static_cast<std::uint8_t>((static_cast<std::uint32_t>(v10) * 255U + 511U) / 1023U);
        };
        out.left_alpha = sample_u8(20, 30);
        out.mid_alpha = sample_u8(60, 30);
        out.right_alpha = sample_u8(100, 30);
        return out;
      }
      if (df.pixel_format == yacut::hal::DecodedPixelFormat::yuva420p) {
        const std::size_t y_bytes = static_cast<std::size_t>(w) * h;
        const std::size_t c_bytes =
            static_cast<std::size_t>((w + 1U) / 2U) * ((h + 1U) / 2U);
        const std::uint8_t* a_plane = bytes + y_bytes + c_bytes * 2U;
        out.left_alpha = a_plane[30U * w + 20U];
        out.mid_alpha = a_plane[30U * w + 60U];
        out.right_alpha = a_plane[30U * w + 100U];
        return out;
      }
      return yacut::core::ErrorCode::unsupported_format;
    }
  }
  return yacut::core::ErrorCode::decode_failed;
}

yacut::core::Status run_alpha_export(const std::filesystem::path& dir,
                                     const std::filesystem::path& out_path,
                                     std::string format, yacut::hal::VideoCodec codec,
                                     yacut::hal::VideoProfile profile, bool preserve_alpha) {
  yacut::editor::EditorConfig cfg;
  cfg.resource_root = dir.string();
  cfg.asset_opener = std::make_shared<LocalAssetOpener>();
  cfg.prefer_gpu = false;
  auto ed_res = yacut::editor::YACutEditor::create(std::move(cfg));
  if (!ed_res) {
    return ed_res.error();
  }
  auto& ed = *ed_res.value();

  const std::string draft = R"json({
    "version": 1,
    "canvas": {"width": 120, "height": 60},
    "assets": [{"id": "svg1", "path": "tri.svg"}],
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
            "timeline": {"start": 0, "end": 200}
          }
        ]
      }
    ]
  })json";
  if (const auto st = ed.load(draft); !st.ok()) {
    return st;
  }

  yacut::editor::ExportConfig ecfg;
  ecfg.output_path = out_path.string();
  ecfg.container.format = std::move(format);
  ecfg.video.enabled = true;
  ecfg.video.codec = codec;
  ecfg.video.profile = profile;
  ecfg.video.preserve_alpha = preserve_alpha;
  ecfg.video.speed_preset = yacut::hal::EncoderSpeedPreset::fast;
  ecfg.audio.enabled = false;
  if (const auto st = ed.attach_exporter(std::move(ecfg)); !st.ok()) {
    return st;
  }
  if (const auto st = ed.exporter().start(); !st.ok()) {
    return st;
  }
  return ed.exporter().wait();
}

}  // namespace

TEST(AlphaVideoExport, SoftEncoderRejectsUnsupportedAlphaCodecs) {
  yacut::ffmpeg::FFmpegSoftVideoEncoder enc;
  yacut::hal::VideoEncoderConfig cfg;
  cfg.codec = yacut::hal::VideoCodec::h264;
  cfg.width = 64;
  cfg.height = 64;
  cfg.fps_numerator = 30;
  cfg.fps_denominator = 1;
  cfg.preserve_alpha = true;
  EXPECT_EQ(enc.configure(cfg).error(), yacut::core::ErrorCode::unsupported_format);

  cfg.codec = yacut::hal::VideoCodec::av1;
  EXPECT_EQ(enc.configure(cfg).error(), yacut::core::ErrorCode::unsupported_format);
}

TEST(AlphaVideoExport, ExportProRes4444And4444XqPreservesAlphaRoundTrip) {
  TempAlphaDir dir("prores");
  write_text(dir.path / "tri.svg", kAlphaTriBandSvg);

  for (const auto profile :
       {yacut::hal::VideoProfile::prores_4444, yacut::hal::VideoProfile::prores_4444_xq}) {
    const std::filesystem::path out_mov =
        dir.path / (profile == yacut::hal::VideoProfile::prores_4444 ? "out_4444.mov"
                                                                     : "out_4444xq.mov");
    ASSERT_TRUE(run_alpha_export(dir.path, out_mov, "mov", yacut::hal::VideoCodec::prores, profile,
                                 true)
                    .ok());

    auto probed = yacut::editor::probe_media(out_mov.string());
    ASSERT_TRUE(probed.has_value());
    ASSERT_TRUE(probed.value().video.has_value());
    EXPECT_TRUE(probed.value().video->has_alpha);

    auto sample = decode_first_frame_alpha(out_mov);
    ASSERT_TRUE(sample.has_value());
    EXPECT_EQ(sample.value().pix_fmt, yacut::hal::DecodedPixelFormat::yuva444p10le);
    EXPECT_TRUE(sample.value().left_alpha >= 245U);
    EXPECT_TRUE(sample.value().mid_alpha >= 115U && sample.value().mid_alpha <= 140U);
    EXPECT_TRUE(sample.value().right_alpha <= 10U);
  }
}

TEST(AlphaVideoExport, ExportWebmVp9AlphaPreservesAlphaRoundTrip) {
  TempAlphaDir dir("vp9");
  write_text(dir.path / "tri.svg", kAlphaTriBandSvg);

  const std::filesystem::path out_webm = dir.path / "out_alpha.webm";
  ASSERT_TRUE(run_alpha_export(dir.path, out_webm, "webm", yacut::hal::VideoCodec::vp9,
                               yacut::hal::VideoProfile::auto_select, true)
                  .ok());

  auto probed = yacut::editor::probe_media(out_webm.string());
  ASSERT_TRUE(probed.has_value());
  ASSERT_TRUE(probed.value().video.has_value());
  EXPECT_TRUE(probed.value().video->has_alpha);

  auto sample = decode_first_frame_alpha(out_webm);
  ASSERT_TRUE(sample.has_value());
  EXPECT_EQ(sample.value().pix_fmt, yacut::hal::DecodedPixelFormat::yuva420p);
  EXPECT_TRUE(sample.value().left_alpha >= 245U);
  EXPECT_TRUE(sample.value().mid_alpha >= 110U && sample.value().mid_alpha <= 145U);
  EXPECT_TRUE(sample.value().right_alpha <= 12U);
}
