// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/ffmpeg/soft_video_encoder.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/core/runtime/rational_fps.hpp"
#include "yacut/ffmpeg/audio_encoder.hpp"
#include "yacut/ffmpeg/hw_video_encoder.hpp"
#include "yacut/ffmpeg/media_stream_reader.hpp"
#include "yacut/ffmpeg/muxer.hpp"
#include "yacut/ffmpeg/soft_video_decoder.hpp"
#include "yacut/hal/renderer.hpp"
#include "support/test_framework.hpp"

extern "C" {
#include <libavformat/avformat.h>
}

namespace {

using yacut::core::BufferHandle;
using yacut::core::BufferTraits;
using yacut::core::ErrorCode;
using yacut::core::Expected;
using yacut::core::RationalFps;
using yacut::core::FrameBufferPool;
using yacut::core::FrameRef;
using yacut::core::Status;
using yacut::core::VideoToken;
using yacut::core::sync_wait;
using yacut::ffmpeg::ContainerInfo;
using yacut::ffmpeg::EncodedPacket;
using yacut::ffmpeg::FFmpegSoftVideoDecoder;
using yacut::ffmpeg::FFmpegSoftVideoEncoder;
using yacut::ffmpeg::MediaStreamReader;
using yacut::ffmpeg::Muxer;
using yacut::ffmpeg::StreamKind;
using yacut::hal::BitDepth;
using yacut::hal::ColorInfo;
using yacut::hal::ColorPrimaries;
using yacut::hal::ColorRange;
using yacut::hal::EncoderSpeedPreset;
using yacut::hal::GpuTexture;
using yacut::hal::MatrixCoefficients;
using yacut::hal::MuxOptions;
using yacut::hal::PixelFormat;
using yacut::hal::StreamParams;
using yacut::hal::TextureKind;
using yacut::hal::TransferFunction;
using yacut::hal::VideoCodec;
using yacut::hal::VideoEncoderConfig;
using yacut::hal::VideoQualityPreset;
using yacut::hal::VideoRateControlMode;

struct TestCpuTexture : GpuTexture {
  std::vector<std::uint8_t> pixels;
};

struct PatternFramePool {
  PatternFramePool(std::uint32_t width, std::uint32_t height,
                   PixelFormat format = PixelFormat::bgra8)
      : width_(width), height_(height), format_(format), pool_(make_traits(width, height, format), 2) {}

  FrameRef next(std::uint32_t frame_index) {
    BufferHandle handle = pool_.acquire();
    auto* tex = yacut::hal::texture_storage_cast<TestCpuTexture>(handle.data());
    for (std::uint32_t y = 0; y < height_; ++y) {
      for (std::uint32_t x = 0; x < width_; ++x) {
        const std::size_t off = (static_cast<std::size_t>(y) * width_ + x) * 4;
        // 含高频棋盘与运动条纹，确保不同画质档位下码率差异明显。
        const auto r = static_cast<std::uint8_t>((x * 3 + frame_index * 11) & 0xFF);
        const auto g = static_cast<std::uint8_t>((y * 5 + frame_index * 7) & 0xFF);
        const auto b = static_cast<std::uint8_t>((((x ^ y) + frame_index * 19)) & 0xFF);
        if (format_ == PixelFormat::bgra8) {
          tex->pixels[off + 0] = b;
          tex->pixels[off + 1] = g;
          tex->pixels[off + 2] = r;
          tex->pixels[off + 3] = 255;
        } else {
          tex->pixels[off + 0] = r;
          tex->pixels[off + 1] = g;
          tex->pixels[off + 2] = b;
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
      auto* tex = new TestCpuTexture{};
      tex->pixels.resize(static_cast<std::size_t>(width) * height * 4);
      tex->native_texture = tex->pixels.data();
      tex->width = width;
      tex->height = height;
      tex->format = format;
      tex->kind = TextureKind::cpu_buffer;
      return yacut::hal::to_texture_payload(tex);
    };
    traits.destroy = [](void* ptr) {
      delete yacut::hal::texture_storage_cast<TestCpuTexture>(ptr);
    };
    return traits;
  }

  std::uint32_t width_;
  std::uint32_t height_;
  PixelFormat format_;
  FrameBufferPool pool_;
};

std::filesystem::path temp_mp4_path(const std::string& name) {
  const std::filesystem::path dir =
      std::filesystem::temp_directory_path() / "yacut_soft_video_encoder_tests";
  std::filesystem::create_directories(dir);
  std::filesystem::path path = dir / name;
  std::error_code ec;
  std::filesystem::remove(path, ec);
  return path;
}

std::vector<EncodedPacket> encode_sequence(FFmpegSoftVideoEncoder& encoder, std::uint32_t width,
                                           std::uint32_t height, std::uint32_t frame_count,
                                           RationalFps clock) {
  PatternFramePool pool(width, height);
  std::vector<EncodedPacket> packets;
  for (std::uint32_t i = 0; i < frame_count; ++i) {
    FrameRef frame = pool.next(i);
    const Status submitted = encoder.submit_frame(frame, clock.timestamp(i));
    if (!submitted.ok()) {
      return {};
    }
    for (;;) {
      Expected<EncodedPacket> pkt = sync_wait(encoder.retrieve_packet());
      if (!pkt) {
        break;
      }
      packets.push_back(std::move(pkt).value());
    }
  }
  if (!encoder.flush().ok()) {
    return {};
  }
  for (;;) {
    Expected<EncodedPacket> pkt = sync_wait(encoder.retrieve_packet());
    if (!pkt) {
      break;
    }
    packets.push_back(std::move(pkt).value());
  }
  return packets;
}

std::size_t find_mp4_atom_offset(const std::filesystem::path& path, const char fourcc[4]) {
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    return std::string::npos;
  }
  std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)),
                                  std::istreambuf_iterator<char>());
  std::size_t pos = 0;
  while (pos + 8 <= bytes.size()) {
    const std::uint64_t size = (static_cast<std::uint64_t>(bytes[pos]) << 24) |
                               (static_cast<std::uint64_t>(bytes[pos + 1]) << 16) |
                               (static_cast<std::uint64_t>(bytes[pos + 2]) << 8) |
                               static_cast<std::uint64_t>(bytes[pos + 3]);
    if (std::memcmp(bytes.data() + pos + 4, fourcc, 4) == 0) {
      return pos;
    }
    if (size < 8) {
      break;
    }
    pos += static_cast<std::size_t>(size);
  }
  return std::string::npos;
}

std::size_t decode_mp4_frame_count(const std::filesystem::path& path,
                                   std::uint32_t& out_width, std::uint32_t& out_height,
                                   bool& pts_strictly_increasing) {
  MediaStreamReader reader;
  Expected<ContainerInfo> info = reader.open(path.string());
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

  std::size_t decoded_frames = 0;
  bool has_last_pts = false;
  std::chrono::nanoseconds last_pts{0};
  pts_strictly_increasing = true;
  VideoToken token;

  auto drain_decoder = [&]() {
    for (;;) {
      Expected<yacut::hal::DecodedFrame> frame = sync_wait(decoder.retrieve(token));
      if (!frame) {
        break;
      }
      out_width = frame.value().width;
      out_height = frame.value().height;
      if (has_last_pts && frame.value().pts <= last_pts) {
        pts_strictly_increasing = false;
      }
      last_pts = frame.value().pts;
      has_last_pts = true;
      ++decoded_frames;
    }
  };

  for (;;) {
    Expected<EncodedPacket> pkt = sync_wait(reader.next_packet(StreamKind::video));
    if (!pkt) {
      if (pkt.error() == ErrorCode::container_eof) {
        static_cast<void>(decoder.signal_end_of_stream());
        drain_decoder();
      }
      break;
    }
    if (!decoder.submit_packet(pkt.value()).ok()) {
      return 0;
    }
    drain_decoder();
  }
  return decoded_frames;
}

}  // namespace

TEST(FFmpegSoftVideoEncoder, RejectsInvalidAndOddDimensions) {
  FFmpegSoftVideoEncoder encoder;
  EXPECT_EQ(encoder.flush().error(), ErrorCode::not_ready);

  VideoEncoderConfig bad;
  bad.width = 0;
  bad.height = 180;
  EXPECT_EQ(encoder.configure(bad).error(), ErrorCode::invalid_argument);

  bad.width = 321;  // 奇数宽度被 YUV420P 拒绝
  bad.height = 180;
  EXPECT_EQ(encoder.configure(bad).error(), ErrorCode::invalid_argument);

  bad.width = 320;
  bad.height = 180;
  bad.fps_numerator = 0;
  EXPECT_EQ(encoder.configure(bad).error(), ErrorCode::invalid_argument);

  bad.fps_numerator = 30;
  bad.codec = VideoCodec::h264;
  bad.input_color.bit_depth = BitDepth::bit10;
  EXPECT_EQ(encoder.configure(bad).error(), ErrorCode::unsupported_format);

  bad.input_color.bit_depth = BitDepth::bit12;
  EXPECT_EQ(encoder.configure(bad).error(), ErrorCode::unsupported_format);
}

TEST(FFmpegSoftVideoEncoder, H264RoundTripWithBFramesAndFastStart) {
  FFmpegSoftVideoEncoder encoder;
  VideoEncoderConfig config;
  config.codec = VideoCodec::h264;
  config.width = 320;
  config.height = 180;
  config.fps_numerator = 30000;
  config.fps_denominator = 1001;
  config.speed_preset = EncoderSpeedPreset::fast;
  config.rate_control = VideoRateControlMode::preset_auto;
  config.quality_preset = VideoQualityPreset::high;
  config.max_b_frames = 2;
  config.input_color = ColorInfo{ColorPrimaries::bt709, TransferFunction::sdr,
                                 MatrixCoefficients::bt709, ColorRange::limited, BitDepth::bit8};

  ASSERT_TRUE(encoder.configure(config).ok());
  EXPECT_FALSE(encoder.backend_name().empty());
  const auto params = encoder.stream_params();
  EXPECT_EQ(params.width, std::uint32_t{320});
  EXPECT_EQ(params.height, std::uint32_t{180});
  ASSERT_TRUE(params.parameter_sets.size() >= 2);  // SPS + PPS

  const RationalFps clock(30000, 1001);
  constexpr std::uint32_t kFrameCount = 30;
  const std::vector<EncodedPacket> packets =
      encode_sequence(encoder, 320, 180, kFrameCount, clock);
  ASSERT_EQ(packets.size(), static_cast<std::size_t>(kFrameCount));

  // 封装到真实 MP4（开启 +faststart 与容器元数据），校验含 B 帧重排 PTS 的码流可正常封装。
  const std::filesystem::path mp4 = temp_mp4_path("h264_bframes_faststart.mp4");
  Muxer mux;
  StreamParams stream;
  stream.kind = StreamKind::video;
  stream.video = params;
  MuxOptions mux_opts;
  mux_opts.interleave = true;
  mux_opts.fast_start = true;
  mux_opts.metadata = {{"title", "yacut-export-test"}};

  ASSERT_TRUE(mux.open(mp4.string(), "mp4", std::span<const StreamParams>(&stream, 1), mux_opts).ok());
  ASSERT_TRUE(mux.write_header().ok());
  for (const EncodedPacket& pkt : packets) {
    ASSERT_TRUE(mux.submit_packet(pkt).ok());
  }
  ASSERT_TRUE(mux.write_trailer().ok());
  mux.close();

  // +faststart 应把 moov atom 放在 mdat atom 之前。
  const std::size_t moov_off = find_mp4_atom_offset(mp4, "moov");
  const std::size_t mdat_off = find_mp4_atom_offset(mp4, "mdat");
  EXPECT_TRUE(moov_off != std::string::npos);
  EXPECT_TRUE(mdat_off != std::string::npos);
  EXPECT_TRUE(moov_off < mdat_off);

  // 回读并全量解码验证帧数、分辨率与严格递增显示 PTS。
  std::uint32_t decoded_w = 0;
  std::uint32_t decoded_h = 0;
  bool pts_monotonic = false;
  const std::size_t decoded = decode_mp4_frame_count(mp4, decoded_w, decoded_h, pts_monotonic);
  EXPECT_EQ(decoded, static_cast<std::size_t>(kFrameCount));
  EXPECT_EQ(decoded_w, std::uint32_t{320});
  EXPECT_EQ(decoded_h, std::uint32_t{180});
  EXPECT_TRUE(pts_monotonic);

  std::error_code ec;
  std::filesystem::remove(mp4, ec);
}

TEST(FFmpegSoftVideoEncoder, AllIntraProducesAllKeyFrames) {
  FFmpegSoftVideoEncoder encoder;
  VideoEncoderConfig config;
  config.codec = VideoCodec::h264;
  config.width = 160;
  config.height = 120;
  config.fps_numerator = 30;
  config.fps_denominator = 1;
  config.speed_preset = EncoderSpeedPreset::fast;
  config.keyframe_interval = std::chrono::milliseconds(0);  // All-Intra

  ASSERT_TRUE(encoder.configure(config).ok());
  const RationalFps clock(30, 1);
  const std::vector<EncodedPacket> packets = encode_sequence(encoder, 160, 120, 12, clock);
  ASSERT_EQ(packets.size(), std::size_t{12});
  for (const EncodedPacket& pkt : packets) {
    EXPECT_TRUE(pkt.is_key_frame);
    EXPECT_EQ(pkt.pts.count(), pkt.dts.count());
  }
}

TEST(FFmpegSoftVideoEncoder, QualityPresetUltraProducesLargerOutputThanLow) {
  const RationalFps clock(30, 1);
  auto encode_bytes = [&](VideoQualityPreset preset) -> std::size_t {
    FFmpegSoftVideoEncoder encoder;
    VideoEncoderConfig config;
    config.codec = VideoCodec::h264;
    config.width = 320;
    config.height = 180;
    config.fps_numerator = 30;
    config.fps_denominator = 1;
    config.speed_preset = EncoderSpeedPreset::fast;
    config.rate_control = VideoRateControlMode::preset_auto;
    config.quality_preset = preset;
    if (!encoder.configure(config).ok()) {
      return 0;
    }
    const std::vector<EncodedPacket> pkts = encode_sequence(encoder, 320, 180, 20, clock);
    std::size_t total = 0;
    for (const EncodedPacket& p : pkts) {
      total += p.data.size();
    }
    return total;
  };

  const std::size_t low_bytes = encode_bytes(VideoQualityPreset::low);
  const std::size_t ultra_bytes = encode_bytes(VideoQualityPreset::ultra);
  EXPECT_TRUE(low_bytes > 0);
  EXPECT_TRUE(ultra_bytes > low_bytes);
}

TEST(FFmpegSoftVideoEncoder, HevcRoundTrip) {
  FFmpegSoftVideoEncoder encoder;
  VideoEncoderConfig config;
  config.codec = VideoCodec::hevc;
  config.width = 160;
  config.height = 120;
  config.fps_numerator = 24;
  config.fps_denominator = 1;
  config.speed_preset = EncoderSpeedPreset::fast;
  config.max_b_frames = 0;

  const Status configured = encoder.configure(config);
  if (configured.error() == ErrorCode::unsupported_format) {
    return;  // 无 libx265/HEVC 编码器环境自动跳过
  }
  ASSERT_TRUE(configured.ok());
  const auto params = encoder.stream_params();
  ASSERT_TRUE(params.parameter_sets.size() >= 3);  // VPS + SPS + PPS

  const RationalFps clock(24, 1);
  const std::vector<EncodedPacket> packets = encode_sequence(encoder, 160, 120, 12, clock);
  ASSERT_EQ(packets.size(), std::size_t{12});

  const std::filesystem::path mp4 = temp_mp4_path("hevc_roundtrip.mp4");
  Muxer mux;
  StreamParams stream;
  stream.kind = StreamKind::video;
  stream.video = params;
  ASSERT_TRUE(mux.open(mp4.string(), "mp4", std::span<const StreamParams>(&stream, 1)).ok());
  ASSERT_TRUE(mux.write_header().ok());
  for (const EncodedPacket& pkt : packets) {
    ASSERT_TRUE(mux.submit_packet(pkt).ok());
  }
  ASSERT_TRUE(mux.write_trailer().ok());
  mux.close();

  std::uint32_t decoded_w = 0;
  std::uint32_t decoded_h = 0;
  bool pts_monotonic = false;
  const std::size_t decoded = decode_mp4_frame_count(mp4, decoded_w, decoded_h, pts_monotonic);
  EXPECT_EQ(decoded, std::size_t{12});
  EXPECT_EQ(decoded_w, std::uint32_t{160});
  EXPECT_EQ(decoded_h, std::uint32_t{120});
  EXPECT_TRUE(pts_monotonic);

  std::error_code ec;
  std::filesystem::remove(mp4, ec);
}

namespace {

struct Mp4StreamTiming {
  bool found = false;
  int tb_num = 0;
  int tb_den = 0;
  int avg_fps_num = 0;
  int avg_fps_den = 0;
  std::int64_t stream_duration = 0;
  std::vector<std::int64_t> pts;
  std::vector<std::int64_t> dts;
  std::vector<std::int64_t> durations;
};

struct Mp4RationalTiming {
  bool opened = false;
  Mp4StreamTiming video;
  Mp4StreamTiming audio;
};

Mp4RationalTiming inspect_mp4_rational_timing(const std::filesystem::path& mp4) {
  Mp4RationalTiming out;
  AVFormatContext* fmt = nullptr;
  if (avformat_open_input(&fmt, mp4.string().c_str(), nullptr, nullptr) < 0 || fmt == nullptr) {
    return out;
  }
  if (avformat_find_stream_info(fmt, nullptr) < 0) {
    avformat_close_input(&fmt);
    return out;
  }
  out.opened = true;
  int video_idx = -1;
  int audio_idx = -1;
  for (unsigned int i = 0; i < fmt->nb_streams; ++i) {
    const AVStream* st = fmt->streams[i];
    if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && video_idx < 0) {
      video_idx = static_cast<int>(i);
      out.video.found = true;
      out.video.tb_num = st->time_base.num;
      out.video.tb_den = st->time_base.den;
      out.video.avg_fps_num = st->avg_frame_rate.num;
      out.video.avg_fps_den = st->avg_frame_rate.den;
      out.video.stream_duration = st->duration;
    } else if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && audio_idx < 0) {
      audio_idx = static_cast<int>(i);
      out.audio.found = true;
      out.audio.tb_num = st->time_base.num;
      out.audio.tb_den = st->time_base.den;
    }
  }
  AVPacket* pkt = av_packet_alloc();
  while (pkt != nullptr && av_read_frame(fmt, pkt) >= 0) {
    // video/audio 两个分支的结构完全一致，合并为「选中目标流再统一收集」，避免重复代码。
    auto* track = pkt->stream_index == video_idx ? &out.video
                 : pkt->stream_index == audio_idx ? &out.audio
                                                  : nullptr;
    if (track != nullptr) {
      track->pts.push_back(pkt->pts);
      track->dts.push_back(pkt->dts);
      track->durations.push_back(pkt->duration);
    }
    av_packet_unref(pkt);
  }
  av_packet_free(&pkt);
  avformat_close_input(&fmt);
  return out;
}

}  // namespace

TEST(FFmpegSoftVideoEncoder, ComputeExportVideoTimeBaseCoversStandardAndNtsc) {
  using yacut::core::RationalFps;
  using yacut::hal::ExportVideoTimeBase;
  using yacut::hal::compute_export_video_time_base;

  // 便捷工厂校验。
  EXPECT_EQ(RationalFps::fps_24(), (RationalFps{24, 1}));
  EXPECT_EQ(RationalFps::fps_25(), (RationalFps{25, 1}));
  EXPECT_EQ(RationalFps::fps_30(), (RationalFps{30, 1}));
  EXPECT_EQ(RationalFps::fps_50(), (RationalFps{50, 1}));
  EXPECT_EQ(RationalFps::fps_60(), (RationalFps{60, 1}));
  EXPECT_EQ(RationalFps::ntsc_23_976(), (RationalFps{24000, 1001}));
  EXPECT_EQ(RationalFps::ntsc_29_97(), (RationalFps{30000, 1001}));
  EXPECT_EQ(RationalFps::ntsc_59_94(), (RationalFps{60000, 1001}));

  // NTSC 帧率：timescale 精确等于 num，每帧 1001 ticks。
  const ExportVideoTimeBase tb23976 = compute_export_video_time_base(24000, 1001);
  EXPECT_EQ(tb23976.fps_num, std::uint32_t{24000});
  EXPECT_EQ(tb23976.fps_den, std::uint32_t{1001});
  EXPECT_EQ(tb23976.timescale, std::uint32_t{24000});
  EXPECT_EQ(tb23976.ticks_per_frame, std::int64_t{1001});

  const ExportVideoTimeBase tb2997 = compute_export_video_time_base(30000, 1001);
  EXPECT_EQ(tb2997.timescale, std::uint32_t{30000});
  EXPECT_EQ(tb2997.ticks_per_frame, std::int64_t{1001});

  const ExportVideoTimeBase tb5994 = compute_export_video_time_base(60000, 1001);
  EXPECT_EQ(tb5994.timescale, std::uint32_t{60000});
  EXPECT_EQ(tb5994.ticks_per_frame, std::int64_t{1001});

  const ExportVideoTimeBase tb11988 = compute_export_video_time_base(120000, 1001);
  EXPECT_EQ(tb11988.timescale, std::uint32_t{120000});
  EXPECT_EQ(tb11988.ticks_per_frame, std::int64_t{1001});

  // 未约分输入自动约分：60000/2002 -> 30000/1001。
  const ExportVideoTimeBase tb_unreduced = compute_export_video_time_base(60000, 2002);
  EXPECT_EQ(tb_unreduced.fps_num, std::uint32_t{30000});
  EXPECT_EQ(tb_unreduced.fps_den, std::uint32_t{1001});
  EXPECT_EQ(tb_unreduced.timescale, std::uint32_t{30000});
  EXPECT_EQ(tb_unreduced.ticks_per_frame, std::int64_t{1001});

  // 整数帧率：timescale 放大至 >= 10000 且保持精确整数倍。
  const struct {
    std::uint32_t num;
    std::uint32_t den;
  } cases[] = {
      {24, 1}, {25, 1}, {30, 1}, {50, 1}, {60, 1}, {120, 1}, {2997, 100}, {1, 1},
  };
  for (const auto& c : cases) {
    const ExportVideoTimeBase tb = compute_export_video_time_base(c.num, c.den);
    EXPECT_TRUE(tb.timescale >= 10000U);
    EXPECT_EQ(static_cast<std::uint64_t>(tb.ticks_per_frame) * tb.fps_num,
              static_cast<std::uint64_t>(tb.timescale) * tb.fps_den);
  }
}

TEST(FFmpegSoftVideoEncoder, NtscSubmitFrameTicksAndMuxExactCfrWithBFrames) {
  const struct {
    std::uint32_t num;
    std::uint32_t den;
    const char* file;
  } cases[] = {
      {24000, 1001, "ntsc_23976_bframes.mp4"},
      {30000, 1001, "ntsc_2997_bframes.mp4"},
      {60000, 1001, "ntsc_5994_bframes.mp4"},
  };

  for (const auto& c : cases) {
    FFmpegSoftVideoEncoder encoder;
    VideoEncoderConfig config;
    config.codec = VideoCodec::h264;
    config.width = 160;
    config.height = 120;
    config.fps_numerator = c.num;
    config.fps_denominator = c.den;
    config.speed_preset = EncoderSpeedPreset::fast;
    config.max_b_frames = 2;

    ASSERT_TRUE(encoder.configure(config).ok());
    const auto params = encoder.stream_params();
    EXPECT_EQ(params.fps_numerator, c.num);
    EXPECT_EQ(params.fps_denominator, c.den);
    EXPECT_EQ(params.time_base_num, std::uint32_t{1});
    EXPECT_EQ(params.time_base_den, c.num);

    const auto tb = yacut::hal::compute_export_video_time_base(c.num, c.den);
    PatternFramePool pool(160, 120);
    std::vector<EncodedPacket> packets;
    constexpr std::uint32_t kFrameCount = 15;
    for (std::uint32_t i = 0; i < kFrameCount; ++i) {
      FrameRef frame = pool.next(i);
      const std::int64_t pts_ticks = static_cast<std::int64_t>(i) * tb.ticks_per_frame;
      ASSERT_TRUE(encoder.submit_frame_ticks(frame, pts_ticks, 1U, tb.timescale).ok());
      for (;;) {
        Expected<EncodedPacket> pkt = sync_wait(encoder.retrieve_packet());
        if (!pkt) {
          break;
        }
        EXPECT_TRUE(pkt.value().has_rational_timestamps());
        EXPECT_EQ(pkt.value().time_base_num, std::uint32_t{1});
        EXPECT_EQ(pkt.value().time_base_den, tb.timescale);
        packets.push_back(std::move(pkt).value());
      }
    }
    ASSERT_TRUE(encoder.flush().ok());
    for (;;) {
      Expected<EncodedPacket> pkt = sync_wait(encoder.retrieve_packet());
      if (!pkt) {
        break;
      }
      EXPECT_TRUE(pkt.value().has_rational_timestamps());
      packets.push_back(std::move(pkt).value());
    }
    ASSERT_EQ(packets.size(), std::size_t{kFrameCount});

    const std::filesystem::path mp4 = temp_mp4_path(c.file);
    Muxer mux;
    StreamParams stream;
    stream.kind = StreamKind::video;
    stream.video = params;
    ASSERT_TRUE(mux.open(mp4.string(), "mp4", std::span<const StreamParams>(&stream, 1)).ok());
    ASSERT_TRUE(mux.write_header().ok());
    for (const EncodedPacket& pkt : packets) {
      ASSERT_TRUE(mux.submit_packet(pkt).ok());
    }
    ASSERT_TRUE(mux.write_trailer().ok());
    mux.close();

    const Mp4RationalTiming timing = inspect_mp4_rational_timing(mp4);
    ASSERT_TRUE(timing.opened);
    ASSERT_TRUE(timing.video.found);
    EXPECT_EQ(timing.video.tb_num, 1);
    EXPECT_EQ(timing.video.tb_den, static_cast<int>(c.num));
    EXPECT_EQ(timing.video.avg_fps_num, static_cast<int>(c.num));
    EXPECT_EQ(timing.video.avg_fps_den, static_cast<int>(c.den));
    ASSERT_EQ(timing.video.pts.size(), std::size_t{kFrameCount});

    EXPECT_EQ(timing.video.stream_duration, static_cast<std::int64_t>(kFrameCount) * 1001);
    bool has_b_reorder = false;
    for (std::size_t i = 0; i < timing.video.pts.size(); ++i) {
      // FFmpeg 6.x 的 mov demuxer 对含 ctts（B 帧重排）的流留空 pkt->duration=0；
      // CFR 零抖动由 stream_duration 与相邻 dts 精确步长 1001 共同锁死，非零时仍严格断言 1001。
#if LIBAVFORMAT_VERSION_MAJOR >= 61
      EXPECT_EQ(timing.video.durations[i], std::int64_t{1001});
#else
      if (timing.video.durations[i] != 0) {
        EXPECT_EQ(timing.video.durations[i], std::int64_t{1001});
      }
#endif
      if (i > 0) {
        EXPECT_EQ(timing.video.dts[i] - timing.video.dts[i - 1], std::int64_t{1001});
      }
      if (timing.video.pts[i] != timing.video.dts[i]) {
        has_b_reorder = true;
      }
    }
    // 仅在构建允许 GPL 编码器（libx264，具备 B 帧重排）时断言重排；
    // 关闭 GPL 时回退 OpenH264，其 RC_QUALITY_MODE 不产生 B 帧，DTS == PTS 属正确行为。
#if defined(YACUT_ALLOW_GPL_CODECS) && (YACUT_ALLOW_GPL_CODECS != 0)
    EXPECT_TRUE(has_b_reorder);
#else
    (void)has_b_reorder;
#endif

    std::vector<std::int64_t> sorted_pts = timing.video.pts;
    std::sort(sorted_pts.begin(), sorted_pts.end());
    for (std::size_t i = 0; i < sorted_pts.size(); ++i) {
      EXPECT_EQ(sorted_pts[i], static_cast<std::int64_t>(i) * 1001);
    }

    std::error_code ec;
    std::filesystem::remove(mp4, ec);
  }
}

TEST(FFmpegSoftVideoEncoder, Audio44100AacMuxHasExactSampleRateTicks) {
  yacut::ffmpeg::AudioEncoder encoder;
  yacut::ffmpeg::AudioEncoderConfig cfg;
  cfg.sample_rate = 44100;
  cfg.channel_count = 2;
  cfg.bitrate = 128000;
  ASSERT_TRUE(encoder.configure(cfg).ok());

  const auto audio_params = encoder.stream_params();
  ASSERT_TRUE(audio_params.has_value());

  std::vector<float> pcm(1024U * 2U, 0.0F);
  std::vector<EncodedPacket> packets;
  for (int block = 0; block < 12; ++block) {
    ASSERT_TRUE(encoder.submit(pcm, 1024).ok());
    for (;;) {
      Expected<EncodedPacket> pkt = encoder.next_packet();
      if (!pkt) {
        break;
      }
      EXPECT_TRUE(pkt.value().has_rational_timestamps());
      EXPECT_EQ(pkt.value().time_base_num, std::uint32_t{1});
      EXPECT_EQ(pkt.value().time_base_den, std::uint32_t{44100});
      packets.push_back(std::move(pkt).value());
    }
  }
  ASSERT_TRUE(encoder.flush().ok());
  for (;;) {
    Expected<EncodedPacket> pkt = encoder.next_packet();
    if (!pkt) {
      break;
    }
    EXPECT_TRUE(pkt.value().has_rational_timestamps());
    packets.push_back(std::move(pkt).value());
  }
  ASSERT_TRUE(packets.size() >= 10U);

  const std::filesystem::path m4a = temp_mp4_path("audio_44100_exact.m4a");
  Muxer mux;
  StreamParams stream;
  stream.kind = StreamKind::audio;
  stream.audio = audio_params.value();
  ASSERT_TRUE(mux.open(m4a.string(), "m4a", std::span<const StreamParams>(&stream, 1)).ok());
  ASSERT_TRUE(mux.write_header().ok());
  for (const EncodedPacket& pkt : packets) {
    ASSERT_TRUE(mux.submit_packet(pkt).ok());
  }
  ASSERT_TRUE(mux.write_trailer().ok());
  mux.close();

  const Mp4RationalTiming timing = inspect_mp4_rational_timing(m4a);
  ASSERT_TRUE(timing.opened);
  ASSERT_TRUE(timing.audio.found);
  EXPECT_EQ(timing.audio.tb_num, 1);
  EXPECT_EQ(timing.audio.tb_den, 44100);
  ASSERT_TRUE(timing.audio.dts.size() >= 10U);
  for (std::size_t i = 0; i < timing.audio.dts.size(); ++i) {
    EXPECT_EQ(timing.audio.durations[i], std::int64_t{1024});
    if (i > 0) {
      EXPECT_EQ(timing.audio.dts[i] - timing.audio.dts[i - 1], std::int64_t{1024});
    }
  }

  std::error_code ec;
  std::filesystem::remove(m4a, ec);
}

TEST(FFmpegSoftVideoEncoder, CommercialLicenseSplitBlocksGplEncoders) {
  yacut::ffmpeg::SoftVideoEncoderOptions commercial_opts;
  commercial_opts.allow_gpl_codecs = false;
  FFmpegSoftVideoEncoder encoder(commercial_opts);

  VideoEncoderConfig cfg;
  cfg.width = 160;
  cfg.height = 120;
  cfg.fps_numerator = 30;
  cfg.fps_denominator = 1;
  cfg.speed_preset = EncoderSpeedPreset::fast;

  // 商业闭源策略下，HEVC 软编不得选中 GPL libx265。
  cfg.codec = VideoCodec::hevc;
  EXPECT_EQ(encoder.configure(cfg).error(), ErrorCode::unsupported_format);

  // H.264 商业闭源策略仅允许 libopenh264；若当前 FFmpeg 未编译 libopenh264 则必须拒绝，绝不落到 libx264。
  cfg.codec = VideoCodec::h264;
  const Status h264_st = encoder.configure(cfg);
  if (h264_st.ok()) {
    EXPECT_EQ(encoder.backend_name(), std::string_view("ffmpeg-libopenh264"));
  } else {
    EXPECT_EQ(h264_st.error(), ErrorCode::unsupported_format);
  }

  // AV1（SVT-AV1，BSD-3 免专利）在商业闭源策略下可用。
  cfg.codec = VideoCodec::av1;
  const Status av1_st = encoder.configure(cfg);
  if (av1_st.ok()) {
    EXPECT_TRUE(encoder.backend_name() == "ffmpeg-libsvtav1" ||
                encoder.backend_name() == "ffmpeg-libaom-av1");
  }
}

TEST(FFmpegSoftVideoEncoder, Av1SvtAv1RoundTripMp4AndMkv) {
  yacut::ffmpeg::SoftVideoEncoderOptions commercial_opts;
  commercial_opts.allow_gpl_codecs = false;
  FFmpegSoftVideoEncoder encoder(commercial_opts);

  VideoEncoderConfig config;
  config.codec = VideoCodec::av1;
  config.width = 160;
  config.height = 120;
  config.fps_numerator = 30;
  config.fps_denominator = 1;
  config.speed_preset = EncoderSpeedPreset::fast;
  config.rate_control = VideoRateControlMode::preset_auto;
  config.quality_preset = VideoQualityPreset::standard;
  config.input_color = ColorInfo{ColorPrimaries::bt709, TransferFunction::sdr,
                                 MatrixCoefficients::bt709, ColorRange::limited, BitDepth::bit8};

  const Status cfg_status = encoder.configure(config);
  if (cfg_status.error() == ErrorCode::unsupported_format) {
    return;  // 环境未编译 libsvtav1/libaom-av1 时跳过
  }
  ASSERT_TRUE(cfg_status.ok());
  EXPECT_TRUE(encoder.backend_name() == "ffmpeg-libsvtav1" ||
              encoder.backend_name() == "ffmpeg-libaom-av1");

  const RationalFps clock{30, 1};
  constexpr std::uint32_t kFrames = 12;
  const std::vector<EncodedPacket> packets = encode_sequence(encoder, 160, 120, kFrames, clock);
  ASSERT_EQ(packets.size(), std::size_t{kFrames});

  for (const char* ext : {"mp4", "mkv"}) {
    const std::filesystem::path out_path = temp_mp4_path(std::string("av1_roundtrip.") + ext);
    Muxer mux;
    StreamParams stream;
    stream.kind = StreamKind::video;
    stream.video = encoder.stream_params();
    MuxOptions opts;
    opts.fast_start = (std::string_view(ext) == "mp4");
    ASSERT_TRUE(
        mux.open(out_path.string(), ext, std::span<const StreamParams>(&stream, 1), opts).ok());
    ASSERT_TRUE(mux.write_header().ok());
    for (const EncodedPacket& pkt : packets) {
      ASSERT_TRUE(mux.submit_packet(pkt).ok());
    }
    ASSERT_TRUE(mux.write_trailer().ok());
    mux.close();

    std::uint32_t dec_w = 0;
    std::uint32_t dec_h = 0;
    bool mono = false;
    const std::size_t decoded = decode_mp4_frame_count(out_path, dec_w, dec_h, mono);
    EXPECT_EQ(decoded, std::size_t{kFrames});
    EXPECT_EQ(dec_w, std::uint32_t{160});
    EXPECT_EQ(dec_h, std::uint32_t{120});
    EXPECT_TRUE(mono);

    std::error_code ec;
    std::filesystem::remove(out_path, ec);
  }
}

TEST(FFmpegHwVideoEncoder, ProbeCandidatesAndInvalidConfigRejected) {
  const auto h264_cands = yacut::ffmpeg::probe_hw_video_encoder_candidates(VideoCodec::h264);
  (void)h264_cands;

  yacut::ffmpeg::FFmpegHwVideoEncoder encoder;
  EXPECT_EQ(encoder.flush().error(), ErrorCode::not_ready);

  VideoEncoderConfig bad;
  bad.width = 0;
  bad.height = 180;
  EXPECT_EQ(encoder.configure(bad).error(), ErrorCode::invalid_argument);

  bad.width = 320;
  bad.height = 180;
  bad.input_color.bit_depth = BitDepth::bit12;
  EXPECT_EQ(encoder.configure(bad).error(), ErrorCode::unsupported_format);
}

TEST(FFmpegSoftVideoEncoder, Vp9WebmAndProResMovRoundTripCommercialClean) {
  yacut::ffmpeg::SoftVideoEncoderOptions commercial_opts;
  commercial_opts.allow_gpl_codecs = false;

  // 1) VP9 (libvpx-vp9, BSD-3 免专利) -> WebM 往返。
  {
    FFmpegSoftVideoEncoder encoder(commercial_opts);
    VideoEncoderConfig cfg;
    cfg.codec = VideoCodec::vp9;
    cfg.width = 160;
    cfg.height = 120;
    cfg.fps_numerator = 30;
    cfg.fps_denominator = 1;
    cfg.speed_preset = EncoderSpeedPreset::fast;
    cfg.quality_preset = VideoQualityPreset::standard;
    cfg.input_color = ColorInfo{ColorPrimaries::bt709, TransferFunction::sdr,
                                MatrixCoefficients::bt709, ColorRange::limited, BitDepth::bit8};

    const Status st = encoder.configure(cfg);
    if (st.ok()) {
      EXPECT_EQ(encoder.backend_name(), std::string_view("ffmpeg-libvpx-vp9"));
      const RationalFps clock{30, 1};
      constexpr std::uint32_t kFrames = 10;
      const std::vector<EncodedPacket> packets = encode_sequence(encoder, 160, 120, kFrames, clock);
      ASSERT_EQ(packets.size(), std::size_t{kFrames});

      const std::filesystem::path webm = temp_mp4_path("vp9_roundtrip.webm");
      Muxer mux;
      StreamParams stream;
      stream.kind = StreamKind::video;
      stream.video = encoder.stream_params();
      ASSERT_TRUE(mux.open(webm.string(), "webm", std::span<const StreamParams>(&stream, 1)).ok());
      ASSERT_TRUE(mux.write_header().ok());
      for (const EncodedPacket& pkt : packets) {
        ASSERT_TRUE(mux.submit_packet(pkt).ok());
      }
      ASSERT_TRUE(mux.write_trailer().ok());
      mux.close();

      std::uint32_t dec_w = 0;
      std::uint32_t dec_h = 0;
      bool mono = false;
      const std::size_t decoded = decode_mp4_frame_count(webm, dec_w, dec_h, mono);
      EXPECT_EQ(decoded, std::size_t{kFrames});
      EXPECT_EQ(dec_w, std::uint32_t{160});
      EXPECT_EQ(dec_h, std::uint32_t{120});
      EXPECT_TRUE(mono);

      std::error_code ec;
      std::filesystem::remove(webm, ec);
    }
  }

  // 2) ProRes 422 (prores_ks, LGPL) -> MOV 往返。
  {
    FFmpegSoftVideoEncoder encoder(commercial_opts);
    VideoEncoderConfig cfg;
    cfg.codec = VideoCodec::prores;
    cfg.profile = yacut::hal::VideoProfile::prores_422;
    cfg.width = 160;
    cfg.height = 120;
    cfg.fps_numerator = 30;
    cfg.fps_denominator = 1;
    cfg.input_color = ColorInfo{ColorPrimaries::bt709, TransferFunction::sdr,
                                MatrixCoefficients::bt709, ColorRange::limited, BitDepth::bit10};

    ASSERT_TRUE(encoder.configure(cfg).ok());
    EXPECT_TRUE(encoder.backend_name() == "ffmpeg-prores_ks" ||
                encoder.backend_name() == "ffmpeg-prores_aw");

    const RationalFps clock{30, 1};
    constexpr std::uint32_t kFrames = 8;
    const std::vector<EncodedPacket> packets = encode_sequence(encoder, 160, 120, kFrames, clock);
    ASSERT_EQ(packets.size(), std::size_t{kFrames});

    const std::filesystem::path mov = temp_mp4_path("prores_soft_roundtrip.mov");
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
    const std::size_t decoded = decode_mp4_frame_count(mov, dec_w, dec_h, mono);
    EXPECT_EQ(decoded, std::size_t{kFrames});
    EXPECT_EQ(dec_w, std::uint32_t{160});
    EXPECT_EQ(dec_h, std::uint32_t{120});
    EXPECT_TRUE(mono);

    std::error_code ec;
    std::filesystem::remove(mov, ec);
  }
}
