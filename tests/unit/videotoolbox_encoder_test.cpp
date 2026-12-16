// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/apple/videotoolbox_encoder.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "support/test_framework.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/core/runtime/clock_source.hpp"
#include "yacut/draft/draft_loader.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/exporter.hpp"
#include "yacut/editor/media_probe.hpp"
#include "yacut/ffmpeg/media_stream_reader.hpp"
#include "yacut/ffmpeg/muxer.hpp"
#include "yacut/ffmpeg/soft_video_decoder.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/platform/apple/apple_backends.hpp"

namespace {

using yacut::core::BufferHandle;
using yacut::core::BufferTraits;
using yacut::core::ErrorCode;
using yacut::core::Expected;
using yacut::core::FixedIntervalClock;
using yacut::core::FrameBufferPool;
using yacut::core::FrameRef;
using yacut::core::SourceId;
using yacut::core::Status;
using yacut::core::VideoToken;
using yacut::core::sync_wait;
using yacut::editor::EditorConfig;
using yacut::editor::ExportConfig;
using yacut::editor::ExportState;
using yacut::editor::YACutEditor;
using yacut::ffmpeg::ContainerInfo;
using yacut::ffmpeg::EncodedPacket;
using yacut::ffmpeg::FFmpegSoftVideoDecoder;
using yacut::ffmpeg::MediaStreamReader;
using yacut::ffmpeg::Muxer;
using yacut::ffmpeg::StreamKind;
using yacut::hal::BitDepth;
using yacut::hal::ColorInfo;
using yacut::hal::ColorPrimaries;
using yacut::hal::ColorRange;
using yacut::hal::GpuTexture;
using yacut::hal::MatrixCoefficients;
using yacut::hal::MuxOptions;
using yacut::hal::PixelFormat;
using yacut::hal::StreamParams;
using yacut::hal::TextureKind;
using yacut::hal::TransferFunction;
using yacut::hal::VideoCodec;
using yacut::hal::VideoEncoderConfig;
using yacut::hal::VideoProfile;
using yacut::hal::VideoQualityPreset;
using yacut::hal::VideoRateControlMode;
using yacut::platform::apple::VideoToolboxVideoEncoder;

struct VtTestTexture : GpuTexture {
  std::vector<std::uint8_t> pixels;
};

struct VtPatternPool {
  VtPatternPool(std::uint32_t width, std::uint32_t height, PixelFormat format)
      : width_(width), height_(height), format_(format), pool_(make_traits(width, height, format), 2) {}

  FrameRef next(std::uint32_t frame_index) {
    BufferHandle handle = pool_.acquire();
    auto* tex = yacut::hal::texture_storage_cast<VtTestTexture>(handle.data());
    if (format_ == PixelFormat::nv12) {
      const std::size_t y_size = static_cast<std::size_t>(width_) * height_;
      for (std::uint32_t y = 0; y < height_; ++y) {
        for (std::uint32_t x = 0; x < width_; ++x) {
          tex->pixels[static_cast<std::size_t>(y) * width_ + x] =
              static_cast<std::uint8_t>(16 + ((x + y + frame_index * 9) % 210));
        }
      }
      const std::size_t uv_size = static_cast<std::size_t>((width_ + 1U) / 2U) * 2U *
                                  static_cast<std::size_t>((height_ + 1U) / 2U);
      for (std::size_t i = 0; i < uv_size; ++i) {
        tex->pixels[y_size + i] = static_cast<std::uint8_t>(128 + ((i + frame_index * 5) % 32) - 16);
      }
    } else {
      for (std::uint32_t y = 0; y < height_; ++y) {
        for (std::uint32_t x = 0; x < width_; ++x) {
          const std::size_t off = (static_cast<std::size_t>(y) * width_ + x) * 4U;
          tex->pixels[off + 0] = static_cast<std::uint8_t>((x * 3 + frame_index * 11) & 0xFF);
          tex->pixels[off + 1] = static_cast<std::uint8_t>((y * 5 + frame_index * 7) & 0xFF);
          tex->pixels[off + 2] = static_cast<std::uint8_t>(((x ^ y) + frame_index * 13) & 0xFF);
          tex->pixels[off + 3] = 255;
        }
      }
    }
    return FrameRef(std::move(handle));
  }

 private:
  static BufferTraits make_traits(std::uint32_t width, std::uint32_t height, PixelFormat format) {
    BufferTraits traits;
    traits.create = [width, height, format]() -> void* {
      auto* tex = new VtTestTexture{};
      if (format == PixelFormat::nv12) {
        const std::size_t y_size = static_cast<std::size_t>(width) * height;
        const std::size_t uv_size = static_cast<std::size_t>((width + 1U) / 2U) * 2U *
                                    static_cast<std::size_t>((height + 1U) / 2U);
        tex->pixels.resize(y_size + uv_size);
      } else {
        tex->pixels.resize(static_cast<std::size_t>(width) * height * 4U);
      }
      tex->native_texture = tex->pixels.data();
      tex->width = width;
      tex->height = height;
      tex->format = format;
      tex->kind = TextureKind::cpu_buffer;
      return yacut::hal::to_texture_payload(tex);
    };
    traits.destroy = [](void* ptr) {
      delete yacut::hal::texture_storage_cast<VtTestTexture>(ptr);
    };
    return traits;
  }

  std::uint32_t width_;
  std::uint32_t height_;
  PixelFormat format_;
  FrameBufferPool pool_;
};

std::filesystem::path vt_temp_path(const std::string& name) {
  const std::filesystem::path dir =
      std::filesystem::temp_directory_path() / "yacut_vt_encoder_tests";
  std::filesystem::create_directories(dir);
  const std::filesystem::path path = dir / name;
  std::error_code ec;
  std::filesystem::remove(path, ec);
  return path;
}

std::size_t decode_and_verify_mp4(const std::filesystem::path& path, std::uint32_t& out_w,
                                  std::uint32_t& out_h, bool& out_mono) {
  MediaStreamReader reader;
  auto info = reader.open(path.string());
  if (!info) {
    return 0;
  }
  const yacut::ffmpeg::StreamInfo* video = nullptr;
  for (const auto& s : info.value().streams) {
    if (s.kind == StreamKind::video) {
      video = &s;
      break;
    }
  }
  if (video == nullptr) {
    return 0;
  }

  FFmpegSoftVideoDecoder decoder;
  yacut::hal::DecoderConfig dec_cfg;
  dec_cfg.selected_capabilities = decoder.query_capabilities();
  dec_cfg.selected_capabilities.codec = video->video.codec_name;
  dec_cfg.width = video->video.width;
  dec_cfg.height = video->video.height;
  dec_cfg.parameter_sets = video->video.parameter_sets;
  dec_cfg.extradata = video->video.extradata;
  if (!decoder.configure(dec_cfg).ok()) {
    return 0;
  }

  std::size_t count = 0;
  std::chrono::nanoseconds prev_pts{-1};
  out_mono = true;
  VideoToken token;

  auto drain = [&]() {
    for (;;) {
      auto decoded = sync_wait(decoder.retrieve(token));
      if (!decoded) {
        break;
      }
      out_w = decoded.value().width;
      out_h = decoded.value().height;
      if (count > 0 && decoded.value().pts <= prev_pts) {
        out_mono = false;
      }
      prev_pts = decoded.value().pts;
      ++count;
    }
  };

  for (;;) {
    auto pkt = sync_wait(reader.next_packet(StreamKind::video));
    if (!pkt) {
      if (pkt.error() == ErrorCode::container_eof) {
        (void)decoder.signal_end_of_stream();
        drain();
      }
      break;
    }
    if (decoder.submit_packet(pkt.value()).ok()) {
      drain();
    }
  }
  return count;
}

class VtSimpleOpener final : public yacut::draft::AssetOpener {
 public:
  Expected<SourceId> open(std::string_view, std::string_view) override {
    return SourceId{++next_};
  }

 private:
  std::uint64_t next_ = 0;
};

}  // namespace

TEST(VideoToolboxEncoder, H264AndHevcRoundTripWithBgraAndNv12Inputs) {
  struct Case {
    VideoCodec codec;
    PixelFormat input_fmt;
    int max_b_frames;
    const char* name;
  };
  const Case cases[] = {
      {VideoCodec::h264, PixelFormat::bgra8, 2, "vt_h264_bgra_bframes.mp4"},
      {VideoCodec::h264, PixelFormat::nv12, 0, "vt_h264_nv12_nob.mp4"},
      {VideoCodec::hevc, PixelFormat::nv12, 2, "vt_hevc_nv12_bframes.mp4"},
  };

  for (const Case& c : cases) {
    VideoToolboxVideoEncoder encoder;
    VideoEncoderConfig cfg;
    cfg.codec = c.codec;
    cfg.width = 320;
    cfg.height = 180;
    cfg.fps_numerator = 30;
    cfg.fps_denominator = 1;
    cfg.rate_control = VideoRateControlMode::preset_auto;
    cfg.quality_preset = VideoQualityPreset::high;
    cfg.max_b_frames = c.max_b_frames;
    cfg.input_color = ColorInfo{ColorPrimaries::bt709, TransferFunction::sdr,
                                MatrixCoefficients::bt709, ColorRange::limited, BitDepth::bit8};

    ASSERT_TRUE(encoder.configure(cfg).ok());
    EXPECT_TRUE(encoder.using_hardware_encoder());
    EXPECT_FALSE(encoder.backend_name().empty());
    const auto params = encoder.stream_params();
    EXPECT_FALSE(params.parameter_sets.empty());

    VtPatternPool pool(cfg.width, cfg.height, c.input_fmt);
    const FixedIntervalClock clock(yacut::core::RationalFps{30, 1});
    constexpr std::uint32_t kFrames = 15;
    std::vector<EncodedPacket> packets;

    for (std::uint32_t i = 0; i < kFrames; ++i) {
      FrameRef frame = pool.next(i);
      ASSERT_TRUE(encoder.submit_frame(frame, clock.timestamp(i)).ok());
      for (;;) {
        auto pkt = sync_wait(encoder.retrieve_packet());
        if (!pkt) {
          break;
        }
        packets.push_back(std::move(pkt).value());
      }
    }
    ASSERT_TRUE(encoder.flush().ok());
    for (;;) {
      auto pkt = sync_wait(encoder.retrieve_packet());
      if (!pkt) {
        break;
      }
      packets.push_back(std::move(pkt).value());
    }
    ASSERT_EQ(packets.size(), std::size_t{kFrames});

    const std::filesystem::path out_path = vt_temp_path(c.name);
    Muxer mux;
    StreamParams stream;
    stream.kind = StreamKind::video;
    stream.video = encoder.stream_params();
    MuxOptions opts;
    opts.fast_start = true;
    ASSERT_TRUE(
        mux.open(out_path.string(), "mp4", std::span<const StreamParams>(&stream, 1), opts).ok());
    ASSERT_TRUE(mux.write_header().ok());
    for (const EncodedPacket& pkt : packets) {
      ASSERT_TRUE(mux.submit_packet(pkt).ok());
    }
    ASSERT_TRUE(mux.write_trailer().ok());
    mux.close();

    std::uint32_t dec_w = 0;
    std::uint32_t dec_h = 0;
    bool mono = false;
    const std::size_t decoded = decode_and_verify_mp4(out_path, dec_w, dec_h, mono);
    EXPECT_EQ(decoded, std::size_t{kFrames});
    EXPECT_EQ(dec_w, std::uint32_t{320});
    EXPECT_EQ(dec_h, std::uint32_t{180});
    EXPECT_TRUE(mono);

    std::error_code ec;
    std::filesystem::remove(out_path, ec);
  }
}

TEST(VideoToolboxEncoder, Hevc10BitMain10RoundTrip) {
  VideoToolboxVideoEncoder encoder;
  VideoEncoderConfig cfg;
  cfg.codec = VideoCodec::hevc;
  cfg.profile = VideoProfile::hevc_main10;
  cfg.width = 320;
  cfg.height = 180;
  cfg.fps_numerator = 30;
  cfg.fps_denominator = 1;
  cfg.max_b_frames = 0;
  cfg.input_color = ColorInfo{ColorPrimaries::bt2020, TransferFunction::pq,
                              MatrixCoefficients::bt2020_ncl, ColorRange::limited, BitDepth::bit10};

  ASSERT_TRUE(encoder.configure(cfg).ok());
  EXPECT_EQ(encoder.backend_name(), std::string_view("apple-videotoolbox-hevc"));
  EXPECT_FALSE(encoder.stream_params().parameter_sets.empty());

  VtPatternPool pool(cfg.width, cfg.height, PixelFormat::bgra8);
  const FixedIntervalClock clock(yacut::core::RationalFps{30, 1});
  constexpr std::uint32_t kFrames = 8;
  std::vector<EncodedPacket> packets;

  for (std::uint32_t i = 0; i < kFrames; ++i) {
    ASSERT_TRUE(encoder.submit_frame(pool.next(i), clock.timestamp(i)).ok());
  }
  ASSERT_TRUE(encoder.flush().ok());
  for (;;) {
    auto pkt = sync_wait(encoder.retrieve_packet());
    if (!pkt) {
      break;
    }
    packets.push_back(std::move(pkt).value());
  }
  ASSERT_EQ(packets.size(), std::size_t{kFrames});

  const std::filesystem::path out_path = vt_temp_path("vt_hevc_main10.mp4");
  Muxer mux;
  StreamParams stream;
  stream.kind = StreamKind::video;
  stream.video = encoder.stream_params();
  ASSERT_TRUE(mux.open(out_path.string(), "mp4", std::span<const StreamParams>(&stream, 1)).ok());
  ASSERT_TRUE(mux.write_header().ok());
  for (const EncodedPacket& pkt : packets) {
    ASSERT_TRUE(mux.submit_packet(pkt).ok());
  }
  ASSERT_TRUE(mux.write_trailer().ok());
  mux.close();

  const auto probed = yacut::editor::probe_media(out_path.string());
  ASSERT_TRUE(probed.has_value());
  ASSERT_TRUE(probed.value().has_video());
  EXPECT_EQ(probed.value().video->codec_name, std::string("hevc"));
  EXPECT_EQ(probed.value().video->color.bit_depth, BitDepth::bit10);

  std::error_code ec;
  std::filesystem::remove(out_path, ec);
}

TEST(VideoToolboxEncoder, ExporterAutoSelectsHardwareAndFallsBackForAv1) {
  const std::filesystem::path bgm =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests/fixtures/audio/bgm-11s.m4a";
  if (!std::filesystem::exists(bgm)) {
    return;
  }

  auto opener = std::make_shared<VtSimpleOpener>();
  auto created = YACutEditor::create(EditorConfig{bgm.parent_path().string(), opener});
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(yacut::platform::apple::register_apple_backends(editor.backends()).ok());

  const std::string draft =
      R"json({"version":1,"canvas":{"width":320,"height":180},"assets":[{"id":"a1","path":"bgm-11s.m4a"}],"tracks":[{"id":"au1","kind":"audio","clips":[{"id":"c1","type":"audio","asset":"a1","timeline":{"start":0,"end":300},"source":{"in":0,"out":300}}]}]})json";
  ASSERT_TRUE(editor.load(draft).ok());

  std::error_code ec;

  // 1) H.264 自动优先选中 Apple VideoToolbox 硬件编码器。
  const std::filesystem::path h264_out = vt_temp_path("exporter_vt_h264.mp4");
  {
    ExportConfig cfg{};
    cfg.output_path = h264_out.string();
    cfg.container.format = "mp4";
    cfg.video.enabled = true;
    cfg.video.codec = VideoCodec::h264;
    cfg.audio.enabled = true;
    cfg.audio.codec = yacut::editor::AudioExportCodec::aac_lc;
    cfg.export_in = std::chrono::milliseconds(0);
    cfg.export_out = std::chrono::milliseconds(300);

    ASSERT_TRUE(editor.attach_exporter(cfg).ok());
    ASSERT_TRUE(editor.exporter().start().ok());
    ASSERT_TRUE(editor.exporter().wait().ok());
    EXPECT_EQ(editor.exporter().snapshot().state, ExportState::completed);
    EXPECT_EQ(editor.exporter().snapshot().active_video_backend,
              std::string("apple-videotoolbox-h264"));
    ASSERT_TRUE(editor.detach_target().ok());
  }
  std::filesystem::remove(h264_out, ec);

  // 2) HEVC 自动选中 Apple VideoToolbox 硬件编码器。
  const std::filesystem::path hevc_out = vt_temp_path("exporter_vt_hevc.mp4");
  {
    ExportConfig cfg{};
    cfg.output_path = hevc_out.string();
    cfg.container.format = "mp4";
    cfg.video.enabled = true;
    cfg.video.codec = VideoCodec::hevc;
    cfg.audio.enabled = false;
    cfg.export_in = std::chrono::milliseconds(0);
    cfg.export_out = std::chrono::milliseconds(300);

    ASSERT_TRUE(editor.attach_exporter(cfg).ok());
    ASSERT_TRUE(editor.exporter().start().ok());
    ASSERT_TRUE(editor.exporter().wait().ok());
    EXPECT_EQ(editor.exporter().snapshot().state, ExportState::completed);
    EXPECT_EQ(editor.exporter().snapshot().active_video_backend,
              std::string("apple-videotoolbox-hevc"));
    ASSERT_TRUE(editor.detach_target().ok());
  }
  std::filesystem::remove(hevc_out, ec);

  // 3) AV1：M3+ 走 VideoToolbox 硬编，否则自动回落 SVT-AV1 软编。
  const std::filesystem::path av1_out = vt_temp_path("exporter_vt_or_svt_av1.mp4");
  {
    ExportConfig cfg{};
    cfg.output_path = av1_out.string();
    cfg.container.format = "mp4";
    cfg.video.enabled = true;
    cfg.video.codec = VideoCodec::av1;
    cfg.video.speed_preset = yacut::hal::EncoderSpeedPreset::fast;
    cfg.audio.enabled = false;
    cfg.export_in = std::chrono::milliseconds(0);
    cfg.export_out = std::chrono::milliseconds(250);

    ASSERT_TRUE(editor.attach_exporter(cfg).ok());
    ASSERT_TRUE(editor.exporter().start().ok());
    ASSERT_TRUE(editor.exporter().wait().ok());
    EXPECT_EQ(editor.exporter().snapshot().state, ExportState::completed);
    const std::string& vb = editor.exporter().snapshot().active_video_backend;
    EXPECT_TRUE(vb == "apple-videotoolbox-av1" || vb == "ffmpeg-libsvtav1" ||
                vb == "ffmpeg-libaom-av1");
    ASSERT_TRUE(editor.detach_target().ok());
  }
  std::filesystem::remove(av1_out, ec);

  // 4) ProRes 422 MOV：自动选中 Apple VideoToolbox ProRes 编码器。
  const std::filesystem::path prores_out = vt_temp_path("exporter_vt_prores.mov");
  {
    ExportConfig cfg{};
    cfg.output_path = prores_out.string();
    cfg.container.format = "mov";
    cfg.video.enabled = true;
    cfg.video.codec = VideoCodec::prores;
    cfg.video.profile = VideoProfile::prores_422;
    cfg.audio.enabled = true;
    cfg.audio.codec = yacut::editor::AudioExportCodec::pcm_s16le;
    cfg.export_in = std::chrono::milliseconds(0);
    cfg.export_out = std::chrono::milliseconds(250);

    ASSERT_TRUE(editor.attach_exporter(cfg).ok());
    ASSERT_TRUE(editor.exporter().start().ok());
    ASSERT_TRUE(editor.exporter().wait().ok());
    EXPECT_EQ(editor.exporter().snapshot().state, ExportState::completed);
    EXPECT_EQ(editor.exporter().snapshot().active_video_backend,
              std::string("apple-videotoolbox-prores"));
    ASSERT_TRUE(editor.detach_target().ok());

    const auto probed = yacut::editor::probe_media(prores_out.string());
    ASSERT_TRUE(probed.has_value());
    ASSERT_TRUE(probed.value().has_video());
    EXPECT_EQ(probed.value().video->codec_name, std::string("prores"));
    EXPECT_EQ(probed.value().video->color.bit_depth, BitDepth::bit10);
  }
  std::filesystem::remove(prores_out, ec);

  // 5) WebM (VP9 + Opus)：VideoToolbox 无 VP9 编码器，自动回落 libvpx-vp9 + AudioToolbox/libopus。
  const std::filesystem::path webm_out = vt_temp_path("exporter_vt_fallback_vp9.webm");
  {
    ExportConfig cfg{};
    cfg.output_path = webm_out.string();
    cfg.container.format = "webm";
    cfg.video.enabled = true;
    cfg.video.codec = VideoCodec::vp9;
    cfg.video.speed_preset = yacut::hal::EncoderSpeedPreset::fast;
    cfg.audio.enabled = true;
    cfg.audio.codec = yacut::editor::AudioExportCodec::opus;
    cfg.export_in = std::chrono::milliseconds(0);
    cfg.export_out = std::chrono::milliseconds(250);

    ASSERT_TRUE(editor.attach_exporter(cfg).ok());
    ASSERT_TRUE(editor.exporter().start().ok());
    ASSERT_TRUE(editor.exporter().wait().ok());
    EXPECT_EQ(editor.exporter().snapshot().state, ExportState::completed);
    EXPECT_EQ(editor.exporter().snapshot().active_video_backend,
              std::string("ffmpeg-libvpx-vp9"));
    ASSERT_TRUE(editor.detach_target().ok());

    const auto probed = yacut::editor::probe_media(webm_out.string());
    ASSERT_TRUE(probed.has_value());
    ASSERT_TRUE(probed.value().has_video());
    EXPECT_EQ(probed.value().video->codec_name, std::string("vp9"));
    ASSERT_TRUE(probed.value().has_audio());
    EXPECT_EQ(probed.value().audio->codec_name, std::string("opus"));
  }
  std::filesystem::remove(webm_out, ec);
  ASSERT_TRUE(editor.release_resources().ok());
}

TEST(VideoToolboxEncoder, ProRes422AndHqRoundTrip) {
  for (const VideoProfile prof : {VideoProfile::prores_422, VideoProfile::prores_422_hq}) {
    VideoToolboxVideoEncoder encoder;
    VideoEncoderConfig cfg;
    cfg.codec = VideoCodec::prores;
    cfg.profile = prof;
    cfg.width = 320;
    cfg.height = 180;
    cfg.fps_numerator = 30;
    cfg.fps_denominator = 1;
    cfg.input_color = ColorInfo{ColorPrimaries::bt709, TransferFunction::sdr,
                                MatrixCoefficients::bt709, ColorRange::limited, BitDepth::bit10};

    ASSERT_TRUE(encoder.configure(cfg).ok());
    EXPECT_EQ(encoder.backend_name(), std::string_view("apple-videotoolbox-prores"));

    VtPatternPool pool(cfg.width, cfg.height, PixelFormat::bgra8);
    const FixedIntervalClock clock(yacut::core::RationalFps{30, 1});
    constexpr std::uint32_t kFrames = 6;
    std::vector<EncodedPacket> packets;

    for (std::uint32_t i = 0; i < kFrames; ++i) {
      ASSERT_TRUE(encoder.submit_frame(pool.next(i), clock.timestamp(i)).ok());
    }
    ASSERT_TRUE(encoder.flush().ok());
    for (;;) {
      auto pkt = sync_wait(encoder.retrieve_packet());
      if (!pkt) {
        break;
      }
      packets.push_back(std::move(pkt).value());
    }
    ASSERT_EQ(packets.size(), std::size_t{kFrames});

    const std::filesystem::path mov =
        vt_temp_path(prof == VideoProfile::prores_422 ? "vt_prores422.mov" : "vt_prores422hq.mov");
    Muxer mux;
    StreamParams stream;
    stream.kind = StreamKind::video;
    stream.video = encoder.stream_params();
    ASSERT_TRUE(mux.open(mov.string(), "mov", std::span<const StreamParams>(&stream, 1)).ok());
    ASSERT_TRUE(mux.write_header().ok());
    for (const EncodedPacket& pkt : packets) {
      ASSERT_TRUE(mux.submit_packet(pkt).ok());
    }
    ASSERT_TRUE(mux.write_trailer().ok());
    mux.close();

    std::uint32_t dec_w = 0;
    std::uint32_t dec_h = 0;
    bool mono = false;
    const std::size_t decoded = decode_and_verify_mp4(mov, dec_w, dec_h, mono);
    EXPECT_EQ(decoded, std::size_t{kFrames});
    EXPECT_EQ(dec_w, std::uint32_t{320});
    EXPECT_EQ(dec_h, std::uint32_t{180});
    EXPECT_TRUE(mono);

    std::error_code ec;
    std::filesystem::remove(mov, ec);
  }
}
