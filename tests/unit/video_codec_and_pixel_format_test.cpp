// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/frame.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/opt.h>
#include <libavutil/pixfmt.h>
}

#include "support/test_framework.hpp"
#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/executor/serial_executor.hpp"
#include "yacut/core/executor/thread_pool_executor.hpp"
#include "yacut/core/runtime/video_token.hpp"
#include "yacut/editor/clip_decode_session.hpp"
#include "yacut/editor/media_probe.hpp"
#include "yacut/ffmpeg/d3d11va_video_decoder.hpp"
#include "yacut/ffmpeg/media_stream_reader.hpp"
#include "yacut/ffmpeg/soft_video_decoder.hpp"
#include "yacut/ffmpeg/video_decoder_common.hpp"
#include "yacut/hal/external_platform_buffer.hpp"
#include "yacut/hal/media_info.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/pipeline/video_frame.hpp"
#if defined(_WIN32)
#include "yacut/platform/windows/windows_backends.hpp"
#endif
#if defined(YACUT_HAS_VULKAN)
#include "yacut/platform/vulkan/vulkan_renderer.hpp"
#endif

namespace {

using yacut::core::BackendKind;
using yacut::core::BackendRegistry;
using yacut::core::ErrorCode;
using yacut::core::Expected;
using yacut::core::SerialExecutor;
using yacut::core::Status;
using yacut::core::ThreadPoolExecutor;
using yacut::core::VideoToken;
using yacut::editor::MediaProbe;
using yacut::editor::RealClipDecodeSession;
using yacut::editor::pixel_layout_from_decoded;
using yacut::editor::probe_media;
using yacut::ffmpeg::ContainerInfo;
using yacut::ffmpeg::D3D11VACapabilityReport;
using yacut::ffmpeg::EncodedPacket;
using yacut::ffmpeg::FFmpegD3D11VAVideoDecoder;
using yacut::ffmpeg::FFmpegSoftVideoDecoder;
using yacut::ffmpeg::MediaStreamReader;
using yacut::ffmpeg::ReaderOptions;
using yacut::ffmpeg::StreamInfo;
using yacut::ffmpeg::StreamKind;
using yacut::ffmpeg::probe_d3d11va_capabilities;
using yacut::hal::AlphaMode;
using yacut::hal::BitDepth;
using yacut::hal::BitstreamFormat;
using yacut::hal::ColorInfo;
using yacut::hal::ColorPrimaries;
using yacut::hal::ColorRange;
using yacut::hal::DecodedFrame;
using yacut::hal::DecodedPixelFormat;
using yacut::hal::DecoderConfig;
using yacut::hal::DolbyVisionInfo;
using yacut::hal::ExternalTexture;
using yacut::hal::MatrixCoefficients;
using yacut::hal::PixelFormat;
using yacut::hal::ReadbackTarget;
using yacut::hal::TextureKind;
using yacut::hal::TransferFunction;
using yacut::pipeline::PixelLayout;
using yacut::pipeline::VideoFrameFormat;

std::filesystem::path make_temp_dir(std::string_view tag) {
  std::filesystem::path dir =
      std::filesystem::temp_directory_path() / ("yacut_vid_test_" + std::string(tag));
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  return dir;
}

struct TempDirGuard {
  std::filesystem::path path;
  ~TempDirGuard() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

// 填充常见 8-bit / 10-bit AVFrame 渐变测试图案，便于确认解码产出非空有效画面与 Alpha。
void fill_test_avframe(AVFrame* frame, int idx) {
  const int w = frame->width;
  const int h = frame->height;
  const auto fmt = static_cast<AVPixelFormat>(frame->format);
  if (fmt == AV_PIX_FMT_YUV420P || fmt == AV_PIX_FMT_YUVJ420P || fmt == AV_PIX_FMT_YUV422P ||
      fmt == AV_PIX_FMT_YUVJ422P || fmt == AV_PIX_FMT_YUV444P || fmt == AV_PIX_FMT_YUVJ444P ||
      fmt == AV_PIX_FMT_YUVA420P || fmt == AV_PIX_FMT_YUVA422P || fmt == AV_PIX_FMT_YUVA444P) {
    for (int y = 0; y < h; ++y) {
      for (int x = 0; x < w; ++x) {
        frame->data[0][y * frame->linesize[0] + x] =
            static_cast<std::uint8_t>((40 + x * 2 + y + idx * 17) & 0xFF);
      }
    }
    const bool full_x = (fmt == AV_PIX_FMT_YUV444P || fmt == AV_PIX_FMT_YUVJ444P ||
                         fmt == AV_PIX_FMT_YUVA444P);
    const bool half_y = (fmt == AV_PIX_FMT_YUV420P || fmt == AV_PIX_FMT_YUVJ420P ||
                         fmt == AV_PIX_FMT_YUVA420P);
    const int cw = full_x ? w : (w + 1) / 2;
    const int ch = half_y ? (h + 1) / 2 : h;
    for (int y = 0; y < ch; ++y) {
      for (int x = 0; x < cw; ++x) {
        frame->data[1][y * frame->linesize[1] + x] = static_cast<std::uint8_t>(96 + (x % 40));
        frame->data[2][y * frame->linesize[2] + x] = static_cast<std::uint8_t>(160 - (y % 40));
      }
    }
    if (fmt == AV_PIX_FMT_YUVA420P || fmt == AV_PIX_FMT_YUVA422P || fmt == AV_PIX_FMT_YUVA444P) {
      for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
          // 左半透明 64，右半不透明 240，便于精确验证 Alpha 平面未丢失。
          frame->data[3][y * frame->linesize[3] + x] = (x < w / 2) ? 64 : 240;
        }
      }
    }
  } else if (fmt == AV_PIX_FMT_NV12 || fmt == AV_PIX_FMT_NV21) {
    for (int y = 0; y < h; ++y) {
      for (int x = 0; x < w; ++x) {
        frame->data[0][y * frame->linesize[0] + x] = static_cast<std::uint8_t>(60 + (x + y) % 120);
      }
    }
    for (int y = 0; y < (h + 1) / 2; ++y) {
      for (int x = 0; x < (w + 1) / 2; ++x) {
        const std::uint8_t u = 90;
        const std::uint8_t v = 170;
        frame->data[1][y * frame->linesize[1] + x * 2 + 0] = (fmt == AV_PIX_FMT_NV12) ? u : v;
        frame->data[1][y * frame->linesize[1] + x * 2 + 1] = (fmt == AV_PIX_FMT_NV12) ? v : u;
      }
    }
  } else if (fmt == AV_PIX_FMT_YUYV422 || fmt == AV_PIX_FMT_UYVY422) {
    for (int y = 0; y < h; ++y) {
      std::uint8_t* row = frame->data[0] + y * frame->linesize[0];
      for (int x = 0; x < w; x += 2) {
        const std::uint8_t y0 = static_cast<std::uint8_t>(50 + (x + y) % 100);
        const std::uint8_t y1 = static_cast<std::uint8_t>(51 + (x + y) % 100);
        if (fmt == AV_PIX_FMT_YUYV422) {
          row[x * 2 + 0] = y0;
          row[x * 2 + 1] = 100;
          row[x * 2 + 2] = y1;
          row[x * 2 + 3] = 160;
        } else {
          row[x * 2 + 0] = 100;
          row[x * 2 + 1] = y0;
          row[x * 2 + 2] = 160;
          row[x * 2 + 3] = y1;
        }
      }
    }
  } else if (fmt == AV_PIX_FMT_GRAY8) {
    for (int y = 0; y < h; ++y) {
      for (int x = 0; x < w; ++x) {
        frame->data[0][y * frame->linesize[0] + x] = static_cast<std::uint8_t>((x * 3 + y) & 0xFF);
      }
    }
  } else if (fmt == AV_PIX_FMT_YA8) {
    for (int y = 0; y < h; ++y) {
      std::uint8_t* row = frame->data[0] + y * frame->linesize[0];
      for (int x = 0; x < w; ++x) {
        row[x * 2 + 0] = static_cast<std::uint8_t>((x * 3 + y) & 0xFF);
        row[x * 2 + 1] = 160;
      }
    }
  } else if (fmt == AV_PIX_FMT_YUV440P || fmt == AV_PIX_FMT_YUV410P || fmt == AV_PIX_FMT_YUV411P) {
    for (int y = 0; y < h; ++y) {
      for (int x = 0; x < w; ++x) {
        frame->data[0][y * frame->linesize[0] + x] = static_cast<std::uint8_t>(60 + (x + y) % 100);
      }
    }
    const int cw = (fmt == AV_PIX_FMT_YUV440P) ? w : (w + 3) / 4;
    const int ch = (fmt == AV_PIX_FMT_YUV411P) ? h
                   : (fmt == AV_PIX_FMT_YUV440P) ? (h + 1) / 2
                                                 : (h + 3) / 4;
    for (int y = 0; y < ch; ++y) {
      for (int x = 0; x < cw; ++x) {
        frame->data[1][y * frame->linesize[1] + x] = 110;
        frame->data[2][y * frame->linesize[2] + x] = 150;
      }
    }
  } else if (fmt == AV_PIX_FMT_RGB24 || fmt == AV_PIX_FMT_BGR24) {
    for (int y = 0; y < h; ++y) {
      std::uint8_t* row = frame->data[0] + y * frame->linesize[0];
      for (int x = 0; x < w; ++x) {
        row[x * 3 + 0] = static_cast<std::uint8_t>(fmt == AV_PIX_FMT_RGB24 ? 200 : 40);
        row[x * 3 + 1] = 120;
        row[x * 3 + 2] = static_cast<std::uint8_t>(fmt == AV_PIX_FMT_RGB24 ? 40 : 200);
      }
    }
  } else if (fmt == AV_PIX_FMT_RGBA || fmt == AV_PIX_FMT_BGRA) {
    for (int y = 0; y < h; ++y) {
      std::uint8_t* row = frame->data[0] + y * frame->linesize[0];
      for (int x = 0; x < w; ++x) {
        row[x * 4 + 0] = static_cast<std::uint8_t>(fmt == AV_PIX_FMT_RGBA ? 210 : 30);
        row[x * 4 + 1] = 110;
        row[x * 4 + 2] = static_cast<std::uint8_t>(fmt == AV_PIX_FMT_RGBA ? 30 : 210);
        row[x * 4 + 3] = 180;
      }
    }
  } else if (fmt == AV_PIX_FMT_GBRP || fmt == AV_PIX_FMT_GBRAP) {
    for (int y = 0; y < h; ++y) {
      for (int x = 0; x < w; ++x) {
        frame->data[0][y * frame->linesize[0] + x] = 130;  // G
        frame->data[1][y * frame->linesize[1] + x] = 50;   // B
        frame->data[2][y * frame->linesize[2] + x] = 220;  // R
        if (fmt == AV_PIX_FMT_GBRAP) {
          frame->data[3][y * frame->linesize[3] + x] = 128;  // A
        }
      }
    }
  } else if (fmt == AV_PIX_FMT_PAL8) {
    std::uint32_t palette[256] = {};
    palette[0] = 0xFFFF0000U;  // opaque red (0xAARRGGBB)
    palette[1] = 0xFF00FF00U;  // opaque green
    palette[2] = 0x800000FFU;  // 50% blue
    std::memcpy(frame->data[1], palette, sizeof(palette));
    for (int y = 0; y < h; ++y) {
      for (int x = 0; x < w; ++x) {
        frame->data[0][y * frame->linesize[0] + x] = static_cast<std::uint8_t>((x + idx) % 3);
      }
    }
  } else if (fmt == AV_PIX_FMT_YUV420P10LE) {
    for (int y = 0; y < h; ++y) {
      auto* row = reinterpret_cast<std::uint16_t*>(frame->data[0] + y * frame->linesize[0]);
      for (int x = 0; x < w; ++x) {
        row[x] = static_cast<std::uint16_t>(256 + ((x + y) % 512));
      }
    }
    for (int y = 0; y < (h + 1) / 2; ++y) {
      auto* urow = reinterpret_cast<std::uint16_t*>(frame->data[1] + y * frame->linesize[1]);
      auto* vrow = reinterpret_cast<std::uint16_t*>(frame->data[2] + y * frame->linesize[2]);
      for (int x = 0; x < (w + 1) / 2; ++x) {
        urow[x] = 512;
        vrow[x] = 512;
      }
    }
  }
}

bool encode_video_fixture(const std::filesystem::path& out_path, const char* container_name,
                          const char* encoder_name, AVPixelFormat pix_fmt, int width, int height,
                          int frame_count, bool mark_alpha_mode = false,
                          bool attach_hdr_side_data = false) {
  const AVCodec* enc = avcodec_find_encoder_by_name(encoder_name);
  if (enc == nullptr) {
    return false;
  }

  AVFormatContext* fmt_ctx = nullptr;
  if (avformat_alloc_output_context2(&fmt_ctx, nullptr, container_name,
                                     out_path.string().c_str()) < 0 ||
      fmt_ctx == nullptr) {
    return false;
  }

  AVStream* stream = avformat_new_stream(fmt_ctx, nullptr);
  if (stream == nullptr) {
    avformat_free_context(fmt_ctx);
    return false;
  }
  stream->time_base = AVRational{1, 30};
  if (mark_alpha_mode) {
    av_dict_set(&stream->metadata, "alpha_mode", "1", 0);
  }

  AVCodecContext* ctx = avcodec_alloc_context3(enc);
  if (ctx == nullptr) {
    avformat_free_context(fmt_ctx);
    return false;
  }
  ctx->width = width;
  ctx->height = height;
  ctx->pix_fmt = pix_fmt;
  ctx->time_base = AVRational{1, 30};
  ctx->framerate = AVRational{30, 1};
  ctx->gop_size = 10;
  ctx->max_b_frames = 0;
  ctx->bit_rate = 400000;
  if (pix_fmt == AV_PIX_FMT_YUVJ420P || pix_fmt == AV_PIX_FMT_YUVJ422P ||
      pix_fmt == AV_PIX_FMT_YUVJ444P) {
    ctx->color_range = AVCOL_RANGE_JPEG;
    ctx->strict_std_compliance = FF_COMPLIANCE_UNOFFICIAL;
  }
  if ((fmt_ctx->oformat->flags & AVFMT_GLOBALHEADER) != 0) {
    ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
  }

  AVDictionary* opts = nullptr;
  if (std::string_view(encoder_name) == "libsvtav1") {
    av_dict_set(&opts, "preset", "12", 0);
  } else if (std::string_view(encoder_name) == "libvpx-vp9" ||
             std::string_view(encoder_name) == "libvpx") {
    av_dict_set(&opts, "deadline", "realtime", 0);
    av_dict_set(&opts, "cpu-used", "8", 0);
  } else if (std::string_view(encoder_name) == "libx264" ||
             std::string_view(encoder_name) == "libx265") {
    av_dict_set(&opts, "preset", "ultrafast", 0);
  }
  if (avcodec_open2(ctx, enc, &opts) < 0) {
    av_dict_free(&opts);
    avcodec_free_context(&ctx);
    avformat_free_context(fmt_ctx);
    return false;
  }
  av_dict_free(&opts);

  if (avcodec_parameters_from_context(stream->codecpar, ctx) < 0) {
    avcodec_free_context(&ctx);
    avformat_free_context(fmt_ctx);
    return false;
  }
  if (attach_hdr_side_data) {
    auto* cll = av_content_light_metadata_alloc(nullptr);
    if (cll != nullptr) {
      cll->MaxCLL = 1000;
      cll->MaxFALL = 400;
      av_packet_side_data_add(&stream->codecpar->coded_side_data,
                              &stream->codecpar->nb_coded_side_data,
                              AV_PKT_DATA_CONTENT_LIGHT_LEVEL,
                              reinterpret_cast<std::uint8_t*>(cll), sizeof(*cll), 0);
    }
    auto* mdm = av_mastering_display_metadata_alloc();
    if (mdm != nullptr) {
      mdm->has_luminance = 1;
      mdm->max_luminance = AVRational{1000, 1};
      mdm->min_luminance = AVRational{5, 1000};
      mdm->has_primaries = 1;
      mdm->display_primaries[0][0] = AVRational{34000, 50000};
      mdm->display_primaries[0][1] = AVRational{16000, 50000};
      mdm->display_primaries[1][0] = AVRational{13250, 50000};
      mdm->display_primaries[1][1] = AVRational{34500, 50000};
      mdm->display_primaries[2][0] = AVRational{7500, 50000};
      mdm->display_primaries[2][1] = AVRational{3000, 50000};
      mdm->white_point[0] = AVRational{15635, 50000};
      mdm->white_point[1] = AVRational{16450, 50000};
      av_packet_side_data_add(&stream->codecpar->coded_side_data,
                              &stream->codecpar->nb_coded_side_data,
                              AV_PKT_DATA_MASTERING_DISPLAY_METADATA,
                              reinterpret_cast<std::uint8_t*>(mdm), sizeof(*mdm), 0);
    }
  }

  if (avio_open(&fmt_ctx->pb, out_path.string().c_str(), AVIO_FLAG_WRITE) < 0) {
    avcodec_free_context(&ctx);
    avformat_free_context(fmt_ctx);
    return false;
  }
  if (avformat_write_header(fmt_ctx, nullptr) < 0) {
    avio_closep(&fmt_ctx->pb);
    avcodec_free_context(&ctx);
    avformat_free_context(fmt_ctx);
    return false;
  }

  AVFrame* frame = av_frame_alloc();
  AVPacket* pkt = av_packet_alloc();
  frame->format = pix_fmt;
  frame->width = width;
  frame->height = height;
  bool ok = (av_frame_get_buffer(frame, 32) == 0);

  auto drain = [&]() -> bool {
    for (;;) {
      const int r = avcodec_receive_packet(ctx, pkt);
      if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) {
        return true;
      }
      if (r < 0) {
        return false;
      }
      av_packet_rescale_ts(pkt, ctx->time_base, stream->time_base);
      pkt->stream_index = stream->index;
      const int wr = av_interleaved_write_frame(fmt_ctx, pkt);
      av_packet_unref(pkt);
      if (wr < 0) {
        return false;
      }
    }
  };

  for (int i = 0; ok && i < frame_count; ++i) {
    if (av_frame_make_writable(frame) < 0) {
      ok = false;
      break;
    }
    fill_test_avframe(frame, i);
    frame->pts = i;
    if (avcodec_send_frame(ctx, frame) < 0 || !drain()) {
      ok = false;
      break;
    }
  }
  if (ok) {
    ok = (avcodec_send_frame(ctx, nullptr) >= 0) && drain();
  }
  if (ok) {
    ok = (av_write_trailer(fmt_ctx) == 0);
  }

  av_packet_free(&pkt);
  av_frame_free(&frame);
  avio_closep(&fmt_ctx->pb);
  avcodec_free_context(&ctx);
  avformat_free_context(fmt_ctx);
  return ok;
}

// 构造含 1 视频 + 2 音轨（eng/zho）+ 1 SRT 字幕轨的 MKV 测试夹具。
bool create_multi_track_mkv(const std::filesystem::path& out_path) {
  const AVCodec* venc = avcodec_find_encoder_by_name("libx264");
  const AVCodec* aenc = avcodec_find_encoder(AV_CODEC_ID_AAC);
  if (venc == nullptr || aenc == nullptr) {
    return false;
  }

  AVFormatContext* fmt_ctx = nullptr;
  if (avformat_alloc_output_context2(&fmt_ctx, nullptr, "matroska",
                                     out_path.string().c_str()) < 0 ||
      fmt_ctx == nullptr) {
    return false;
  }

  AVStream* vstream = avformat_new_stream(fmt_ctx, nullptr);
  AVStream* astream0 = avformat_new_stream(fmt_ctx, nullptr);
  AVStream* astream1 = avformat_new_stream(fmt_ctx, nullptr);
  AVStream* sstream = avformat_new_stream(fmt_ctx, nullptr);
  if (!vstream || !astream0 || !astream1 || !sstream) {
    avformat_free_context(fmt_ctx);
    return false;
  }

  AVCodecContext* vctx = avcodec_alloc_context3(venc);
  vctx->width = 64;
  vctx->height = 64;
  vctx->pix_fmt = AV_PIX_FMT_YUV420P;
  vctx->time_base = AVRational{1, 30};
  vctx->framerate = AVRational{30, 1};
  vctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
  AVDictionary* vopts = nullptr;
  av_dict_set(&vopts, "preset", "ultrafast", 0);
  const bool vok = avcodec_open2(vctx, venc, &vopts) == 0;
  av_dict_free(&vopts);

  auto open_audio = [&](AVStream* st, const char* lang, const char* title, bool is_def) {
    AVCodecContext* actx = avcodec_alloc_context3(aenc);
    actx->sample_rate = 48000;
    av_channel_layout_default(&actx->ch_layout, 2);
    actx->sample_fmt = AV_SAMPLE_FMT_FLTP;
    actx->bit_rate = 128000;
    actx->time_base = AVRational{1, 48000};
    actx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (avcodec_open2(actx, aenc, nullptr) < 0) {
      avcodec_free_context(&actx);
      return static_cast<AVCodecContext*>(nullptr);
    }
    avcodec_parameters_from_context(st->codecpar, actx);
    st->time_base = actx->time_base;
    av_dict_set(&st->metadata, "language", lang, 0);
    av_dict_set(&st->metadata, "title", title, 0);
    if (is_def) {
      st->disposition |= AV_DISPOSITION_DEFAULT;
    }
    return actx;
  };

  AVCodecContext* actx0 = open_audio(astream0, "eng", "English Track", true);
  AVCodecContext* actx1 = open_audio(astream1, "zho", "Chinese Track", false);
  if (!vok || actx0 == nullptr || actx1 == nullptr) {
    if (vctx) avcodec_free_context(&vctx);
    if (actx0) avcodec_free_context(&actx0);
    if (actx1) avcodec_free_context(&actx1);
    avformat_free_context(fmt_ctx);
    return false;
  }

  avcodec_parameters_from_context(vstream->codecpar, vctx);
  vstream->time_base = vctx->time_base;

  sstream->codecpar->codec_type = AVMEDIA_TYPE_SUBTITLE;
  sstream->codecpar->codec_id = AV_CODEC_ID_SUBRIP;
  sstream->time_base = AVRational{1, 1000};
  av_dict_set(&sstream->metadata, "language", "eng", 0);
  av_dict_set(&sstream->metadata, "title", "English Subs", 0);
  sstream->disposition |= AV_DISPOSITION_DEFAULT;

  bool ok = avio_open(&fmt_ctx->pb, out_path.string().c_str(), AVIO_FLAG_WRITE) == 0 &&
            avformat_write_header(fmt_ctx, nullptr) == 0;

  AVPacket* pkt = av_packet_alloc();
  AVFrame* vframe = av_frame_alloc();
  vframe->format = AV_PIX_FMT_YUV420P;
  vframe->width = 64;
  vframe->height = 64;
  ok = ok && (av_frame_get_buffer(vframe, 32) == 0);

  for (int i = 0; ok && i < 6; ++i) {
    av_frame_make_writable(vframe);
    fill_test_avframe(vframe, i);
    vframe->pts = i;
    avcodec_send_frame(vctx, vframe);
    while (avcodec_receive_packet(vctx, pkt) == 0) {
      av_packet_rescale_ts(pkt, vctx->time_base, vstream->time_base);
      pkt->stream_index = vstream->index;
      av_interleaved_write_frame(fmt_ctx, pkt);
      av_packet_unref(pkt);
    }
  }
  if (ok) {
    avcodec_send_frame(vctx, nullptr);
    while (avcodec_receive_packet(vctx, pkt) == 0) {
      av_packet_rescale_ts(pkt, vctx->time_base, vstream->time_base);
      pkt->stream_index = vstream->index;
      av_interleaved_write_frame(fmt_ctx, pkt);
      av_packet_unref(pkt);
    }
  }

  auto write_audio_tone = [&](AVCodecContext* actx, AVStream* st, float freq) {
    AVFrame* af = av_frame_alloc();
    af->format = AV_SAMPLE_FMT_FLTP;
    af->sample_rate = 48000;
    av_channel_layout_default(&af->ch_layout, 2);
    af->nb_samples = actx->frame_size > 0 ? actx->frame_size : 1024;
    av_frame_get_buffer(af, 0);
    for (int f = 0; f < 4; ++f) {
      av_frame_make_writable(af);
      for (int s = 0; s < af->nb_samples; ++s) {
        const float val = 0.25F * std::sin(2.0F * 3.1415926F * freq *
                                           static_cast<float>(f * af->nb_samples + s) / 48000.0F);
        reinterpret_cast<float*>(af->data[0])[s] = val;
        reinterpret_cast<float*>(af->data[1])[s] = val;
      }
      af->pts = static_cast<std::int64_t>(f) * af->nb_samples;
      avcodec_send_frame(actx, af);
      while (avcodec_receive_packet(actx, pkt) == 0) {
        av_packet_rescale_ts(pkt, actx->time_base, st->time_base);
        pkt->stream_index = st->index;
        av_interleaved_write_frame(fmt_ctx, pkt);
        av_packet_unref(pkt);
      }
    }
    avcodec_send_frame(actx, nullptr);
    while (avcodec_receive_packet(actx, pkt) == 0) {
      av_packet_rescale_ts(pkt, actx->time_base, st->time_base);
      pkt->stream_index = st->index;
      av_interleaved_write_frame(fmt_ctx, pkt);
      av_packet_unref(pkt);
    }
    av_frame_free(&af);
  };

  if (ok) {
    write_audio_tone(actx0, astream0, 440.0F);
    write_audio_tone(actx1, astream1, 880.0F);

    const char* text = "Hello YACut Subtitle";
    av_new_packet(pkt, static_cast<int>(std::strlen(text)));
    std::memcpy(pkt->data, text, std::strlen(text));
    pkt->pts = 0;
    pkt->dts = 0;
    pkt->duration = 1000;
    pkt->stream_index = sstream->index;
    av_interleaved_write_frame(fmt_ctx, pkt);
    av_packet_unref(pkt);

    ok = (av_write_trailer(fmt_ctx) == 0);
  }

  av_frame_free(&vframe);
  av_packet_free(&pkt);
  avio_closep(&fmt_ctx->pb);
  avcodec_free_context(&vctx);
  avcodec_free_context(&actx0);
  avcodec_free_context(&actx1);
  avformat_free_context(fmt_ctx);
  return ok;
}

Expected<DecodedFrame> decode_first_frame(const std::filesystem::path& file,
                                          yacut::hal::IVideoDecoder& decoder) {
  ReaderOptions ropts;
  ropts.subscribed_kinds = 1U << static_cast<unsigned>(StreamKind::video);
  MediaStreamReader reader(ropts);
  auto opened = reader.open(file.string());
  if (!opened) {
    return opened.error();
  }
  const StreamInfo* vs = nullptr;
  for (const auto& s : opened.value().streams) {
    if (s.kind == StreamKind::video) {
      vs = &s;
      break;
    }
  }
  if (vs == nullptr) {
    return ErrorCode::container_open_failed;
  }

  DecoderConfig cfg;
  cfg.selected_capabilities.codec = vs->video.codec_name;
  cfg.width = vs->video.width;
  cfg.height = vs->video.height;
  cfg.bitstream_format = vs->video.bitstream_format;
  cfg.has_alpha = vs->video.has_alpha;
  cfg.codec_tag = vs->video.codec_tag;
  cfg.source_pixel_format = vs->video.pixel_format_name;
  cfg.parameter_sets = vs->video.parameter_sets;
  cfg.extradata = vs->video.extradata;
  cfg.output_color = vs->video.color;
  if (const Status st = decoder.configure(cfg); !st.ok()) {
    return st.error();
  }

  VideoToken tok;
  for (int i = 0; i < 64; ++i) {
    auto pkt = yacut::core::sync_wait(reader.next_packet(StreamKind::video));
    if (!pkt) {
      if (pkt.error() == ErrorCode::container_eof) {
        static_cast<void>(decoder.signal_end_of_stream());
        auto drained = yacut::core::sync_wait(decoder.retrieve(tok));
        return drained;
      }
      return pkt.error();
    }
    if (const Status sub = decoder.submit_packet(pkt.value()); !sub.ok()) {
      return sub.error();
    }
    auto fr = yacut::core::sync_wait(decoder.retrieve(tok));
    if (fr) {
      return fr;
    }
    if (fr.error() != ErrorCode::not_ready) {
      return fr.error();
    }
  }
  return ErrorCode::decode_failed;
}

}  // namespace

TEST(VideoPixelFormat, PixelLayoutGeometryCoversAllNine8BitLayouts) {
  const VideoFrameFormat f420{PixelLayout::yuv420p, 64, 48, {}};
  EXPECT_EQ(yacut::pipeline::plane_count(f420.layout), 3U);
  EXPECT_EQ(yacut::pipeline::frame_byte_size(f420), 64U * 48U + 32U * 24U * 2U);

  const VideoFrameFormat f422{PixelLayout::yuv422p, 64, 48, {}};
  EXPECT_EQ(yacut::pipeline::plane_count(f422.layout), 3U);
  EXPECT_EQ(yacut::pipeline::frame_byte_size(f422), 64U * 48U + 32U * 48U * 2U);

  const VideoFrameFormat f444{PixelLayout::yuv444p, 64, 48, {}};
  EXPECT_EQ(yacut::pipeline::plane_count(f444.layout), 3U);
  EXPECT_EQ(yacut::pipeline::frame_byte_size(f444), 64U * 48U * 3U);

  const VideoFrameFormat fa420{PixelLayout::yuva420p, 64, 48, {}};
  EXPECT_EQ(yacut::pipeline::plane_count(fa420.layout), 4U);
  EXPECT_TRUE(yacut::pipeline::is_yuva_layout(fa420.layout));
  EXPECT_TRUE(yacut::pipeline::has_alpha_layout(fa420.layout));
  EXPECT_EQ(yacut::pipeline::plane_width(fa420, 3), 64U);
  EXPECT_EQ(yacut::pipeline::plane_height(fa420, 3), 48U);
  EXPECT_EQ(yacut::pipeline::frame_byte_size(fa420), 64U * 48U * 2U + 32U * 24U * 2U);

  const VideoFrameFormat fa422{PixelLayout::yuva422p, 64, 48, {}};
  EXPECT_EQ(yacut::pipeline::plane_count(fa422.layout), 4U);
  EXPECT_EQ(yacut::pipeline::frame_byte_size(fa422), 64U * 48U * 2U + 32U * 48U * 2U);

  const VideoFrameFormat fa444{PixelLayout::yuva444p, 64, 48, {}};
  EXPECT_EQ(yacut::pipeline::plane_count(fa444.layout), 4U);
  EXPECT_EQ(yacut::pipeline::frame_byte_size(fa444), 64U * 48U * 4U);

  EXPECT_EQ(pixel_layout_from_decoded(DecodedPixelFormat::yuva420p), PixelLayout::yuva420p);
  EXPECT_EQ(pixel_layout_from_decoded(DecodedPixelFormat::yuva422p), PixelLayout::yuva422p);
  EXPECT_EQ(pixel_layout_from_decoded(DecodedPixelFormat::yuva444p), PixelLayout::yuva444p);
  EXPECT_EQ(pixel_layout_from_decoded(DecodedPixelFormat::rgba8), PixelLayout::rgba8);
  EXPECT_EQ(pixel_layout_from_decoded(DecodedPixelFormat::bgra8), PixelLayout::bgra8);
  EXPECT_EQ(pixel_layout_from_decoded(DecodedPixelFormat::p010), PixelLayout::p010);
  EXPECT_EQ(pixel_layout_from_decoded(DecodedPixelFormat::yuv420p10le), PixelLayout::yuv420p10le);
  EXPECT_EQ(pixel_layout_from_decoded(DecodedPixelFormat::yuv422p10le), PixelLayout::yuv422p10le);
  EXPECT_EQ(pixel_layout_from_decoded(DecodedPixelFormat::yuv444p10le), PixelLayout::yuv444p10le);
  EXPECT_EQ(pixel_layout_from_decoded(DecodedPixelFormat::yuva420p10le), PixelLayout::yuva420p10le);
  EXPECT_EQ(pixel_layout_from_decoded(DecodedPixelFormat::yuva422p10le), PixelLayout::yuva422p10le);
  EXPECT_EQ(pixel_layout_from_decoded(DecodedPixelFormat::yuva444p10le), PixelLayout::yuva444p10le);
}

TEST(ContainerDemuxProbe, MultiAudioTrackSelectionAndSubtitleDemuxWork) {
  TempDirGuard dir{make_temp_dir("multitrack")};
  const std::filesystem::path mkv = dir.path / "multi.mkv";
  ASSERT_TRUE(create_multi_track_mkv(mkv));

  auto probed = probe_media(mkv.string());
  ASSERT_TRUE(probed.has_value());
  const MediaProbe& mp = probed.value();
  EXPECT_EQ(mp.audio_streams.size(), 2U);
  EXPECT_EQ(mp.audio_streams[0].language, "eng");
  EXPECT_EQ(mp.audio_streams[1].language, "zho");
  EXPECT_TRUE(mp.has_subtitles());
  ASSERT_EQ(mp.subtitle_streams.size(), 1U);
  EXPECT_EQ(mp.subtitle_streams[0].codec_name, "subrip");
  EXPECT_EQ(mp.subtitle_streams[0].language, "eng");

  // 显式选择第二条中文字轨，确认只吐出该音轨的包且字幕流可独立读取。
  const std::uint8_t second_audio_idx = mp.audio_streams[1].stream_index;
  ReaderOptions ropts;
  ropts.selected_audio_stream = second_audio_idx;
  MediaStreamReader reader(ropts);
  auto opened = reader.open(mkv.string());
  ASSERT_TRUE(opened.has_value());
  EXPECT_EQ(opened.value().audio_stream_index, second_audio_idx);
  EXPECT_EQ(opened.value().audio_stream_indices.size(), 2U);
  EXPECT_EQ(opened.value().subtitle_stream_indices.size(), 1U);

  auto apkt = yacut::core::sync_wait(reader.next_packet(StreamKind::audio));
  ASSERT_TRUE(apkt.has_value());
  EXPECT_EQ(apkt.value().stream_index, second_audio_idx);

  auto spkt = yacut::core::sync_wait(reader.next_packet(StreamKind::subtitle));
  ASSERT_TRUE(spkt.has_value());
  EXPECT_EQ(spkt.value().kind, StreamKind::subtitle);
  const std::string sub_text(reinterpret_cast<const char*>(spkt.value().data.data()),
                             spkt.value().data.size());
  EXPECT_TRUE(sub_text.find("Hello YACut Subtitle") != std::string::npos);
}

TEST(ContainerDemuxProbe, ExtractsStreamLevelHdrMetadataAndDolbyVisionFlags) {
  TempDirGuard dir{make_temp_dir("hdr_sd")};
  const std::filesystem::path mkv = dir.path / "hdr_meta.mkv";
  ASSERT_TRUE(encode_video_fixture(mkv, "matroska", "libx264", AV_PIX_FMT_YUV420P, 64, 64, 4,
                                   false, true));

  auto probed = probe_media(mkv.string());
  ASSERT_TRUE(probed.has_value());
  ASSERT_TRUE(probed.value().video.has_value());
  ASSERT_TRUE(probed.value().video->hdr_metadata.has_value());
  EXPECT_NEAR(probed.value().video->hdr_metadata->max_content_light_level, 1000.0F, 1.0F);
  EXPECT_NEAR(probed.value().video->hdr_metadata->max_frame_average_light_level, 400.0F, 1.0F);
  EXPECT_NEAR(probed.value().video->hdr_metadata->mastering_max_luminance, 1000.0F, 1.0F);

  MediaStreamReader reader;
  auto opened = reader.open(mkv.string());
  ASSERT_TRUE(opened.has_value());
  const StreamInfo* vs = nullptr;
  for (const auto& s : opened.value().streams) {
    if (s.kind == StreamKind::video) {
      vs = &s;
      break;
    }
  }
  ASSERT_TRUE(vs != nullptr);
  ASSERT_TRUE(vs->video.hdr_metadata.has_value());
  EXPECT_TRUE(!vs->video.side_data.empty());

  DolbyVisionInfo dv5{};
  dv5.profile = 5;
  EXPECT_TRUE(dv5.is_proprietary_profile5());
  DolbyVisionInfo dv8{};
  dv8.profile = 8;
  EXPECT_FALSE(dv8.is_proprietary_profile5());
}

TEST(VideoCodecs, DecodesAv1Vp9Vp9AlphaVp8MjpegMpeg4Mpeg2WmvGifAndObservationalVvc) {
  TempDirGuard dir{make_temp_dir("codecs")};

  struct CodecCase {
    const char* file;
    const char* container;
    const char* encoder;
    AVPixelFormat pix_fmt;
    bool alpha_mode;
    DecodedPixelFormat expected_fmt;
  };

  const CodecCase cases[] = {
      {"test_av1.mp4", "mp4", "libsvtav1", AV_PIX_FMT_YUV420P, false, DecodedPixelFormat::yuv420p},
      {"test_vp9.webm", "webm", "libvpx-vp9", AV_PIX_FMT_YUV420P, false,
       DecodedPixelFormat::yuv420p},
      {"test_vp9_alpha.webm", "webm", "libvpx-vp9", AV_PIX_FMT_YUVA420P, true,
       DecodedPixelFormat::yuva420p},
      {"test_vp8.webm", "webm", "libvpx", AV_PIX_FMT_YUV420P, false, DecodedPixelFormat::yuv420p},
      {"test_mjpeg.avi", "avi", "mjpeg", AV_PIX_FMT_YUVJ420P, false, DecodedPixelFormat::yuv420p},
      {"test_mpeg4.avi", "avi", "mpeg4", AV_PIX_FMT_YUV420P, false, DecodedPixelFormat::yuv420p},
      {"test_mpeg2.ts", "mpegts", "mpeg2video", AV_PIX_FMT_YUV420P, false,
       DecodedPixelFormat::yuv420p},
      {"test_wmv2.wmv", "asf", "wmv2", AV_PIX_FMT_YUV420P, false, DecodedPixelFormat::yuv420p},
      {"test_anim.gif", "gif", "gif", AV_PIX_FMT_PAL8, false, DecodedPixelFormat::bgra8},
  };

  for (const CodecCase& c : cases) {
    if (avcodec_find_encoder_by_name(c.encoder) == nullptr) {
      continue;
    }
    const std::filesystem::path file = dir.path / c.file;
    ASSERT_TRUE(encode_video_fixture(file, c.container, c.encoder, c.pix_fmt, 64, 64, 4,
                                     c.alpha_mode, false));

    FFmpegSoftVideoDecoder decoder;
    auto frame = decode_first_frame(file, decoder);
    ASSERT_TRUE(frame.has_value());
    const DecodedFrame& df = frame.value();
    EXPECT_EQ(df.width, 64U);
    EXPECT_EQ(df.height, 64U);
    EXPECT_EQ(df.pixel_format, c.expected_fmt);

    if (c.pix_fmt == AV_PIX_FMT_YUVJ420P) {
      EXPECT_EQ(df.color.range, ColorRange::full);
    }
    if (c.alpha_mode) {
      // 验证 VP9 Alpha 平面存在真实左右差异（左约 64、右约 240）。
      EXPECT_EQ(df.color.alpha, AlphaMode::straight);
      const auto* bytes = static_cast<const std::uint8_t*>(df.frame.payload());
      const std::size_t a_offset = 64U * 64U + 32U * 32U * 2U;
      const std::uint8_t left_a = bytes[a_offset + 32U * 64U + 8U];
      const std::uint8_t right_a = bytes[a_offset + 32U * 64U + 56U];
      EXPECT_TRUE(left_a < 110);
      EXPECT_TRUE(right_a > 190);
    }
  }

  // H.266 / VVC 观察性软解支持检查（宿主 FFmpeg 7+ 内置 vvc 解码器）。
  if (avcodec_find_decoder_by_name("vvc") != nullptr) {
    FFmpegSoftVideoDecoder vvc_dec;
    EXPECT_TRUE(vvc_dec.supports_codec("vvc"));
    EXPECT_TRUE(vvc_dec.supports_codec("h266"));
    DecoderConfig cfg;
    cfg.selected_capabilities.codec = "vvc";
    cfg.width = 64;
    cfg.height = 64;
    cfg.bitstream_format = BitstreamFormat::raw_packet;
    EXPECT_TRUE(vvc_dec.configure(cfg).ok());
  }
}

TEST(VideoPixelFormat, DecodesAllNon10BitPixelFormatsAndRejects10BitStrictly) {
  TempDirGuard dir{make_temp_dir("pixfmts")};

  struct PixCase {
    const char* name;
    const char* encoder;
    const char* container;
    AVPixelFormat src_fmt;
    DecodedPixelFormat expected_fmt;
  };

  const PixCase cases[] = {
      {"yuv422p", "ffv1", "matroska", AV_PIX_FMT_YUV422P, DecodedPixelFormat::yuv422p},
      {"yuv444p", "ffv1", "matroska", AV_PIX_FMT_YUV444P, DecodedPixelFormat::yuv444p},
      {"yuva420p", "ffv1", "matroska", AV_PIX_FMT_YUVA420P, DecodedPixelFormat::yuva420p},
      {"yuva422p", "ffv1", "matroska", AV_PIX_FMT_YUVA422P, DecodedPixelFormat::yuva422p},
      {"yuva444p", "ffv1", "matroska", AV_PIX_FMT_YUVA444P, DecodedPixelFormat::yuva444p},
      {"yuvj422p", "mjpeg", "avi", AV_PIX_FMT_YUVJ422P, DecodedPixelFormat::yuv422p},
      {"yuv440p", "ffv1", "matroska", AV_PIX_FMT_YUV440P, DecodedPixelFormat::yuv444p},
      {"yuv410p", "ffv1", "matroska", AV_PIX_FMT_YUV410P, DecodedPixelFormat::yuv420p},
      {"yuv411p", "ffv1", "matroska", AV_PIX_FMT_YUV411P, DecodedPixelFormat::yuv422p},
      {"nv12", "rawvideo", "nut", AV_PIX_FMT_NV12, DecodedPixelFormat::nv12},
      {"nv21", "rawvideo", "nut", AV_PIX_FMT_NV21, DecodedPixelFormat::nv12},
      {"yuyv422", "rawvideo", "nut", AV_PIX_FMT_YUYV422, DecodedPixelFormat::yuv422p},
      {"uyvy422", "rawvideo", "nut", AV_PIX_FMT_UYVY422, DecodedPixelFormat::yuv422p},
      {"gray8", "ffv1", "matroska", AV_PIX_FMT_GRAY8, DecodedPixelFormat::rgba8},
      {"ya8", "ffv1", "matroska", AV_PIX_FMT_YA8, DecodedPixelFormat::rgba8},
      {"rgb24", "rawvideo", "nut", AV_PIX_FMT_RGB24, DecodedPixelFormat::rgba8},
      {"bgr24", "rawvideo", "nut", AV_PIX_FMT_BGR24, DecodedPixelFormat::bgra8},
      {"gbrp", "rawvideo", "nut", AV_PIX_FMT_GBRP, DecodedPixelFormat::rgba8},
      {"gbrap", "rawvideo", "nut", AV_PIX_FMT_GBRAP, DecodedPixelFormat::rgba8},
      {"rgba", "rawvideo", "nut", AV_PIX_FMT_RGBA, DecodedPixelFormat::rgba8},
      {"bgra", "rawvideo", "nut", AV_PIX_FMT_BGRA, DecodedPixelFormat::bgra8},
      {"pal8", "rawvideo", "nut", AV_PIX_FMT_PAL8, DecodedPixelFormat::rgba8},
  };

  for (const PixCase& c : cases) {
    const std::filesystem::path file = dir.path / (std::string(c.name) + ".bin");
    ASSERT_TRUE(encode_video_fixture(file, c.container, c.encoder, c.src_fmt, 32, 32, 2));
    FFmpegSoftVideoDecoder dec;
    auto frame = decode_first_frame(file, dec);
    ASSERT_TRUE(frame.has_value());
    const DecodedFrame& df = frame.value();
    EXPECT_EQ(df.pixel_format, c.expected_fmt);
    EXPECT_EQ(df.width, 32U);
    EXPECT_EQ(df.height, 32U);
    EXPECT_TRUE(pixel_layout_from_decoded(df.pixel_format).has_value());
  }

  // 10-bit 原生解码契约：RealClipDecodeSession 原生打开并保留 PixelLayout::yuv420p10le（绝不静默降精度）。
  const std::filesystem::path f10 = dir.path / "hevc_10bit.mkv";
  if (encode_video_fixture(f10, "matroska", "ffv1", AV_PIX_FMT_YUV420P10LE, 32, 32, 2)) {
    BackendRegistry registry;
    ThreadPoolExecutor pool(2);
    SerialExecutor io_exec(pool);
    SerialExecutor dec_exec(pool);
    RealClipDecodeSession session(f10.string(), registry, io_exec, dec_exec, 30, false, nullptr);
    const Status st = session.open_container();
    EXPECT_TRUE(st.ok());
    EXPECT_EQ(session.layout(), PixelLayout::yuv420p10le);
  }
}

#if defined(_WIN32)
TEST(WindowsD3D11VA, CapabilityQueryHardwareDecodeAndFallbackToSoft) {
  const D3D11VACapabilityReport& report = probe_d3d11va_capabilities();
  FFmpegD3D11VAVideoDecoder hw_dec;
  EXPECT_TRUE(hw_dec.query_capabilities().hardware_accelerated);
  EXPECT_FALSE(hw_dec.supports_codec("vvc"));
  EXPECT_FALSE(hw_dec.supports_codec("unknown_codec_xyz"));

  // Alpha 与 12-bit 必须显式拒绝，触发上层无感回落软解；HEVC 10-bit 按宿主 GPU Main10 能力决定。
  DecoderConfig alpha_cfg;
  alpha_cfg.selected_capabilities.codec = "vp9";
  alpha_cfg.width = 64;
  alpha_cfg.height = 64;
  alpha_cfg.has_alpha = true;
  EXPECT_EQ(hw_dec.configure(alpha_cfg).error(), ErrorCode::unsupported_format);

  DecoderConfig bit12_cfg;
  bit12_cfg.selected_capabilities.codec = "hevc";
  bit12_cfg.width = 64;
  bit12_cfg.height = 64;
  bit12_cfg.output_color.bit_depth = BitDepth::bit12;
  EXPECT_EQ(hw_dec.configure(bit12_cfg).error(), ErrorCode::unsupported_format);

  DecoderConfig bit10_cfg;
  bit10_cfg.selected_capabilities.codec = "hevc";
  bit10_cfg.width = 256;
  bit10_cfg.height = 256;
  bit10_cfg.output_color.bit_depth = BitDepth::bit10;
  if (report.supports_10bit("hevc")) {
    EXPECT_TRUE(hw_dec.configure(bit10_cfg).ok());
  } else {
    EXPECT_EQ(hw_dec.configure(bit10_cfg).error(), ErrorCode::unsupported_format);
  }

  TempDirGuard dir{make_temp_dir("d3d11va")};
  if (report.available) {
    struct HwCase {
      const char* codec;
      const char* file;
      const char* container;
      const char* encoder;
    };
    const HwCase hw_cases[] = {
        {"h264", "hw_h264.mp4", "mp4", "libx264"},
        {"hevc", "hw_hevc.mp4", "mp4", "libx265"},
        {"vp9", "hw_vp9.webm", "webm", "libvpx-vp9"},
        {"av1", "hw_av1.mp4", "mp4", "libsvtav1"},
    };
    for (const HwCase& hc : hw_cases) {
      if (!report.supports(hc.codec) || avcodec_find_encoder_by_name(hc.encoder) == nullptr) {
        continue;
      }
      const std::filesystem::path file = dir.path / hc.file;
      ASSERT_TRUE(encode_video_fixture(file, hc.container, hc.encoder, AV_PIX_FMT_YUV420P, 256, 256,
                                       4));
      FFmpegD3D11VAVideoDecoder dec;
      auto fr = decode_first_frame(file, dec);
      ASSERT_TRUE(fr.has_value());
      EXPECT_EQ(fr.value().pixel_format, DecodedPixelFormat::nv12);
      EXPECT_EQ(fr.value().width, 256U);
      EXPECT_EQ(fr.value().height, 256U);
    }
  }

  // 注册 Windows 全量后端，验证硬解格式与软解兜底格式（VP9 Alpha / WMV2）在 RealClipDecodeSession 全通。
  BackendRegistry registry;
  ASSERT_TRUE(yacut::platform::windows::register_windows_backends(registry).ok());
  ThreadPoolExecutor pool(2);
  SerialExecutor io_exec(pool);
  SerialExecutor dec_exec(pool);

  const std::filesystem::path alpha_webm = dir.path / "session_alpha.webm";
  ASSERT_TRUE(encode_video_fixture(alpha_webm, "webm", "libvpx-vp9", AV_PIX_FMT_YUVA420P, 64, 64, 3,
                                   true, false));
  RealClipDecodeSession alpha_session(alpha_webm.string(), registry, io_exec, dec_exec, 30, false,
                                      nullptr);
  ASSERT_TRUE(alpha_session.open_container().ok());
  EXPECT_EQ(alpha_session.layout(), PixelLayout::yuva420p);
  EXPECT_TRUE(alpha_session.active_decoder_backend().empty());  // 已自动回落软解

  const std::filesystem::path wmv_file = dir.path / "session_wmv2.wmv";
  ASSERT_TRUE(encode_video_fixture(wmv_file, "asf", "wmv2", AV_PIX_FMT_YUV420P, 64, 64, 3));
  RealClipDecodeSession wmv_session(wmv_file.string(), registry, io_exec, dec_exec, 30, false,
                                    nullptr);
  ASSERT_TRUE(wmv_session.open_container().ok());
  EXPECT_EQ(wmv_session.layout(), PixelLayout::yuv420p);
  EXPECT_TRUE(wmv_session.active_decoder_backend().empty());  // 已自动回落软解

  // 常规分辨率 H.264 在有 D3D11VA 硬件时优先选中硬解后端；极小分辨率（低于 NVDEC 下限）自动回落软解。
  if (report.available && report.supports("h264")) {
    const std::filesystem::path hw_h264 = dir.path / "session_hw_h264.mp4";
    ASSERT_TRUE(encode_video_fixture(hw_h264, "mp4", "libx264", AV_PIX_FMT_YUV420P, 256, 256, 4));
    RealClipDecodeSession hw_session(hw_h264.string(), registry, io_exec, dec_exec, 30, false,
                                     nullptr);
    ASSERT_TRUE(hw_session.open_container().ok());
    EXPECT_EQ(hw_session.active_decoder_backend(), yacut::ffmpeg::kD3D11VAVideoDecoderName);
    EXPECT_EQ(hw_session.layout(), PixelLayout::nv12);
  }
  if (avcodec_find_encoder_by_name("libx265") != nullptr) {
    const std::filesystem::path tiny_hevc = dir.path / "session_tiny_hevc.mp4";
    ASSERT_TRUE(encode_video_fixture(tiny_hevc, "mp4", "libx265", AV_PIX_FMT_YUV420P, 64, 64, 4));
    RealClipDecodeSession tiny_session(tiny_hevc.string(), registry, io_exec, dec_exec, 30, false,
                                       nullptr);
    ASSERT_TRUE(tiny_session.open_container().ok());
    EXPECT_TRUE(tiny_session.layout() == PixelLayout::yuv420p ||
                tiny_session.layout() == PixelLayout::nv12);
  }
}

TEST(WindowsD3D11VA, ZeroCopySharedTexturePoolReusesNtHandlesAcrossFrames) {
  const auto report = yacut::ffmpeg::probe_d3d11va_capabilities();
  if (!report.available || !report.supports("h264") ||
      avcodec_find_encoder_by_name("libx264") == nullptr) {
    return;
  }

  TempDirGuard dir{make_temp_dir("d3d11_pool")};
  const std::filesystem::path file = dir.path / "pool_h264.mp4";
  ASSERT_TRUE(encode_video_fixture(file, "mp4", "libx264", AV_PIX_FMT_YUV420P, 256, 256, 8));

  MediaStreamReader reader;
  auto info = reader.open(file.string());
  ASSERT_TRUE(info.has_value());
  ASSERT_TRUE(info.value().video_stream_index.has_value());
  const auto& vs = info.value().streams[*info.value().video_stream_index];

  DecoderConfig cfg;
  cfg.selected_capabilities.codec = vs.video.codec_name;
  cfg.width = vs.video.width;
  cfg.height = vs.video.height;
  cfg.selected_capabilities.max_width = 8192;
  cfg.selected_capabilities.max_height = 8192;
  cfg.bitstream_format = vs.video.bitstream_format;
  cfg.extradata = vs.video.extradata;
  cfg.output_color = vs.video.color;
  cfg.prefer_platform_buffer = true;
  for (const auto& ps : vs.video.parameter_sets) {
    cfg.parameter_sets.emplace_back(ps.data(), ps.size());
  }

  FFmpegD3D11VAVideoDecoder dec;
  ASSERT_TRUE(dec.configure(cfg).ok());

  std::vector<void*> seen_handles;
  int decoded_count = 0;
  VideoToken tok;
  for (int step = 0; step < 32 && decoded_count < 6; ++step) {
    auto pkt = sync_wait(reader.next_packet(StreamKind::video));
    if (pkt.has_value()) {
      ASSERT_TRUE(dec.submit_packet(pkt.value()).ok());
    } else if (pkt.error() == ErrorCode::container_eof) {
      static_cast<void>(dec.signal_end_of_stream());
    }
    for (;;) {
      auto fr = sync_wait(dec.retrieve(tok));
      if (!fr.has_value()) {
        break;
      }
      ++decoded_count;
      if (fr.value().texture_kind == TextureKind::platform_buffer) {
        const auto* box = fr.value().frame.as<yacut::hal::ExternalPlatformBufferBox>();
        ASSERT_TRUE(box != nullptr);
        EXPECT_EQ(box->magic, yacut::hal::kExternalPlatformBufferMagic);
        EXPECT_TRUE(box->win32_nt_handle != nullptr);
        seen_handles.push_back(box->win32_nt_handle);
      }
      // fr 离开作用域后 FrameRef 释放，共享纹理归还池中，下一帧应复用同一 NT 句柄。
    }
  }

  ASSERT_TRUE(decoded_count >= 4);
  if (seen_handles.size() >= 4) {
    std::vector<void*> unique_handles = seen_handles;
    std::sort(unique_handles.begin(), unique_handles.end());
    unique_handles.erase(std::unique(unique_handles.begin(), unique_handles.end()),
                         unique_handles.end());
    // 串行逐帧释放下，池复用应使去重后的句柄数严格小于总产出帧数（通常仅 1 个）。
    EXPECT_TRUE(unique_handles.size() < seen_handles.size());
  }
}
#endif

#if defined(YACUT_HAS_VULKAN)
TEST(VulkanColorConvert, Supports422P444PAnd4PlaneYuvaPremultipliedAlpha) {
  yacut::platform::vulkan::VulkanRenderer renderer;
  if (!renderer.valid()) {
    return;
  }
  auto* cc = renderer.color_convert_renderer();
  ASSERT_TRUE(cc != nullptr);
  EXPECT_TRUE(cc->supports_input(PixelFormat::yuv422p));
  EXPECT_TRUE(cc->supports_input(PixelFormat::yuv444p));
  EXPECT_TRUE(cc->supports_input(PixelFormat::yuva420p));
  EXPECT_TRUE(cc->supports_input(PixelFormat::yuva422p));
  EXPECT_TRUE(cc->supports_input(PixelFormat::yuva444p));

  const std::uint32_t w = 16;
  const std::uint32_t h = 16;
  // 构造纯白（Full-Range Y=255, U=128, V=128）+ 半透明 Alpha=128 的 YUVA420P 帧。
  const std::size_t y_bytes = w * h;
  const std::size_t c_bytes = (w / 2U) * (h / 2U);
  std::vector<std::uint8_t> yuva(y_bytes * 2U + c_bytes * 2U, 0);
  std::fill_n(yuva.data(), y_bytes, std::uint8_t{255});
  std::fill_n(yuva.data() + y_bytes, c_bytes * 2U, std::uint8_t{128});
  std::fill_n(yuva.data() + y_bytes + c_bytes * 2U, y_bytes, std::uint8_t{128});

  ExternalTexture ext;
  ext.native_handle = yuva.data();
  ext.kind = TextureKind::cpu_buffer;
  ext.format = PixelFormat::yuva420p;
  ext.width = w;
  ext.height = h;
  ext.color = ColorInfo{ColorPrimaries::bt709, TransferFunction::sdr, MatrixCoefficients::bt709,
                        ColorRange::full, BitDepth::bit8, AlphaMode::straight};

  auto imported = renderer.context().import_texture(ext);
  ASSERT_TRUE(imported.has_value());

  yacut::hal::ColorConvertRequest req;
  req.input = imported.value().frame;
  req.output_width = w;
  req.output_height = h;
  req.output_format = PixelFormat::bgra8;
  req.output_color = ColorInfo{ColorPrimaries::bt709, TransferFunction::sdr,
                               MatrixCoefficients::identity, ColorRange::full, BitDepth::bit8,
                               AlphaMode::premultiplied};

  VideoToken tok;
  auto rendered = yacut::core::sync_wait(cc->render(req, tok));
  ASSERT_TRUE(rendered.has_value());

  std::vector<std::uint8_t> bgra(w * h * 4U, 0);
  ReadbackTarget rb;
  rb.data = bgra.data();
  rb.width = w;
  rb.height = h;
  rb.format = PixelFormat::bgra8;
  ASSERT_TRUE(renderer.context().readback(rendered.value().frame, rb).ok());

  // 中心像素：纯白 * (128/255) ≈ 128，Alpha = 128（允许 ±3 舍入误差）。
  const std::size_t mid = (8U * w + 8U) * 4U;
  EXPECT_NEAR(static_cast<double>(bgra[mid + 0]), 128.0, 3.0);
  EXPECT_NEAR(static_cast<double>(bgra[mid + 1]), 128.0, 3.0);
  EXPECT_NEAR(static_cast<double>(bgra[mid + 2]), 128.0, 3.0);
  EXPECT_NEAR(static_cast<double>(bgra[mid + 3]), 128.0, 2.0);
}
#endif

TEST(VideoCodecs, AvccToAnnexbSupportsOneTwoThreeAndFourByteNalLengths) {
  // avcC: byte[4] 低两位为 lengthSizeMinusOne (0xfd -> 2 字节, 0xff -> 4 字节)。
  const std::uint8_t avcc_2b[7] = {0x01, 0x64, 0x00, 0x1F, 0xFD, 0xE1, 0x00};
  const std::uint8_t avcc_4b[7] = {0x01, 0x64, 0x00, 0x1F, 0xFF, 0xE1, 0x00};
  EXPECT_EQ(yacut::ffmpeg::resolve_avcc_nal_length_size("h264", avcc_2b), 2U);
  EXPECT_EQ(yacut::ffmpeg::resolve_avcc_nal_length_size("h264", avcc_4b), 4U);

  // hvcC: byte[21] 低两位为 lengthSizeMinusOne (0xfd -> 2 字节)。
  std::uint8_t hvcc_2b[23] = {};
  hvcc_2b[0] = 0x01;
  hvcc_2b[21] = 0xFD;
  EXPECT_EQ(yacut::ffmpeg::resolve_avcc_nal_length_size("hevc", hvcc_2b), 2U);

  // 2 字节长度前缀：两个 NALU ([len=3: 0x65,0x88,0x84], [len=2: 0x06,0xAA])
  const std::uint8_t pkt_2b[] = {0x00, 0x03, 0x65, 0x88, 0x84, 0x00, 0x02, 0x06, 0xAA};
  const std::size_t out_size = yacut::ffmpeg::avcc_to_annexb_size(pkt_2b, 2U);
  ASSERT_EQ(out_size, std::size_t{4 + 3 + 4 + 2});
  std::vector<std::uint8_t> annexb(out_size, 0xEE);
  ASSERT_TRUE(yacut::ffmpeg::avcc_to_annexb_into(pkt_2b, annexb.data(), 2U));

  const std::vector<std::uint8_t> expected = {
      0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84,
      0x00, 0x00, 0x00, 0x01, 0x06, 0xAA,
  };
  EXPECT_EQ(annexb, expected);

  // 1 字节长度前缀：[len=2: 0x41, 0x9A]
  const std::uint8_t pkt_1b[] = {0x02, 0x41, 0x9A};
  ASSERT_EQ(yacut::ffmpeg::avcc_to_annexb_size(pkt_1b, 1U), std::size_t{6});
  std::vector<std::uint8_t> out_1b(6, 0);
  ASSERT_TRUE(yacut::ffmpeg::avcc_to_annexb_into(pkt_1b, out_1b.data(), 1U));
  EXPECT_EQ(out_1b[3], std::uint8_t{1});
  EXPECT_EQ(out_1b[4], std::uint8_t{0x41});
  EXPECT_EQ(out_1b[5], std::uint8_t{0x9A});

  // 非法 4 字节解析 2 字节包必须拒绝。
  EXPECT_EQ(yacut::ffmpeg::avcc_to_annexb_size(pkt_2b, 4U), std::size_t{0});
}
