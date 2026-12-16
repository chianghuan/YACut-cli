// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

#include "support/test_framework.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/icc_profile.hpp"
#include "yacut/core/runtime/video_token.hpp"
#include "yacut/editor/media_probe.hpp"
#include "yacut/ffmpeg/animated_webp.hpp"
#include "yacut/ffmpeg/media_stream_reader.hpp"
#include "yacut/ffmpeg/soft_image_decoder.hpp"
#include "yacut/ffmpeg/soft_video_decoder.hpp"
#include "yacut/hal/media_info.hpp"

namespace {

using yacut::core::ErrorCode;
using yacut::core::Expected;
using yacut::core::VideoToken;
using yacut::core::icc::IccRgbProfile;
using yacut::core::icc::apply_icc_to_bgra8;
using yacut::core::icc::is_effectively_srgb;
using yacut::core::icc::parse_rgb_icc_profile;
using yacut::editor::MediaKind;
using yacut::editor::MediaProbe;
using yacut::editor::probe_media;
using yacut::ffmpeg::FFmpegSoftImageDecoder;
using yacut::ffmpeg::FFmpegSoftVideoDecoder;
using yacut::ffmpeg::MediaStreamReader;
using yacut::ffmpeg::ReaderOptions;
using yacut::ffmpeg::StreamInfo;
using yacut::ffmpeg::StreamKind;
using yacut::ffmpeg::is_animated_webp_file;
using yacut::hal::ColorPrimaries;
using yacut::hal::DecodedFrame;
using yacut::hal::DecodedImage;
using yacut::hal::DecodedPixelFormat;
using yacut::hal::DecoderConfig;
using yacut::hal::PixelFormat;
using yacut::hal::TransferFunction;

struct TempDir {
  std::filesystem::path path;
  explicit TempDir(const char* tag) {
    path = std::filesystem::temp_directory_path() /
           (std::string("yacut_img_anim_icc_") + tag + "_" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

// ─── ICC v2/v4 二进制构造工具 ───

void write_u32_be(std::vector<std::uint8_t>& buf, std::size_t off, std::uint32_t v) {
  buf[off + 0U] = static_cast<std::uint8_t>((v >> 24U) & 0xFFU);
  buf[off + 1U] = static_cast<std::uint8_t>((v >> 16U) & 0xFFU);
  buf[off + 2U] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
  buf[off + 3U] = static_cast<std::uint8_t>(v & 0xFFU);
}

void write_fourcc(std::vector<std::uint8_t>& buf, std::size_t off, const char (&tag)[5]) {
  buf[off + 0U] = static_cast<std::uint8_t>(tag[0]);
  buf[off + 1U] = static_cast<std::uint8_t>(tag[1]);
  buf[off + 2U] = static_cast<std::uint8_t>(tag[2]);
  buf[off + 3U] = static_cast<std::uint8_t>(tag[3]);
}

void append_u16_be(std::vector<std::uint8_t>& buf, std::uint16_t v) {
  buf.push_back(static_cast<std::uint8_t>((v >> 8U) & 0xFFU));
  buf.push_back(static_cast<std::uint8_t>(v & 0xFFU));
}

void append_u32_be(std::vector<std::uint8_t>& buf, std::uint32_t v) {
  buf.push_back(static_cast<std::uint8_t>((v >> 24U) & 0xFFU));
  buf.push_back(static_cast<std::uint8_t>((v >> 16U) & 0xFFU));
  buf.push_back(static_cast<std::uint8_t>((v >> 8U) & 0xFFU));
  buf.push_back(static_cast<std::uint8_t>(v & 0xFFU));
}

void append_s15_fixed16(std::vector<std::uint8_t>& buf, double val) {
  const auto fixed = static_cast<std::int32_t>(std::llround(val * 65536.0));
  append_u32_be(buf, static_cast<std::uint32_t>(fixed));
}

std::vector<std::uint8_t> make_xyz_tag(const std::array<double, 3>& xyz) {
  std::vector<std::uint8_t> tag;
  tag.insert(tag.end(), {'X', 'Y', 'Z', ' '});
  append_u32_be(tag, 0U);
  append_s15_fixed16(tag, xyz[0]);
  append_s15_fixed16(tag, xyz[1]);
  append_s15_fixed16(tag, xyz[2]);
  return tag;
}

std::vector<std::uint8_t> make_para_srgb_trc_tag() {
  std::vector<std::uint8_t> tag;
  tag.insert(tag.end(), {'p', 'a', 'r', 'a'});
  append_u32_be(tag, 0U);
  append_u16_be(tag, 3U);  // ICC.1 Table 68 Type 3
  append_u16_be(tag, 0U);  // reserved
  append_s15_fixed16(tag, 2.4);
  append_s15_fixed16(tag, 1.0 / 1.055);
  append_s15_fixed16(tag, 0.055 / 1.055);
  append_s15_fixed16(tag, 1.0 / 12.92);
  append_s15_fixed16(tag, 0.04045);
  return tag;
}

std::vector<std::uint8_t> make_curv_identity_tag() {
  std::vector<std::uint8_t> tag;
  tag.insert(tag.end(), {'c', 'u', 'r', 'v'});
  append_u32_be(tag, 0U);
  append_u32_be(tag, 0U);  // count = 0 -> identity
  return tag;
}

std::vector<std::uint8_t> make_curv_gamma_tag(double gamma) {
  std::vector<std::uint8_t> tag;
  tag.insert(tag.end(), {'c', 'u', 'r', 'v'});
  append_u32_be(tag, 0U);
  append_u32_be(tag, 1U);  // count = 1 -> u8Fixed8
  append_u16_be(tag, static_cast<std::uint16_t>(std::lround(gamma * 256.0)));
  tag.push_back(0U);
  tag.push_back(0U);
  return tag;
}

std::vector<std::uint8_t> make_curv_lut_tag(std::size_t count, double gamma) {
  std::vector<std::uint8_t> tag;
  tag.insert(tag.end(), {'c', 'u', 'r', 'v'});
  append_u32_be(tag, 0U);
  append_u32_be(tag, static_cast<std::uint32_t>(count));
  for (std::size_t i = 0; i < count; ++i) {
    const double x = static_cast<double>(i) / static_cast<double>(count - 1U);
    const double y = std::pow(x, gamma);
    append_u16_be(tag, static_cast<std::uint16_t>(std::clamp(std::lround(y * 65535.0), 0L, 65535L)));
  }
  while ((tag.size() & 3U) != 0U) {
    tag.push_back(0U);
  }
  return tag;
}

std::vector<std::uint8_t> build_rgb_icc_profile(const std::array<double, 3>& r_xyz,
                                                const std::array<double, 3>& g_xyz,
                                                const std::array<double, 3>& b_xyz,
                                                const std::vector<std::uint8_t>& trc_tag) {
  const std::vector<std::uint8_t> r_tag = make_xyz_tag(r_xyz);
  const std::vector<std::uint8_t> g_tag = make_xyz_tag(g_xyz);
  const std::vector<std::uint8_t> b_tag = make_xyz_tag(b_xyz);

  // 128-byte header + 4-byte tag count + 6 * 12-byte tag table = 204 bytes.
  std::vector<std::uint8_t> buf(204U, 0U);
  write_u32_be(buf, 8U, 0x02400000U);  // version 2.4
  write_fourcc(buf, 12U, "mntr");
  write_fourcc(buf, 16U, "RGB ");
  write_fourcc(buf, 20U, "XYZ ");
  write_fourcc(buf, 36U, "acsp");
  // D50 PCS illuminant at offset 68..79
  write_u32_be(buf, 68U, 0x0000F6D6U);
  write_u32_be(buf, 72U, 0x00010000U);
  write_u32_be(buf, 76U, 0x0000D32DU);
  write_u32_be(buf, 128U, 6U);

  auto append_aligned = [&](const std::vector<std::uint8_t>& payload) -> std::uint32_t {
    while ((buf.size() & 3U) != 0U) {
      buf.push_back(0U);
    }
    const auto off = static_cast<std::uint32_t>(buf.size());
    buf.insert(buf.end(), payload.begin(), payload.end());
    return off;
  };

  const std::uint32_t r_off = append_aligned(r_tag);
  const std::uint32_t g_off = append_aligned(g_tag);
  const std::uint32_t b_off = append_aligned(b_tag);
  const std::uint32_t trc_off = append_aligned(trc_tag);

  struct TagEntry {
    char sig[5];
    std::uint32_t off;
    std::uint32_t sz;
  };
  const TagEntry entries[6] = {
      {"rXYZ", r_off, static_cast<std::uint32_t>(r_tag.size())},
      {"gXYZ", g_off, static_cast<std::uint32_t>(g_tag.size())},
      {"bXYZ", b_off, static_cast<std::uint32_t>(b_tag.size())},
      {"rTRC", trc_off, static_cast<std::uint32_t>(trc_tag.size())},
      {"gTRC", trc_off, static_cast<std::uint32_t>(trc_tag.size())},
      {"bTRC", trc_off, static_cast<std::uint32_t>(trc_tag.size())},
  };
  for (std::size_t i = 0; i < 6U; ++i) {
    const std::size_t base = 132U + i * 12U;
    write_fourcc(buf, base, entries[i].sig);
    write_u32_be(buf, base + 4U, entries[i].off);
    write_u32_be(buf, base + 8U, entries[i].sz);
  }
  write_u32_be(buf, 0U, static_cast<std::uint32_t>(buf.size()));
  return buf;
}

std::vector<std::uint8_t> build_display_p3_icc() {
  return build_rgb_icc_profile({0.515121, 0.241196, -0.001053}, {0.291977, 0.692245, 0.041885},
                               {0.157104, 0.066574, 0.784073}, make_para_srgb_trc_tag());
}

std::vector<std::uint8_t> build_srgb_icc() {
  return build_rgb_icc_profile({0.4360747, 0.2225045, 0.0139322}, {0.3850649, 0.7168786, 0.0971045},
                               {0.1430804, 0.0606169, 0.7141733}, make_para_srgb_trc_tag());
}

// ─── PNG（含可选 iCCP）夹具生成器 ───

bool write_rgba_png_with_optional_icc(const std::filesystem::path& out_path, int width, int height,
                                      const std::vector<std::uint8_t>& rgba,
                                      const std::vector<std::uint8_t>* icc_bytes) {
  const AVCodec* enc = avcodec_find_encoder(AV_CODEC_ID_PNG);
  if (enc == nullptr) {
    return false;
  }
  AVCodecContext* ctx = avcodec_alloc_context3(enc);
  if (ctx == nullptr) {
    return false;
  }
  ctx->width = width;
  ctx->height = height;
  ctx->pix_fmt = AV_PIX_FMT_RGBA;
  ctx->time_base = AVRational{1, 25};
  if (avcodec_open2(ctx, enc, nullptr) < 0) {
    avcodec_free_context(&ctx);
    return false;
  }

  AVFrame* frame = av_frame_alloc();
  frame->format = AV_PIX_FMT_RGBA;
  frame->width = width;
  frame->height = height;
  if (av_frame_get_buffer(frame, 0) < 0) {
    av_frame_free(&frame);
    avcodec_free_context(&ctx);
    return false;
  }
  for (int y = 0; y < height; ++y) {
    std::memcpy(frame->data[0] + y * frame->linesize[0],
                rgba.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(width) * 4U,
                static_cast<std::size_t>(width) * 4U);
  }
  if (icc_bytes != nullptr && !icc_bytes->empty()) {
    AVFrameSideData* sd = av_frame_new_side_data(frame, AV_FRAME_DATA_ICC_PROFILE, icc_bytes->size());
    if (sd == nullptr) {
      av_frame_free(&frame);
      avcodec_free_context(&ctx);
      return false;
    }
    std::memcpy(sd->data, icc_bytes->data(), icc_bytes->size());
  }

  AVPacket* pkt = av_packet_alloc();
  bool ok = false;
  if (avcodec_send_frame(ctx, frame) >= 0 && avcodec_receive_packet(ctx, pkt) == 0) {
    std::ofstream out(out_path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(pkt->data), pkt->size);
    ok = out.good();
  }
  av_packet_free(&pkt);
  av_frame_free(&frame);
  avcodec_free_context(&ctx);
  return ok;
}

// ─── 10-bit / 多流图像夹具生成器 ───

bool write_single_frame_mkv_ffv1(const std::filesystem::path& out_path, AVPixelFormat pix_fmt,
                                 int width, int height, AVColorPrimaries pri,
                                 AVColorTransferCharacteristic trc, AVColorSpace spc,
                                 AVColorRange range, const std::array<std::uint16_t, 3>& fill_vals) {
  const AVCodec* enc = avcodec_find_encoder(AV_CODEC_ID_FFV1);
  if (enc == nullptr) {
    return false;
  }
  AVFormatContext* fmt_ctx = nullptr;
  if (avformat_alloc_output_context2(&fmt_ctx, nullptr, "matroska", out_path.string().c_str()) < 0 ||
      fmt_ctx == nullptr) {
    return false;
  }
  AVStream* st = avformat_new_stream(fmt_ctx, nullptr);
  if (st == nullptr) {
    avformat_free_context(fmt_ctx);
    return false;
  }
  AVCodecContext* ctx = avcodec_alloc_context3(enc);
  ctx->width = width;
  ctx->height = height;
  ctx->pix_fmt = pix_fmt;
  ctx->time_base = AVRational{1, 25};
  ctx->color_primaries = pri;
  ctx->color_trc = trc;
  ctx->colorspace = spc;
  ctx->color_range = range;
  if (avcodec_open2(ctx, enc, nullptr) < 0) {
    avcodec_free_context(&ctx);
    avformat_free_context(fmt_ctx);
    return false;
  }
  avcodec_parameters_from_context(st->codecpar, ctx);
  st->time_base = ctx->time_base;

  bool ok = avio_open(&fmt_ctx->pb, out_path.string().c_str(), AVIO_FLAG_WRITE) == 0 &&
            avformat_write_header(fmt_ctx, nullptr) == 0;

  AVFrame* frame = av_frame_alloc();
  AVPacket* pkt = av_packet_alloc();
  frame->format = pix_fmt;
  frame->width = width;
  frame->height = height;
  frame->color_primaries = pri;
  frame->color_trc = trc;
  frame->colorspace = spc;
  frame->color_range = range;
  ok = ok && (av_frame_get_buffer(frame, 32) == 0);

  if (ok) {
    if (pix_fmt == AV_PIX_FMT_YUV420P10LE) {
      for (int y = 0; y < height; ++y) {
        auto* row = reinterpret_cast<std::uint16_t*>(frame->data[0] + y * frame->linesize[0]);
        for (int x = 0; x < width; ++x) {
          row[x] = fill_vals[0];
        }
      }
      for (int y = 0; y < (height + 1) / 2; ++y) {
        auto* urow = reinterpret_cast<std::uint16_t*>(frame->data[1] + y * frame->linesize[1]);
        auto* vrow = reinterpret_cast<std::uint16_t*>(frame->data[2] + y * frame->linesize[2]);
        for (int x = 0; x < (width + 1) / 2; ++x) {
          urow[x] = fill_vals[1];
          vrow[x] = fill_vals[2];
        }
      }
    } else if (pix_fmt == AV_PIX_FMT_GBRP10LE) {
      for (int y = 0; y < height; ++y) {
        auto* grow = reinterpret_cast<std::uint16_t*>(frame->data[0] + y * frame->linesize[0]);
        auto* brow = reinterpret_cast<std::uint16_t*>(frame->data[1] + y * frame->linesize[1]);
        auto* rrow = reinterpret_cast<std::uint16_t*>(frame->data[2] + y * frame->linesize[2]);
        for (int x = 0; x < width; ++x) {
          grow[x] = fill_vals[1];
          brow[x] = fill_vals[2];
          rrow[x] = fill_vals[0];
        }
      }
    }
    frame->pts = 0;
    ok = (avcodec_send_frame(ctx, frame) >= 0);
    while (ok) {
      const int r = avcodec_receive_packet(ctx, pkt);
      if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) {
        break;
      }
      if (r < 0) {
        ok = false;
        break;
      }
      av_packet_rescale_ts(pkt, ctx->time_base, st->time_base);
      pkt->stream_index = st->index;
      ok = (av_interleaved_write_frame(fmt_ctx, pkt) == 0);
      av_packet_unref(pkt);
    }
    if (ok) {
      avcodec_send_frame(ctx, nullptr);
      while (avcodec_receive_packet(ctx, pkt) == 0) {
        av_packet_rescale_ts(pkt, ctx->time_base, st->time_base);
        pkt->stream_index = st->index;
        av_interleaved_write_frame(fmt_ctx, pkt);
        av_packet_unref(pkt);
      }
      ok = (av_write_trailer(fmt_ctx) == 0);
    }
  }

  av_packet_free(&pkt);
  av_frame_free(&frame);
  if (fmt_ctx->pb != nullptr) {
    avio_closep(&fmt_ctx->pb);
  }
  avcodec_free_context(&ctx);
  avformat_free_context(fmt_ctx);
  return ok;
}

// 构造含缩略图（stream 0, GRAY8, TIMED_THUMBNAILS）、主彩色图（stream 1, 16x16, DEFAULT, 绿色）
// 与辅助深度图（stream 2, 16x16, GRAY8, DEPENDENT）的多流容器，模拟 HEIC/AVIF 结构。
bool write_multi_stream_image_fixture(const std::filesystem::path& out_path) {
  const AVCodec* enc = avcodec_find_encoder(AV_CODEC_ID_FFV1);
  if (enc == nullptr) {
    return false;
  }
  AVFormatContext* fmt_ctx = nullptr;
  if (avformat_alloc_output_context2(&fmt_ctx, nullptr, "matroska", out_path.string().c_str()) < 0 ||
      fmt_ctx == nullptr) {
    return false;
  }

  struct StreamSpec {
    AVPixelFormat fmt;
    int w;
    int h;
    int disposition;
    AVStream* st = nullptr;
    AVCodecContext* ctx = nullptr;
  };
  StreamSpec specs[3] = {
      {AV_PIX_FMT_GRAY8, 4, 4, AV_DISPOSITION_TIMED_THUMBNAILS, nullptr, nullptr},
      {AV_PIX_FMT_BGRA, 16, 16, AV_DISPOSITION_DEFAULT, nullptr, nullptr},
      {AV_PIX_FMT_GRAY8, 16, 16, AV_DISPOSITION_DEPENDENT, nullptr, nullptr},
  };

  bool ok = true;
  for (auto& sp : specs) {
    sp.st = avformat_new_stream(fmt_ctx, nullptr);
    sp.ctx = avcodec_alloc_context3(enc);
    if (sp.st == nullptr || sp.ctx == nullptr) {
      ok = false;
      break;
    }
    sp.ctx->width = sp.w;
    sp.ctx->height = sp.h;
    sp.ctx->pix_fmt = sp.fmt;
    sp.ctx->time_base = AVRational{1, 25};
    if (avcodec_open2(sp.ctx, enc, nullptr) < 0) {
      ok = false;
      break;
    }
    avcodec_parameters_from_context(sp.st->codecpar, sp.ctx);
    sp.st->time_base = sp.ctx->time_base;
    sp.st->disposition = sp.disposition;
  }

  if (ok) {
    ok = (avio_open(&fmt_ctx->pb, out_path.string().c_str(), AVIO_FLAG_WRITE) == 0) &&
         (avformat_write_header(fmt_ctx, nullptr) == 0);
  }

  AVPacket* pkt = av_packet_alloc();
  for (int idx = 0; ok && idx < 3; ++idx) {
    auto& sp = specs[idx];
    AVFrame* fr = av_frame_alloc();
    fr->format = sp.fmt;
    fr->width = sp.w;
    fr->height = sp.h;
    ok = (av_frame_get_buffer(fr, 32) == 0);
    if (ok) {
      if (sp.fmt == AV_PIX_FMT_GRAY8) {
        for (int y = 0; y < sp.h; ++y) {
          std::memset(fr->data[0] + y * fr->linesize[0], (idx == 0) ? 40 : 200,
                      static_cast<std::size_t>(sp.w));
        }
      } else {
        // BGRA: B=30, G=220, R=20, A=255 -> 纯绿色主图
        for (int y = 0; y < sp.h; ++y) {
          std::uint8_t* row = fr->data[0] + y * fr->linesize[0];
          for (int x = 0; x < sp.w; ++x) {
            row[x * 4 + 0] = 30;
            row[x * 4 + 1] = 220;
            row[x * 4 + 2] = 20;
            row[x * 4 + 3] = 255;
          }
        }
      }
      fr->pts = 0;
      avcodec_send_frame(sp.ctx, fr);
      avcodec_send_frame(sp.ctx, nullptr);
      while (avcodec_receive_packet(sp.ctx, pkt) == 0) {
        av_packet_rescale_ts(pkt, sp.ctx->time_base, sp.st->time_base);
        pkt->stream_index = sp.st->index;
        av_interleaved_write_frame(fmt_ctx, pkt);
        av_packet_unref(pkt);
      }
    }
    av_frame_free(&fr);
  }
  if (ok) {
    ok = (av_write_trailer(fmt_ctx) == 0);
  }

  av_packet_free(&pkt);
  if (fmt_ctx->pb != nullptr) {
    avio_closep(&fmt_ctx->pb);
  }
  for (auto& sp : specs) {
    if (sp.ctx != nullptr) {
      avcodec_free_context(&sp.ctx);
    }
  }
  avformat_free_context(fmt_ctx);
  return ok;
}

// ─── 3 帧 APNG 夹具生成器 ───

bool write_3frame_apng(const std::filesystem::path& out_path) {
  const AVCodec* enc = avcodec_find_encoder(AV_CODEC_ID_APNG);
  if (enc == nullptr) {
    return false;
  }
  AVFormatContext* fmt_ctx = nullptr;
  if (avformat_alloc_output_context2(&fmt_ctx, nullptr, "apng", out_path.string().c_str()) < 0 ||
      fmt_ctx == nullptr) {
    return false;
  }
  AVStream* st = avformat_new_stream(fmt_ctx, nullptr);
  if (st == nullptr) {
    avformat_free_context(fmt_ctx);
    return false;
  }
  AVCodecContext* ctx = avcodec_alloc_context3(enc);
  ctx->width = 16;
  ctx->height = 16;
  ctx->pix_fmt = AV_PIX_FMT_RGBA;
  ctx->time_base = AVRational{1, 10};
  ctx->framerate = AVRational{10, 1};
  if (avcodec_open2(ctx, enc, nullptr) < 0) {
    avcodec_free_context(&ctx);
    avformat_free_context(fmt_ctx);
    return false;
  }
  avcodec_parameters_from_context(st->codecpar, ctx);
  st->time_base = ctx->time_base;
  st->avg_frame_rate = ctx->framerate;

  bool ok = (avio_open(&fmt_ctx->pb, out_path.string().c_str(), AVIO_FLAG_WRITE) == 0) &&
            (avformat_write_header(fmt_ctx, nullptr) == 0);

  AVFrame* frame = av_frame_alloc();
  AVPacket* pkt = av_packet_alloc();
  frame->format = AV_PIX_FMT_RGBA;
  frame->width = 16;
  frame->height = 16;
  ok = ok && (av_frame_get_buffer(frame, 32) == 0);

  const std::array<std::array<std::uint8_t, 4>, 3> colors = {{
      {220U, 20U, 20U, 255U},   // Frame 0: 红
      {20U, 220U, 20U, 200U},   // Frame 1: 半透明绿
      {20U, 20U, 220U, 255U},   // Frame 2: 蓝
  }};

  auto drain = [&]() -> bool {
    for (;;) {
      const int r = avcodec_receive_packet(ctx, pkt);
      if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) {
        return true;
      }
      if (r < 0) {
        return false;
      }
      if (pkt->duration <= 0) {
        pkt->duration = 1;
      }
      av_packet_rescale_ts(pkt, ctx->time_base, st->time_base);
      pkt->stream_index = st->index;
      const int wr = av_interleaved_write_frame(fmt_ctx, pkt);
      av_packet_unref(pkt);
      if (wr < 0) {
        return false;
      }
    }
  };

  for (int i = 0; ok && i < 3; ++i) {
    if (av_frame_make_writable(frame) < 0) {
      ok = false;
      break;
    }
    for (int y = 0; y < 16; ++y) {
      std::uint8_t* row = frame->data[0] + y * frame->linesize[0];
      for (int x = 0; x < 16; ++x) {
        row[x * 4 + 0] = colors[static_cast<std::size_t>(i)][0];
        row[x * 4 + 1] = colors[static_cast<std::size_t>(i)][1];
        row[x * 4 + 2] = colors[static_cast<std::size_t>(i)][2];
        row[x * 4 + 3] = colors[static_cast<std::size_t>(i)][3];
      }
    }
    frame->pts = i;
    if (avcodec_send_frame(ctx, frame) < 0 || !drain()) {
      ok = false;
      break;
    }
  }
  if (ok) {
    ok = (avcodec_send_frame(ctx, nullptr) >= 0) && drain() && (av_write_trailer(fmt_ctx) == 0);
  }

  av_packet_free(&pkt);
  av_frame_free(&frame);
  if (fmt_ctx->pb != nullptr) {
    avio_closep(&fmt_ctx->pb);
  }
  avcodec_free_context(&ctx);
  avformat_free_context(fmt_ctx);
  return ok;
}

// ─── 零外部依赖的 RFC 9649 VP8L 单色帧 + Animated WebP 容器生成器 ───

void append_u24_le(std::vector<std::uint8_t>& out, std::uint32_t v) {
  out.push_back(static_cast<std::uint8_t>(v & 0xFFU));
  out.push_back(static_cast<std::uint8_t>((v >> 8U) & 0xFFU));
  out.push_back(static_cast<std::uint8_t>((v >> 16U) & 0xFFU));
}

void append_u32_le(std::vector<std::uint8_t>& out, std::uint32_t v) {
  out.push_back(static_cast<std::uint8_t>(v & 0xFFU));
  out.push_back(static_cast<std::uint8_t>((v >> 8U) & 0xFFU));
  out.push_back(static_cast<std::uint8_t>((v >> 16U) & 0xFFU));
  out.push_back(static_cast<std::uint8_t>((v >> 24U) & 0xFFU));
}

void append_riff_chunk(std::vector<std::uint8_t>& out, const char (&fourcc)[5],
                       const std::vector<std::uint8_t>& payload) {
  out.insert(out.end(), fourcc, fourcc + 4);
  append_u32_le(out, static_cast<std::uint32_t>(payload.size()));
  out.insert(out.end(), payload.begin(), payload.end());
  if ((payload.size() & 1U) != 0U) {
    out.push_back(0U);
  }
}

struct LsbBitWriter {
  std::vector<std::uint8_t> bytes;
  std::uint64_t accum = 0ULL;
  int bits = 0;

  void write(std::uint32_t v, int count) {
    accum |= (static_cast<std::uint64_t>(v) & ((1ULL << count) - 1ULL)) << bits;
    bits += count;
    while (bits >= 8) {
      bytes.push_back(static_cast<std::uint8_t>(accum & 0xFFU));
      accum >>= 8U;
      bits -= 8;
    }
  }

  void flush() {
    if (bits > 0) {
      bytes.push_back(static_cast<std::uint8_t>(accum & 0xFFU));
      accum = 0ULL;
      bits = 0;
    }
  }
};

// 生成标准无损 VP8L 负载：任意宽高纯色 RGBA（每通道 1-symbol 简单 Huffman 树，0 bit/px）。
std::vector<std::uint8_t> build_vp8l_solid_payload(std::uint32_t w, std::uint32_t h,
                                                   std::uint8_t r, std::uint8_t g, std::uint8_t b,
                                                   std::uint8_t a) {
  std::vector<std::uint8_t> payload;
  payload.push_back(0x2FU);  // VP8L signature
  const std::uint32_t header =
      ((w - 1U) & 0x3FFFU) | (((h - 1U) & 0x3FFFU) << 14U) | (1U << 28U);  // alpha_is_used = 1
  append_u32_le(payload, header);

  LsbBitWriter bw;
  bw.write(0U, 1);  // no transform
  bw.write(0U, 1);  // no color cache
  bw.write(0U, 1);  // no meta huffman
  auto write_simple_8bit = [&](std::uint8_t sym) {
    bw.write(1U, 1);  // simple code
    bw.write(0U, 1);  // num_symbols - 1 = 0
    bw.write(1U, 1);  // is_first_8bits = 1
    bw.write(sym, 8);
  };
  write_simple_8bit(g);  // Green
  write_simple_8bit(r);  // Red
  write_simple_8bit(b);  // Blue
  write_simple_8bit(a);  // Alpha
  // Distance code: 1 symbol = 0
  bw.write(1U, 1);
  bw.write(0U, 1);
  bw.write(0U, 1);
  bw.write(0U, 1);
  bw.flush();
  // 追加 2 字节零填充确保读取器剩余位充裕。
  bw.bytes.push_back(0U);
  bw.bytes.push_back(0U);

  payload.insert(payload.end(), bw.bytes.begin(), bw.bytes.end());
  return payload;
}

bool write_3frame_animated_webp(const std::filesystem::path& out_path) {
  std::vector<std::uint8_t> body;
  body.insert(body.end(), {'W', 'E', 'B', 'P'});

  // VP8X: Animation (0x02) + Alpha (0x10), canvas 16x16
  std::vector<std::uint8_t> vp8x;
  vp8x.push_back(0x12U);
  vp8x.push_back(0U);
  vp8x.push_back(0U);
  vp8x.push_back(0U);
  append_u24_le(vp8x, 15U);
  append_u24_le(vp8x, 15U);
  append_riff_chunk(body, "VP8X", vp8x);

  // ANIM: 透明背景色 BGRA(0,0,0,0), loop_count=0
  std::vector<std::uint8_t> anim{0U, 0U, 0U, 0U, 0U, 0U};
  append_riff_chunk(body, "ANIM", anim);

  auto add_anmf = [&](std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h,
                      std::uint32_t dur_ms, bool do_not_blend, bool dispose_to_bg, std::uint8_t r,
                      std::uint8_t g, std::uint8_t b, std::uint8_t a) {
    std::vector<std::uint8_t> anmf;
    append_u24_le(anmf, x / 2U);
    append_u24_le(anmf, y / 2U);
    append_u24_le(anmf, w - 1U);
    append_u24_le(anmf, h - 1U);
    append_u24_le(anmf, dur_ms);
    const std::uint8_t flags =
        static_cast<std::uint8_t>((do_not_blend ? 0x02U : 0x00U) | (dispose_to_bg ? 0x01U : 0x00U));
    anmf.push_back(flags);
    const std::vector<std::uint8_t> vp8l = build_vp8l_solid_payload(w, h, r, g, b, a);
    append_riff_chunk(anmf, "VP8L", vp8l);
    append_riff_chunk(body, "ANMF", anmf);
  };

  // Frame 0: 全画布 16x16 不透明红 (200, 20, 20, 255), overwrite, keep
  add_anmf(0U, 0U, 16U, 16U, 100U, /*do_not_blend=*/true, /*dispose_to_bg=*/false, 200U, 20U, 20U,
           255U);
  // Frame 1: 局部 8x8 @(4,4) 半透明蓝 (0, 0, 255, 128), alpha-blend, dispose-to-bg
  add_anmf(4U, 4U, 8U, 8U, 100U, /*do_not_blend=*/false, /*dispose_to_bg=*/true, 0U, 0U, 255U,
           128U);
  // Frame 2: 局部 4x4 @(0,0) 不透明绿 (0, 220, 0, 255), overwrite, keep
  add_anmf(0U, 0U, 4U, 4U, 100U, /*do_not_blend=*/true, /*dispose_to_bg=*/false, 0U, 220U, 0U,
           255U);

  std::vector<std::uint8_t> riff;
  riff.insert(riff.end(), {'R', 'I', 'F', 'F'});
  append_u32_le(riff, static_cast<std::uint32_t>(body.size()));
  riff.insert(riff.end(), body.begin(), body.end());

  std::ofstream out(out_path, std::ios::binary);
  out.write(reinterpret_cast<const char*>(riff.data()), static_cast<std::streamsize>(riff.size()));
  return out.good();
}

bool write_still_webp(const std::filesystem::path& out_path) {
  std::vector<std::uint8_t> body;
  body.insert(body.end(), {'W', 'E', 'B', 'P'});
  append_riff_chunk(body, "VP8L", build_vp8l_solid_payload(8U, 8U, 100U, 150U, 200U, 255U));
  std::vector<std::uint8_t> riff;
  riff.insert(riff.end(), {'R', 'I', 'F', 'F'});
  append_u32_le(riff, static_cast<std::uint32_t>(body.size()));
  riff.insert(riff.end(), body.begin(), body.end());
  std::ofstream out(out_path, std::ios::binary);
  out.write(reinterpret_cast<const char*>(riff.data()), static_cast<std::streamsize>(riff.size()));
  return out.good();
}

// 从已打开的 reader + 已配置的 decoder 连续解码所有剩余帧。
std::vector<DecodedFrame> decode_all_frames(MediaStreamReader& reader,
                                            FFmpegSoftVideoDecoder& decoder) {
  std::vector<DecodedFrame> frames;
  VideoToken tok;
  for (int guard = 0; guard < 64; ++guard) {
    auto pkt = yacut::core::sync_wait(reader.next_packet(StreamKind::video));
    if (!pkt) {
      if (pkt.error() == ErrorCode::container_eof) {
        static_cast<void>(decoder.signal_end_of_stream());
        for (;;) {
          auto drained = yacut::core::sync_wait(decoder.retrieve(tok));
          if (!drained) {
            break;
          }
          frames.push_back(std::move(drained.value()));
        }
      }
      break;
    }
    if (!decoder.submit_packet(pkt.value()).ok()) {
      break;
    }
    for (;;) {
      auto fr = yacut::core::sync_wait(decoder.retrieve(tok));
      if (!fr) {
        break;
      }
      frames.push_back(std::move(fr.value()));
    }
  }
  return frames;
}

}  // namespace

TEST(IccProfileTest, ParsesDisplayP3AndConvertsAccuratelyPreservingAlpha) {
  const std::vector<std::uint8_t> p3_bytes = build_display_p3_icc();
  const auto parsed = parse_rgb_icc_profile(p3_bytes);
  ASSERT_TRUE(parsed.has_value());
  const IccRgbProfile& profile = *parsed;
  EXPECT_TRUE(profile.valid);
  EXPECT_FALSE(is_effectively_srgb(profile));
  EXPECT_NEAR(profile.rgb_to_linear_srgb[0][0], 1.2249, 0.02);
  EXPECT_NEAR(profile.rgb_to_linear_srgb[0][1], -0.2249, 0.02);

  // BGRA8: [0] 纯 P3 红 (a=180), [1] 色域内 P3 暖红 (a=255), [2] 中性灰 (a=200)
  std::vector<std::uint8_t> bgra{
      0U,   0U,   255U, 180U,  // P3 pure red
      100U, 100U, 200U, 255U,  // P3 in-gamut warm red
      128U, 128U, 128U, 200U,  // neutral gray
  };
  apply_icc_to_bgra8(bgra.data(), 3U, profile, /*preserve_straight_alpha=*/true);

  // 纯 P3 红经亮度保持软色域裁剪后区别于未转换的 (0, 0, 255)，且保留 Alpha=180。
  EXPECT_TRUE(bgra[2] >= 240U);
  EXPECT_TRUE(bgra[0] > 0U || bgra[1] > 0U || bgra[2] < 255U);
  EXPECT_EQ(bgra[3], 180U);

  // 色域内 P3 暖红在 sRGB 中应更饱和（R 升高、G 降低）。
  EXPECT_TRUE(bgra[6] > 208U);
  EXPECT_TRUE(bgra[5] < 97U);
  EXPECT_EQ(bgra[7], 255U);

  // 中性灰保持中性且保留 Alpha=200。
  EXPECT_NEAR(bgra[8], 128.0, 2.0);
  EXPECT_NEAR(bgra[9], 128.0, 2.0);
  EXPECT_NEAR(bgra[10], 128.0, 2.0);
  EXPECT_EQ(bgra[11], 200U);
}

TEST(IccProfileTest, RecognizesSrgbCurvAndRejectsMalformedProfiles) {
  const std::vector<std::uint8_t> srgb_bytes = build_srgb_icc();
  const auto srgb = parse_rgb_icc_profile(srgb_bytes);
  ASSERT_TRUE(srgb.has_value());
  EXPECT_TRUE(is_effectively_srgb(*srgb));

  std::vector<std::uint8_t> gray{128U, 128U, 128U, 200U};
  apply_icc_to_bgra8(gray.data(), 1U, *srgb);
  EXPECT_NEAR(gray[0], 128.0, 1.0);
  EXPECT_NEAR(gray[1], 128.0, 1.0);
  EXPECT_NEAR(gray[2], 128.0, 1.0);
  EXPECT_EQ(gray[3], 200U);

  // curv count=0（线性 TRC）与 sRGB 区分，且线性 0.5 映射到 sRGB ~188。
  const std::vector<std::uint8_t> lin_bytes = build_rgb_icc_profile(
      {0.4360747, 0.2225045, 0.0139322}, {0.3850649, 0.7168786, 0.0971045},
      {0.1430804, 0.0606169, 0.7141733}, make_curv_identity_tag());
  const auto lin = parse_rgb_icc_profile(lin_bytes);
  ASSERT_TRUE(lin.has_value());
  EXPECT_FALSE(is_effectively_srgb(*lin));
  std::vector<std::uint8_t> lin_mid{128U, 128U, 128U, 255U};
  apply_icc_to_bgra8(lin_mid.data(), 1U, *lin);
  EXPECT_NEAR(lin_mid[2], 188.0, 3.0);

  // curv count=1（u8Fixed8 gamma 2.2）与 curv count=16（16-bit LUT）均正常解析。
  EXPECT_TRUE(parse_rgb_icc_profile(build_rgb_icc_profile(
                                        {0.4360747, 0.2225045, 0.0139322},
                                        {0.3850649, 0.7168786, 0.0971045},
                                        {0.1430804, 0.0606169, 0.7141733}, make_curv_gamma_tag(2.2)))
                  .has_value());
  EXPECT_TRUE(parse_rgb_icc_profile(build_rgb_icc_profile(
                                        {0.4360747, 0.2225045, 0.0139322},
                                        {0.3850649, 0.7168786, 0.0971045},
                                        {0.1430804, 0.0606169, 0.7141733},
                                        make_curv_lut_tag(16U, 2.2)))
                  .has_value());

  // 畸形与截断数据必须安全返回 std::nullopt。
  const std::vector<std::uint8_t> empty_blob;
  EXPECT_FALSE(parse_rgb_icc_profile(empty_blob).has_value());
  const std::vector<std::uint8_t> short_blob(64U, 0U);
  EXPECT_FALSE(parse_rgb_icc_profile(short_blob).has_value());

  std::vector<std::uint8_t> bad_sig = srgb_bytes;
  bad_sig[36] = 'X';
  EXPECT_FALSE(parse_rgb_icc_profile(bad_sig).has_value());

  std::vector<std::uint8_t> cmyk = srgb_bytes;
  write_fourcc(cmyk, 16U, "CMYK");
  EXPECT_FALSE(parse_rgb_icc_profile(cmyk).has_value());

  std::vector<std::uint8_t> truncated(srgb_bytes.begin(), srgb_bytes.begin() + 180);
  EXPECT_FALSE(parse_rgb_icc_profile(truncated).has_value());
}

TEST(SoftImageDecoderIccAnd10BitTest, AppliesDisplayP3IccFromPngAndDecodes10BitAndMultiStream) {
  TempDir dir("icc_10bit");

  // 1. 内嵌 Display P3 iCCP 的 PNG 与无 ICC 的同像素 PNG 对比。
  std::vector<std::uint8_t> rgba(4U * 4U * 4U);
  for (std::size_t i = 0; i < 16U; ++i) {
    rgba[i * 4U + 0U] = 200U;
    rgba[i * 4U + 1U] = 100U;
    rgba[i * 4U + 2U] = 100U;
    rgba[i * 4U + 3U] = 210U;
  }
  const std::filesystem::path plain_png = dir.path / "plain.png";
  const std::filesystem::path p3_png = dir.path / "p3.png";
  const std::vector<std::uint8_t> p3_icc = build_display_p3_icc();
  ASSERT_TRUE(write_rgba_png_with_optional_icc(plain_png, 4, 4, rgba, nullptr));
  ASSERT_TRUE(write_rgba_png_with_optional_icc(p3_png, 4, 4, rgba, &p3_icc));

  FFmpegSoftImageDecoder decoder;
  const Expected<DecodedImage> plain_img = decoder.decode_file(plain_png.string());
  const Expected<DecodedImage> p3_img = decoder.decode_file(p3_png.string());
  ASSERT_TRUE(plain_img.has_value());
  ASSERT_TRUE(p3_img.has_value());
  EXPECT_EQ(p3_img.value().format, PixelFormat::bgra8);
  EXPECT_EQ(p3_img.value().color.primaries, ColorPrimaries::bt709);
  EXPECT_EQ(p3_img.value().color.transfer, TransferFunction::srgb);

  const auto* plain_px = plain_img.value().frame.as<std::uint8_t>();
  const auto* p3_px = p3_img.value().frame.as<std::uint8_t>();
  EXPECT_EQ(plain_px[2], 200U);
  EXPECT_EQ(plain_px[3], 210U);
  EXPECT_TRUE(p3_px[2] > plain_px[2] + 8U);
  EXPECT_TRUE(p3_px[1] + 3U < plain_px[1]);
  EXPECT_EQ(p3_px[3], 210U);

  // 2. 10-bit YUV420P10LE BT.2020 NCL + PQ HDR 帧 → 色调映射到 sRGB BGRA8。
  const std::filesystem::path hdr_path = dir.path / "hdr_10bit_pq.mkv";
  ASSERT_TRUE(write_single_frame_mkv_ffv1(hdr_path, AV_PIX_FMT_YUV420P10LE, 8, 8,
                                          AVCOL_PRI_BT2020, AVCOL_TRC_SMPTE2084,
                                          AVCOL_SPC_BT2020_NCL, AVCOL_RANGE_MPEG, {560U, 512U, 512U}));
  const Expected<DecodedImage> hdr_img = decoder.decode_file(hdr_path.string());
  ASSERT_TRUE(hdr_img.has_value());
  EXPECT_EQ(hdr_img.value().width, 8U);
  EXPECT_EQ(hdr_img.value().height, 8U);
  EXPECT_EQ(hdr_img.value().color.primaries, ColorPrimaries::bt709);
  EXPECT_EQ(hdr_img.value().color.transfer, TransferFunction::srgb);
  const auto* hdr_px = hdr_img.value().frame.as<std::uint8_t>();
  // PQ ~560/1023（中性灰 ~160 nits）经 BT.2390 映射到 SDR 中高亮度灰阶，无洗白或发黑。
  EXPECT_TRUE(hdr_px[2] >= 140U && hdr_px[2] <= 245U);
  EXPECT_NEAR(hdr_px[0], hdr_px[2], 3.0);
  EXPECT_NEAR(hdr_px[1], hdr_px[2], 3.0);
  EXPECT_EQ(hdr_px[3], 255U);

  // 3. 10-bit GBRP10LE + CICP Display P3 → 色域映射到 sRGB BGRA8。
  const std::filesystem::path gbrp10_path = dir.path / "p3_gbrp10.mkv";
  ASSERT_TRUE(write_single_frame_mkv_ffv1(gbrp10_path, AV_PIX_FMT_GBRP10LE, 8, 8,
                                          AVCOL_PRI_SMPTE432, AVCOL_TRC_IEC61966_2_1, AVCOL_SPC_RGB,
                                          AVCOL_RANGE_JPEG, {800U, 400U, 400U}));
  const Expected<DecodedImage> gbrp_img = decoder.decode_file(gbrp10_path.string());
  ASSERT_TRUE(gbrp_img.has_value());
  const auto* gbrp_px = gbrp_img.value().frame.as<std::uint8_t>();
  EXPECT_TRUE(gbrp_px[2] > 208U);
  EXPECT_TRUE(gbrp_px[1] < 97U);
  EXPECT_EQ(gbrp_px[3], 255U);

  // 4. 多流容器主图挑选：跳过缩略图与单通道辅助流，精准命中 16x16 绿色主图流。
  const std::filesystem::path multi_path = dir.path / "multi_stream_image.mkv";
  ASSERT_TRUE(write_multi_stream_image_fixture(multi_path));
  const Expected<DecodedImage> multi_img = decoder.decode_file(multi_path.string());
  ASSERT_TRUE(multi_img.has_value());
  EXPECT_EQ(multi_img.value().width, 16U);
  EXPECT_EQ(multi_img.value().height, 16U);
  const auto* multi_px = multi_img.value().frame.as<std::uint8_t>();
  EXPECT_TRUE(multi_px[1] > multi_px[2] + 100U);  // 绿色主图
  EXPECT_TRUE(multi_px[1] > multi_px[0] + 100U);
}

TEST(AnimatedApngAndWebPTest, ProbesDecodesAndSeeksMultiFrameApng) {
  TempDir dir("apng");
  const std::filesystem::path apng_path = dir.path / "anim.apng";
  if (!write_3frame_apng(apng_path)) {
    std::printf("    [SKIP] APNG encoder/muxer unavailable in this FFmpeg build\n");
    return;
  }

  const Expected<MediaProbe> probed = probe_media(apng_path.string());
  ASSERT_TRUE(probed.has_value());
  EXPECT_EQ(probed.value().kind, MediaKind::video);
  ASSERT_TRUE(probed.value().video.has_value());
  EXPECT_EQ(probed.value().video->codec_name, "apng");
  EXPECT_EQ(probed.value().width, 16U);
  EXPECT_EQ(probed.value().height, 16U);
  EXPECT_TRUE(probed.value().duration.count() > 0);
  EXPECT_TRUE(probed.value().video->fps.num > 0U);

  ReaderOptions ropts;
  ropts.subscribed_kinds = 1U << static_cast<unsigned>(StreamKind::video);
  MediaStreamReader reader(ropts);
  auto opened = reader.open(apng_path.string());
  ASSERT_TRUE(opened.has_value());

  const StreamInfo* vs = nullptr;
  for (const auto& s : opened.value().streams) {
    if (s.kind == StreamKind::video) {
      vs = &s;
      break;
    }
  }
  ASSERT_TRUE(vs != nullptr);
  EXPECT_EQ(vs->video.codec_name, "apng");

  FFmpegSoftVideoDecoder decoder;
  EXPECT_TRUE(decoder.supports_codec("apng"));
  DecoderConfig cfg;
  cfg.selected_capabilities.codec = vs->video.codec_name;
  cfg.width = vs->video.width;
  cfg.height = vs->video.height;
  cfg.bitstream_format = vs->video.bitstream_format;
  cfg.has_alpha = vs->video.has_alpha;
  cfg.extradata = vs->video.extradata;
  cfg.output_color = vs->video.color;
  ASSERT_TRUE(decoder.configure(cfg).ok());

  const std::vector<DecodedFrame> frames = decode_all_frames(reader, decoder);
  ASSERT_EQ(frames.size(), 3U);
  EXPECT_EQ(frames[0].pixel_format, DecodedPixelFormat::rgba8);
  EXPECT_TRUE(frames[0].pts < frames[1].pts);
  EXPECT_TRUE(frames[1].pts < frames[2].pts);

  const auto* f0 = frames[0].frame.as<std::uint8_t>();
  const auto* f1 = frames[1].frame.as<std::uint8_t>();
  const auto* f2 = frames[2].frame.as<std::uint8_t>();
  // Frame 0 红，Frame 1 半透明绿，Frame 2 蓝
  EXPECT_EQ(f0[0], 220U);
  EXPECT_EQ(f0[1], 20U);
  EXPECT_EQ(f0[3], 255U);
  EXPECT_EQ(f1[1], 220U);
  EXPECT_EQ(f1[3], 200U);
  EXPECT_EQ(f2[2], 220U);
  EXPECT_EQ(f2[3], 255U);

  // Seek 后可重新干净解码全部帧。
  ASSERT_TRUE(reader.seek(std::chrono::milliseconds(150)).ok());
  ASSERT_TRUE(decoder.flush().ok());
  const std::vector<DecodedFrame> after_seek = decode_all_frames(reader, decoder);
  ASSERT_EQ(after_seek.size(), 3U);
  const auto* s0 = after_seek[0].frame.as<std::uint8_t>();
  const auto* s2 = after_seek[2].frame.as<std::uint8_t>();
  EXPECT_EQ(s0[0], 220U);
  EXPECT_EQ(s2[2], 220U);
}

TEST(AnimatedApngAndWebPTest, ProbesDecodesCompositesAndSeeksAnimatedWebP) {
  TempDir dir("webp_anim");
  const std::filesystem::path anim_path = dir.path / "sticker.webp";
  const std::filesystem::path still_path = dir.path / "still.webp";
  ASSERT_TRUE(write_3frame_animated_webp(anim_path));
  ASSERT_TRUE(write_still_webp(still_path));

  EXPECT_TRUE(is_animated_webp_file(anim_path.string()));
  EXPECT_FALSE(is_animated_webp_file(still_path.string()));

  const Expected<MediaProbe> probed = probe_media(anim_path.string());
  ASSERT_TRUE(probed.has_value());
  EXPECT_EQ(probed.value().kind, MediaKind::video);
  ASSERT_TRUE(probed.value().video.has_value());
  EXPECT_EQ(probed.value().video->codec_name, "webp_anim");
  EXPECT_EQ(probed.value().width, 16U);
  EXPECT_EQ(probed.value().height, 16U);
  EXPECT_EQ(probed.value().duration, std::chrono::milliseconds(300));
  EXPECT_EQ(probed.value().video->fps.num, 10U);
  EXPECT_EQ(probed.value().video->fps.den, 1U);
  EXPECT_TRUE(probed.value().video->has_alpha);

  ReaderOptions ropts;
  ropts.subscribed_kinds = 1U << static_cast<unsigned>(StreamKind::video);
  MediaStreamReader reader(ropts);
  auto opened = reader.open(anim_path.string());
  ASSERT_TRUE(opened.has_value());
  ASSERT_EQ(opened.value().streams.size(), 1U);
  const StreamInfo& vs = opened.value().streams[0];
  EXPECT_EQ(vs.video.codec_name, "webp_anim");
  EXPECT_EQ(reader.video_keyframes().size(), 3U);

  FFmpegSoftVideoDecoder decoder;
  EXPECT_TRUE(decoder.supports_codec("webp_anim"));
  DecoderConfig cfg;
  cfg.selected_capabilities.codec = vs.video.codec_name;
  cfg.width = vs.video.width;
  cfg.height = vs.video.height;
  cfg.bitstream_format = vs.video.bitstream_format;
  cfg.has_alpha = vs.video.has_alpha;
  cfg.output_color = vs.video.color;
  ASSERT_TRUE(decoder.configure(cfg).ok());

  const std::vector<DecodedFrame> frames = decode_all_frames(reader, decoder);
  ASSERT_EQ(frames.size(), 3U);
  EXPECT_EQ(frames[0].pts, std::chrono::milliseconds(0));
  EXPECT_EQ(frames[1].pts, std::chrono::milliseconds(100));
  EXPECT_EQ(frames[2].pts, std::chrono::milliseconds(200));
  EXPECT_EQ(frames[0].pixel_format, DecodedPixelFormat::rgba8);

  auto px_at = [](const DecodedFrame& fr, std::uint32_t x, std::uint32_t y) -> const std::uint8_t* {
    return fr.frame.as<std::uint8_t>() + (static_cast<std::size_t>(y) * fr.width + x) * 4U;
  };

  // Frame 0: 全红 (200, 20, 20, 255)
  const auto* f0_center = px_at(frames[0], 6U, 6U);
  EXPECT_EQ(f0_center[0], 200U);
  EXPECT_EQ(f0_center[1], 20U);
  EXPECT_EQ(f0_center[2], 20U);
  EXPECT_EQ(f0_center[3], 255U);

  // Frame 1: (0,0) 保持红，(6,6) 为半透明蓝 (0,0,255,128) 与红底 Porter-Duff 混合结果 ~(100,10,138,255)
  const auto* f1_corner = px_at(frames[1], 0U, 0U);
  EXPECT_EQ(f1_corner[0], 200U);
  EXPECT_EQ(f1_corner[3], 255U);
  const auto* f1_blend = px_at(frames[1], 6U, 6U);
  EXPECT_NEAR(f1_blend[0], 100.0, 3.0);
  EXPECT_NEAR(f1_blend[1], 10.0, 3.0);
  EXPECT_NEAR(f1_blend[2], 138.0, 3.0);
  EXPECT_EQ(f1_blend[3], 255U);

  // Frame 2: (1,1) 绿 (0,220,0,255)，(6,6) 因 Frame 1 dispose=1 被清为透明 (0,0,0,0)，(14,14) 仍保持红
  const auto* f2_tl = px_at(frames[2], 1U, 1U);
  EXPECT_EQ(f2_tl[0], 0U);
  EXPECT_EQ(f2_tl[1], 220U);
  EXPECT_EQ(f2_tl[2], 0U);
  EXPECT_EQ(f2_tl[3], 255U);
  const auto* f2_disposed = px_at(frames[2], 6U, 6U);
  EXPECT_EQ(f2_disposed[0], 0U);
  EXPECT_EQ(f2_disposed[1], 0U);
  EXPECT_EQ(f2_disposed[2], 0U);
  EXPECT_EQ(f2_disposed[3], 0U);
  const auto* f2_br = px_at(frames[2], 14U, 14U);
  EXPECT_EQ(f2_br[0], 200U);
  EXPECT_EQ(f2_br[1], 20U);
  EXPECT_EQ(f2_br[2], 20U);
  EXPECT_EQ(f2_br[3], 255U);

  // Seek 到 200ms：精确重建画布并直接吐出 Frame 2（含 disposal 与未清理区域）。
  ASSERT_TRUE(reader.seek(std::chrono::milliseconds(200)).ok());
  ASSERT_TRUE(decoder.flush().ok());
  const std::vector<DecodedFrame> seek2 = decode_all_frames(reader, decoder);
  ASSERT_EQ(seek2.size(), 1U);
  EXPECT_EQ(seek2[0].pts, std::chrono::milliseconds(200));
  EXPECT_EQ(px_at(seek2[0], 1U, 1U)[1], 220U);
  EXPECT_EQ(px_at(seek2[0], 6U, 6U)[3], 0U);
  EXPECT_EQ(px_at(seek2[0], 14U, 14U)[0], 200U);

  // Seek 回 100ms：精确重建 Frame 0 -> Frame 1 的混合状态。
  ASSERT_TRUE(reader.seek(std::chrono::milliseconds(100)).ok());
  ASSERT_TRUE(decoder.flush().ok());
  const std::vector<DecodedFrame> seek1 = decode_all_frames(reader, decoder);
  ASSERT_EQ(seek1.size(), 2U);
  EXPECT_EQ(seek1[0].pts, std::chrono::milliseconds(100));
  EXPECT_NEAR(px_at(seek1[0], 6U, 6U)[0], 100.0, 3.0);
  EXPECT_NEAR(px_at(seek1[0], 6U, 6U)[2], 138.0, 3.0);
}
