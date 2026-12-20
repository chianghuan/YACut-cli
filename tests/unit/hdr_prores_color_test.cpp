// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// HDR（PQ HDR10 / HLG / Dolby Vision 8.x）、10-bit/12-bit 像素格式、Apple ProRes（422 / 4444 Alpha）、
// D3D11VA 10-bit P010 硬解、Vulkan GPU BT.2390 色调映射与图像 sRGB 色彩科学端到端测试。

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
#include <libavutil/frame.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/opt.h>
#include <libavutil/pixfmt.h>
}

#include "support/test_framework.hpp"
#include "yacut/config.hpp"
#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/color_math.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/executor/serial_executor.hpp"
#include "yacut/core/executor/thread_pool_executor.hpp"
#include "yacut/editor/clip_decode_session.hpp"
#include "yacut/editor/ops/ops.hpp"
#include "yacut/ffmpeg/d3d11va_video_decoder.hpp"
#include "yacut/ffmpeg/media_stream_reader.hpp"
#include "yacut/ffmpeg/soft_image_decoder.hpp"
#include "yacut/ffmpeg/soft_image_encoder.hpp"
#include "yacut/ffmpeg/soft_video_decoder.hpp"
#include "yacut/hal/video_decoder.hpp"
#include "yacut/pipeline/video_frame.hpp"

#if defined(_WIN32)
#include "yacut/platform/windows/wic_image_decoder.hpp"
#include "yacut/platform/windows/windows_backends.hpp"
#endif

#if YACUT_HAS_VULKAN
#include "yacut/platform/vulkan/vulkan_renderer.hpp"
#endif

namespace {

using namespace yacut::core;
using namespace yacut::editor;
using namespace yacut::ffmpeg;
using namespace yacut::hal;
using namespace yacut::pipeline;

struct TempDirGuard {
  std::filesystem::path path;
  ~TempDirGuard() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

std::filesystem::path make_temp_dir(const char* prefix) {
  static std::atomic<std::uint64_t> counter{0};
  const auto id = counter.fetch_add(1, std::memory_order_relaxed);
  const auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
  std::filesystem::path dir =
      std::filesystem::temp_directory_path() /
      ("yacut_hdr_" + std::string(prefix) + "_" + std::to_string(ts) + "_" + std::to_string(id));
  std::filesystem::create_directories(dir);
  return dir;
}

// 构造三段水平灰度条纹的 10-bit YUV 帧（上=低亮度，中=漫反射白，下=高光），可选 Alpha 渐变。
void fill_10bit_bands_frame(AVFrame* frame, std::uint16_t y_top, std::uint16_t y_mid,
                            std::uint16_t y_bot, bool with_alpha) {
  const int w = frame->width;
  const int h = frame->height;
  const bool is_422 = (frame->format == AV_PIX_FMT_YUV422P10LE ||
                       frame->format == AV_PIX_FMT_YUVA422P10LE ||
                       frame->format == AV_PIX_FMT_YUV422P12LE);
  const bool is_444 = (frame->format == AV_PIX_FMT_YUV444P10LE ||
                       frame->format == AV_PIX_FMT_YUVA444P10LE ||
                       frame->format == AV_PIX_FMT_YUV444P12LE ||
                       frame->format == AV_PIX_FMT_YUVA444P12LE);
  const bool is_12 = (frame->format == AV_PIX_FMT_YUV420P12LE ||
                      frame->format == AV_PIX_FMT_YUV422P12LE ||
                      frame->format == AV_PIX_FMT_YUV444P12LE ||
                      frame->format == AV_PIX_FMT_YUVA444P12LE);
  const std::uint32_t shift = is_12 ? 2U : 0U;
  const std::uint16_t neutral_uv = static_cast<std::uint16_t>(512U << shift);

  for (int y = 0; y < h; ++y) {
    const std::uint16_t yv =
        static_cast<std::uint16_t>(((y < h / 3) ? y_top : ((y < 2 * h / 3) ? y_mid : y_bot))
                                   << shift);
    auto* row = reinterpret_cast<std::uint16_t*>(frame->data[0] + y * frame->linesize[0]);
    for (int x = 0; x < w; ++x) {
      row[x] = yv;
    }
  }
  const int cw = is_444 ? w : (w + 1) / 2;
  const int ch = (is_444 || is_422) ? h : (h + 1) / 2;
  for (int y = 0; y < ch; ++y) {
    auto* urow = reinterpret_cast<std::uint16_t*>(frame->data[1] + y * frame->linesize[1]);
    auto* vrow = reinterpret_cast<std::uint16_t*>(frame->data[2] + y * frame->linesize[2]);
    for (int x = 0; x < cw; ++x) {
      urow[x] = neutral_uv;
      vrow[x] = neutral_uv;
    }
  }
  if (with_alpha && frame->data[3] != nullptr) {
    for (int y = 0; y < h; ++y) {
      auto* arow = reinterpret_cast<std::uint16_t*>(frame->data[3] + y * frame->linesize[3]);
      for (int x = 0; x < w; ++x) {
        // 左 1/3 透明(0)，中 1/3 半透(512)，右 1/3 不透明(1023)
        const std::uint16_t av = (x < w / 3) ? 0U : ((x < 2 * w / 3) ? 512U : 1023U);
        arow[x] = static_cast<std::uint16_t>(av << shift);
      }
    }
  }
}

struct Encode10BitOptions {
  std::string container;
  std::string encoder;
  AVPixelFormat pix_fmt = AV_PIX_FMT_YUV420P10LE;
  int width = 256;
  int height = 256;
  int frames = 4;
  AVColorPrimaries primaries = AVCOL_PRI_BT2020;
  AVColorTransferCharacteristic transfer = AVCOL_TRC_SMPTE2084;
  AVColorSpace colorspace = AVCOL_SPC_BT2020_NCL;
  AVColorRange range = AVCOL_RANGE_MPEG;
  std::uint16_t y_top = 380;
  std::uint16_t y_mid = 573;  // PQ 203 nits limited ≈ 64 + 876 * 0.5807 = 573
  std::uint16_t y_bot = 723;  // PQ 1000 nits limited ≈ 64 + 876 * 0.7518 = 723
  bool with_alpha = false;
  bool attach_hdr10_meta = false;
  int prores_profile = -1;
};

bool encode_10bit_fixture(const std::filesystem::path& path, const Encode10BitOptions& opts) {
  const AVCodec* codec = avcodec_find_encoder_by_name(opts.encoder.c_str());
  if (codec == nullptr) {
    return false;
  }
  AVFormatContext* fmt_ctx = nullptr;
  if (avformat_alloc_output_context2(&fmt_ctx, nullptr, opts.container.c_str(),
                                     path.string().c_str()) < 0 ||
      fmt_ctx == nullptr) {
    return false;
  }
  AVStream* stream = avformat_new_stream(fmt_ctx, nullptr);
  AVCodecContext* enc = avcodec_alloc_context3(codec);
  if (stream == nullptr || enc == nullptr) {
    avcodec_free_context(&enc);
    avformat_free_context(fmt_ctx);
    return false;
  }

  enc->width = opts.width;
  enc->height = opts.height;
  enc->time_base = AVRational{1, 30};
  enc->framerate = AVRational{30, 1};
  enc->pix_fmt = opts.pix_fmt;
  enc->gop_size = 4;
  enc->max_b_frames = 0;
  enc->color_primaries = opts.primaries;
  enc->color_trc = opts.transfer;
  enc->colorspace = opts.colorspace;
  enc->color_range = opts.range;
  if ((fmt_ctx->oformat->flags & AVFMT_GLOBALHEADER) != 0) {
    enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
  }

  AVDictionary* av_opts = nullptr;
  if (opts.encoder == "libx265") {
    av_dict_set(&av_opts, "preset", "ultrafast", 0);
    av_dict_set(&av_opts, "x265-params", "log-level=error", 0);
  } else if (opts.encoder == "libsvtav1") {
    av_dict_set(&av_opts, "preset", "12", 0);
  } else if (opts.encoder == "libvpx-vp9") {
    av_dict_set(&av_opts, "cpu-used", "8", 0);
    av_dict_set(&av_opts, "deadline", "realtime", 0);
  } else if (opts.encoder == "prores_ks" && opts.prores_profile >= 0) {
    av_dict_set_int(&av_opts, "profile", opts.prores_profile, 0);
  }

  bool ok = false;
  if (avcodec_open2(enc, codec, &av_opts) >= 0 &&
      avcodec_parameters_from_context(stream->codecpar, enc) >= 0) {
    stream->time_base = enc->time_base;

    if (opts.attach_hdr10_meta) {
      std::size_t mdcv_size = 0;
#if LIBAVUTIL_VERSION_MAJOR >= 59
      AVMasteringDisplayMetadata* mdcv = av_mastering_display_metadata_alloc_size(&mdcv_size);
#else
      AVMasteringDisplayMetadata* mdcv = av_mastering_display_metadata_alloc();
      mdcv_size = sizeof(AVMasteringDisplayMetadata);
#endif
      if (mdcv != nullptr) {
        mdcv->has_luminance = 1;
        mdcv->max_luminance = av_make_q(1000, 1);
        mdcv->min_luminance = av_make_q(5, 10000);
        av_packet_side_data_add(&stream->codecpar->coded_side_data,
                                &stream->codecpar->nb_coded_side_data,
                                AV_PKT_DATA_MASTERING_DISPLAY_METADATA, mdcv, mdcv_size, 0);
      }
      std::size_t clli_size = 0;
      AVContentLightMetadata* clli = av_content_light_metadata_alloc(&clli_size);
      if (clli != nullptr) {
        clli->MaxCLL = 1000;
        clli->MaxFALL = 400;
        av_packet_side_data_add(&stream->codecpar->coded_side_data,
                                &stream->codecpar->nb_coded_side_data,
                                AV_PKT_DATA_CONTENT_LIGHT_LEVEL, clli, clli_size, 0);
      }
    }

    if (avio_open(&fmt_ctx->pb, path.string().c_str(), AVIO_FLAG_WRITE) >= 0 &&
        avformat_write_header(fmt_ctx, nullptr) >= 0) {
      AVFrame* frame = av_frame_alloc();
      AVPacket* pkt = av_packet_alloc();
      frame->format = enc->pix_fmt;
      frame->width = enc->width;
      frame->height = enc->height;
      frame->color_primaries = opts.primaries;
      frame->color_trc = opts.transfer;
      frame->colorspace = opts.colorspace;
      frame->color_range = opts.range;
      if (av_frame_get_buffer(frame, 0) >= 0) {
        ok = true;
        for (int i = 0; i < opts.frames && ok; ++i) {
          if (av_frame_make_writable(frame) < 0) {
            ok = false;
            break;
          }
          fill_10bit_bands_frame(frame, opts.y_top, opts.y_mid, opts.y_bot, opts.with_alpha);
          frame->pts = i;
          if (avcodec_send_frame(enc, frame) < 0) {
            ok = false;
            break;
          }
          while (avcodec_receive_packet(enc, pkt) == 0) {
            av_packet_rescale_ts(pkt, enc->time_base, stream->time_base);
            pkt->stream_index = stream->index;
            if (av_interleaved_write_frame(fmt_ctx, pkt) < 0) {
              ok = false;
            }
            av_packet_unref(pkt);
          }
        }
        if (ok && avcodec_send_frame(enc, nullptr) >= 0) {
          while (avcodec_receive_packet(enc, pkt) == 0) {
            av_packet_rescale_ts(pkt, enc->time_base, stream->time_base);
            pkt->stream_index = stream->index;
            if (av_interleaved_write_frame(fmt_ctx, pkt) < 0) {
              ok = false;
            }
            av_packet_unref(pkt);
          }
        }
      }
      av_packet_free(&pkt);
      av_frame_free(&frame);
      if (ok && av_write_trailer(fmt_ctx) < 0) {
        ok = false;
      }
      avio_closep(&fmt_ctx->pb);
    }
  }
  av_dict_free(&av_opts);
  avcodec_free_context(&enc);
  avformat_free_context(fmt_ctx);
  return ok;
}

Expected<DecodedFrame> decode_first_frame_with(const std::filesystem::path& path,
                                               IVideoDecoder& dec) {
  ReaderOptions opts;
  opts.subscribed_kinds = 1U << static_cast<unsigned>(StreamKind::video);
  MediaStreamReader reader(opts);
  auto opened = reader.open(path.string());
  if (!opened) {
    return opened.error();
  }
  const StreamInfo* video = nullptr;
  for (const StreamInfo& s : opened.value().streams) {
    if (s.kind == StreamKind::video) {
      video = &s;
      break;
    }
  }
  if (video == nullptr) {
    return ErrorCode::container_open_failed;
  }

  DecoderConfig cfg;
  cfg.selected_capabilities.codec = video->video.codec_name;
  cfg.width = video->video.width;
  cfg.height = video->video.height;
  cfg.bitstream_format = video->video.bitstream_format;
  cfg.has_alpha = video->video.has_alpha;
  cfg.codec_tag = video->video.codec_tag;
  cfg.source_pixel_format = video->video.pixel_format_name;
  cfg.output_color = video->video.color;
  cfg.parameter_sets = video->video.parameter_sets;
  cfg.extradata = video->video.extradata;
  if (const Status st = dec.configure(cfg); !st.ok()) {
    return st.error();
  }

  VideoToken token;
  for (int i = 0; i < 64; ++i) {
    auto pkt = sync_wait(reader.next_packet(StreamKind::video));
    if (!pkt) {
      if (pkt.error() == ErrorCode::container_eof) {
        static_cast<void>(dec.signal_end_of_stream());
        auto drained = sync_wait(dec.retrieve(token));
        if (drained) {
          return drained;
        }
      }
      break;
    }
    if (const Status st = dec.submit_packet(pkt.value()); !st.ok()) {
      return st.error();
    }
    auto fr = sync_wait(dec.retrieve(token));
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

TEST(ColorMathHdr, PqAndHlgEotfAndBt2390ToneMapAndGamutClip) {
  using namespace yacut::core::color_math;

  // 1. TransferCode 区分 Linear / BT.709 / sRGB / PQ / HLG。
  EXPECT_EQ(transfer_code(TransferFunction::linear), kTransferLinear);
  EXPECT_EQ(transfer_code(TransferFunction::sdr), kTransferBt709);
  EXPECT_EQ(transfer_code(TransferFunction::srgb), kTransferSrgb);
  EXPECT_EQ(transfer_code(TransferFunction::pq), kTransferPq);
  EXPECT_EQ(transfer_code(TransferFunction::hlg), kTransferHlg);
  EXPECT_TRUE(is_hdr_transfer_code(kTransferPq));
  EXPECT_TRUE(is_hdr_transfer_code(kTransferHlg));
  EXPECT_FALSE(is_hdr_transfer_code(kTransferBt709));

  // 2. PQ EOTF 往返与 BT.2408 203 nits 参考白定点校验。
  EXPECT_NEAR(pq_to_nits(0.0F), 0.0F, 1e-4F);
  EXPECT_NEAR(pq_to_nits(1.0F), 10000.0F, 0.5F);
  const float pq_203 = nits_to_pq(203.0F);
  EXPECT_NEAR(pq_203, 0.58069F, 1e-3F);
  EXPECT_NEAR(pq_to_nits(pq_203), 203.0F, 0.2F);
  EXPECT_NEAR(pq_to_nits(nits_to_pq(1000.0F)), 1000.0F, 0.5F);

  // 3. HLG 逆 OETF + BT.2100 OOTF：75% HLG 信号精确落到 203 nits，100% 落到 1000 nits。
  const auto hlg_black = hlg_rgb_to_nits(0.0F, 0.0F, 0.0F);
  EXPECT_NEAR(hlg_black[0], 0.0F, 1e-5F);
  const auto hlg_white75 = hlg_rgb_to_nits(0.75F, 0.75F, 0.75F);
  EXPECT_NEAR(hlg_white75[0], 203.0F, 2.0F);
  const auto hlg_peak = hlg_rgb_to_nits(1.0F, 1.0F, 1.0F);
  EXPECT_NEAR(hlg_peak[0], 1000.0F, 1.0F);

  // 4. BT.2390 EETF：严格单调递增、有界 [0, 203] nits、低亮度 1:1 忠实保留、高母版峰值软压缩。
  float prev = -1.0F;
  for (float nits : {0.0F, 10.0F, 36.5F, 80.0F, 203.0F, 500.0F, 1000.0F, 4000.0F, 10000.0F}) {
    const float mapped = bt2390_tonemap_nits(nits, 1000.0F);
    EXPECT_TRUE(mapped >= prev);
    EXPECT_TRUE(mapped <= 203.001F);
    prev = mapped;
  }
  EXPECT_NEAR(bt2390_tonemap_nits(36.5F, 1000.0F), 36.5F, 0.5F);  // 18% 灰低于膝点，零偏移
  EXPECT_NEAR(bt2390_tonemap_nits(1000.0F, 1000.0F), 203.0F, 0.5F);
  // 4000 nits 母版对 1000 nits 画面应留出高光余量（PQ 域 BT.2390 ≈ 193.5 nits < 203 nits），
  // 4000 nits 峰值自身精确收敛至 203 nits。
  EXPECT_TRUE(bt2390_tonemap_nits(1000.0F, 4000.0F) <
              bt2390_tonemap_nits(1000.0F, 1000.0F) - 5.0F);
  EXPECT_NEAR(bt2390_tonemap_nits(4000.0F, 4000.0F), 203.0F, 0.5F);

  // 5. BT.2020 → BT.709 亮度保持色域裁剪：域内颜色零改动，域外纯绿保持亮度且不产生负通道。
  const auto in_gamut = gamut_clip_preserve_luma_bt709(0.4F, 0.6F, 0.2F);
  EXPECT_NEAR(in_gamut[0], 0.4F, 1e-6F);
  EXPECT_NEAR(in_gamut[1], 0.6F, 1e-6F);
  EXPECT_NEAR(in_gamut[2], 0.2F, 1e-6F);

  const Mat3 m2020_to_709 = gamut_matrix(ColorPrimaries::bt2020, ColorPrimaries::bt709);
  const float raw_r = m2020_to_709.m[0][1];  // BT.2020 pure green (0, 1, 0)
  const float raw_g = m2020_to_709.m[1][1];
  const float raw_b = m2020_to_709.m[2][1];
  EXPECT_TRUE(raw_r < 0.0F);
  const auto clipped = gamut_clip_preserve_luma_bt709(raw_r, raw_g, raw_b);
  EXPECT_TRUE(clipped[0] >= 0.0F);
  EXPECT_TRUE(clipped[1] >= 0.0F);
  EXPECT_TRUE(clipped[2] >= 0.0F);
  EXPECT_TRUE(clipped[1] <= 1.0F);
}

TEST(ProResDecode, ProRes422AndProRes4444AlphaEndToEndCpuAndVulkan) {
  if (avcodec_find_encoder_by_name("prores_ks") == nullptr) {
    return;
  }
  TempDirGuard dir{make_temp_dir("prores")};

  // 1. ProRes 422 (yuv422p10le)
  const std::filesystem::path f422 = dir.path / "prores_422.mov";
  Encode10BitOptions o422;
  o422.container = "mov";
  o422.encoder = "prores_ks";
  o422.pix_fmt = AV_PIX_FMT_YUV422P10LE;
  o422.width = 64;
  o422.height = 48;
  o422.frames = 2;
  o422.primaries = AVCOL_PRI_BT709;
  o422.transfer = AVCOL_TRC_BT709;
  o422.colorspace = AVCOL_SPC_BT709;
  o422.y_top = 200;
  o422.y_mid = 500;
  o422.y_bot = 850;
  o422.prores_profile = 2;  // Standard 422
  ASSERT_TRUE(encode_10bit_fixture(f422, o422));

  {
    BackendRegistry registry;
#if defined(_WIN32)
    yacut::platform::windows::register_windows_backends(registry);
#endif
    ThreadPoolExecutor pool(2);
    SerialExecutor io_exec(pool);
    SerialExecutor dec_exec(pool);
    RealClipDecodeSession session(f422.string(), registry, io_exec, dec_exec, 30, false, nullptr);
    ASSERT_TRUE(session.open_container().ok());
    EXPECT_EQ(session.layout(), PixelFormat::yuv422p10le);
  }

  // 2. ProRes 4444 Alpha (yuva444p10le)
  const std::filesystem::path f4444 = dir.path / "prores_4444_alpha.mov";
  Encode10BitOptions o4444 = o422;
  o4444.pix_fmt = AV_PIX_FMT_YUVA444P10LE;
  o4444.y_top = 700;
  o4444.y_mid = 700;
  o4444.y_bot = 700;
  o4444.with_alpha = true;
  o4444.prores_profile = 4;  // 4444
  ASSERT_TRUE(encode_10bit_fixture(f4444, o4444));

  FFmpegSoftVideoDecoder soft_dec;
  auto df_exp = decode_first_frame_with(f4444, soft_dec);
  ASSERT_TRUE(df_exp.has_value());
  const DecodedFrame& df = df_exp.value();
  EXPECT_EQ(df.pixel_format, PixelFormat::yuva444p10le);
  EXPECT_EQ(df.color.bit_depth, BitDepth::bit10);
  EXPECT_EQ(df.color.alpha, AlphaMode::straight);

  DynamicDecodedPacket pkt;
  pkt.raw_frame = df.frame;
  pkt.kind = TextureKind::cpu_buffer;
  pkt.layout = PixelFormat::yuva444p10le;
  pkt.width = df.width;
  pkt.height = df.height;
  pkt.color = df.color;

  std::vector<std::uint8_t> cpu_bgra(static_cast<std::size_t>(df.width) * df.height * 4U, 0);
  ASSERT_TRUE(convert_cpu_packet_to_bgra(pkt, kWorkingColor, cpu_bgra.data()).ok());

  auto sample_px = [&](const std::vector<std::uint8_t>& buf, std::uint32_t x, std::uint32_t y) {
    const std::size_t idx = (static_cast<std::size_t>(y) * df.width + x) * 4U;
    return std::array<std::uint8_t, 4>{buf[idx + 0], buf[idx + 1], buf[idx + 2], buf[idx + 3]};
  };
  // 左=透明(A≈0, premult RGB≈0)，中=半透(A≈128)，右=不透明(A≈255, 亮灰)
  const auto px_left = sample_px(cpu_bgra, 8, 24);
  const auto px_mid = sample_px(cpu_bgra, 32, 24);
  const auto px_right = sample_px(cpu_bgra, 56, 24);
  EXPECT_TRUE(px_left[3] <= 8U);
  EXPECT_TRUE(px_left[2] <= 8U);
  EXPECT_NEAR(static_cast<double>(px_mid[3]), 128.0, 12.0);
  EXPECT_TRUE(px_right[3] >= 248U);
  EXPECT_TRUE(px_right[2] > 150U);
  // 预乘校验：半透区 RGB 约为不透明区的一半。
  EXPECT_NEAR(static_cast<double>(px_mid[2]), static_cast<double>(px_right[2]) * 0.5, 16.0);

#if YACUT_HAS_VULKAN
  yacut::platform::vulkan::VulkanRenderer renderer;
  if (renderer.valid()) {
    EXPECT_TRUE(renderer.supports_input(PixelFormat::yuva444p10le));
    ExternalTexture ext;
    ext.native_handle = df.frame.payload();
    ext.kind = TextureKind::cpu_buffer;
    ext.format = PixelFormat::yuva444p10le;
    ext.width = df.width;
    ext.height = df.height;
    ext.color = df.color;
    ext.owner = df.frame;
    auto imported = renderer.context().import_texture(ext);
    ASSERT_TRUE(imported.has_value());

    ColorConvertRequest req;
    req.input = imported.value().frame;
    req.output_width = df.width;
    req.output_height = df.height;
    req.output_format = PixelFormat::bgra8;
    req.output_color = kWorkingColor;
    VideoToken token;
    auto rendered = sync_wait(renderer.render(req, token));
    ASSERT_TRUE(rendered.has_value());

    std::vector<std::uint8_t> gpu_bgra(cpu_bgra.size(), 0);
    ReadbackTarget rb;
    rb.data = gpu_bgra.data();
    rb.width = df.width;
    rb.height = df.height;
    rb.format = PixelFormat::bgra8;
    ASSERT_TRUE(renderer.context().readback(rendered.value().frame, rb).ok());

    const auto g_left = sample_px(gpu_bgra, 8, 24);
    const auto g_mid = sample_px(gpu_bgra, 32, 24);
    const auto g_right = sample_px(gpu_bgra, 56, 24);
    EXPECT_NEAR(static_cast<double>(g_left[3]), static_cast<double>(px_left[3]), 4.0);
    EXPECT_NEAR(static_cast<double>(g_mid[3]), static_cast<double>(px_mid[3]), 4.0);
    EXPECT_NEAR(static_cast<double>(g_mid[2]), static_cast<double>(px_mid[2]), 5.0);
    EXPECT_NEAR(static_cast<double>(g_right[3]), static_cast<double>(px_right[3]), 4.0);
    EXPECT_NEAR(static_cast<double>(g_right[2]), static_cast<double>(px_right[2]), 5.0);
  }
#endif
}

TEST(Hdr10AndHlgDecode, HevcMain10PqAndHlgAndAv1Vp9And12BitWithGpuAndCpuToneMap) {
  TempDirGuard dir{make_temp_dir("hdr10_hlg")};

  // 1. HEVC Main10 HDR10 (PQ + BT.2020 + mdcv/clli 1000 nits)
  if (avcodec_find_encoder_by_name("libx265") != nullptr) {
    const std::filesystem::path hdr10_mp4 = dir.path / "hevc_hdr10.mp4";
    Encode10BitOptions o_pq;
    o_pq.container = "mp4";
    o_pq.encoder = "libx265";
    o_pq.pix_fmt = AV_PIX_FMT_YUV420P10LE;
    o_pq.width = 256;
    o_pq.height = 256;
    o_pq.frames = 4;
    o_pq.primaries = AVCOL_PRI_BT2020;
    o_pq.transfer = AVCOL_TRC_SMPTE2084;
    o_pq.colorspace = AVCOL_SPC_BT2020_NCL;
    o_pq.y_top = 420;   // 暗灰 ~36 nits (PQ ≈ 0.406)
    o_pq.y_mid = 573;   // 203 nits 漫反射白 (PQ ≈ 0.581)
    o_pq.y_bot = 723;   // 1000 nits 高光 (PQ ≈ 0.752)
    o_pq.attach_hdr10_meta = true;
    ASSERT_TRUE(encode_10bit_fixture(hdr10_mp4, o_pq));

    // 校验 Windows D3D11VA 10-bit P010 硬解实机运行（RTX 3060 Ti 支持 HEVC Main10）
#if defined(_WIN32)
    const auto& d3d_caps = probe_d3d11va_capabilities();
    if (d3d_caps.supports_10bit("hevc")) {
      BackendRegistry registry;
      yacut::platform::windows::register_windows_backends(registry);
      ThreadPoolExecutor pool(2);
      SerialExecutor io_exec(pool);
      SerialExecutor dec_exec(pool);
      RealClipDecodeSession session(hdr10_mp4.string(), registry, io_exec, dec_exec, 30, false,
                                    nullptr);
      ASSERT_TRUE(session.open_container().ok());
      EXPECT_EQ(session.active_decoder_backend(), kD3D11VAVideoDecoderName);
      EXPECT_EQ(session.layout(), PixelFormat::p010);

      FFmpegD3D11VAVideoDecoder hw_dec;
      auto hw_fr = decode_first_frame_with(hdr10_mp4, hw_dec);
      ASSERT_TRUE(hw_fr.has_value());
      EXPECT_EQ(hw_fr.value().pixel_format, PixelFormat::p010);
      EXPECT_EQ(hw_fr.value().color.bit_depth, BitDepth::bit10);
      EXPECT_EQ(hw_fr.value().color.transfer, TransferFunction::pq);

      DynamicDecodedPacket hw_pkt;
      hw_pkt.raw_frame = hw_fr.value().frame;
      hw_pkt.kind = TextureKind::cpu_buffer;
      hw_pkt.layout = PixelFormat::p010;
      hw_pkt.width = hw_fr.value().width;
      hw_pkt.height = hw_fr.value().height;
      hw_pkt.color = hw_fr.value().color;
      hw_pkt.hdr_metadata = HdrStaticMetadata{1000.0F, 400.0F, 1000.0F, 0.0005F};

      std::vector<std::uint8_t> cpu_sdr(
          static_cast<std::size_t>(hw_pkt.width) * hw_pkt.height * 4U, 0);
      ASSERT_TRUE(convert_cpu_packet_to_bgra(hw_pkt, kWorkingColor, cpu_sdr.data()).ok());
      const auto r_at = [&](const std::vector<std::uint8_t>& buf, std::uint32_t y) {
        return buf[(static_cast<std::size_t>(y) * hw_pkt.width + hw_pkt.width / 2U) * 4U + 2U];
      };
      const std::uint8_t c_top = r_at(cpu_sdr, 40);
      const std::uint8_t c_mid = r_at(cpu_sdr, 128);
      const std::uint8_t c_bot = r_at(cpu_sdr, 220);
      // 暗灰 < 漫反射白 < 高光严格递增，且高光落到接近 255 而不提前削平。
      EXPECT_TRUE(c_top > 80U);
      EXPECT_TRUE(c_top < 180U);
      EXPECT_TRUE(c_mid > c_top + 40U);
      EXPECT_TRUE(c_bot > c_mid + 15U);
      EXPECT_TRUE(c_bot >= 240U);

#if YACUT_HAS_VULKAN
      yacut::platform::vulkan::VulkanRenderer renderer;
      if (renderer.valid()) {
        EXPECT_TRUE(renderer.supports_input(PixelFormat::p010));
        ExternalTexture ext;
        ext.native_handle = hw_pkt.raw_frame.payload();
        ext.kind = TextureKind::cpu_buffer;
        ext.format = PixelFormat::p010;
        ext.width = hw_pkt.width;
        ext.height = hw_pkt.height;
        ext.color = hw_pkt.color;
        ext.owner = hw_pkt.raw_frame;
        auto imported = renderer.context().import_texture(ext);
        ASSERT_TRUE(imported.has_value());

        // Vulkan GPU HDR10 → SDR BT.709 (bgra8)
        ColorConvertRequest req;
        req.input = imported.value().frame;
        req.output_width = hw_pkt.width;
        req.output_height = hw_pkt.height;
        req.output_format = PixelFormat::bgra8;
        req.output_color = kWorkingColor;
        req.hdr_metadata = hw_pkt.hdr_metadata;
        VideoToken token;
        auto rendered = sync_wait(renderer.render(req, token));
        ASSERT_TRUE(rendered.has_value());

        std::vector<std::uint8_t> gpu_sdr(cpu_sdr.size(), 0);
        ReadbackTarget rb;
        rb.data = gpu_sdr.data();
        rb.width = hw_pkt.width;
        rb.height = hw_pkt.height;
        rb.format = PixelFormat::bgra8;
        ASSERT_TRUE(renderer.context().readback(rendered.value().frame, rb).ok());

        EXPECT_NEAR(static_cast<double>(r_at(gpu_sdr, 40)), static_cast<double>(c_top), 4.0);
        EXPECT_NEAR(static_cast<double>(r_at(gpu_sdr, 128)), static_cast<double>(c_mid), 4.0);
        EXPECT_NEAR(static_cast<double>(r_at(gpu_sdr, 220)), static_cast<double>(c_bot), 4.0);

        // Vulkan GPU HDR10 → Linear float16 working space (rgba16f)
        req.output_format = PixelFormat::rgba16f;
        req.output_color = kWorkingColorLinearF16;
        auto rendered_f16 = sync_wait(renderer.render(req, token));
        ASSERT_TRUE(rendered_f16.has_value());

        // HDR 直通输出当前阶段仍显式拒绝
        req.output_color.transfer = TransferFunction::pq;
        auto rejected_hdr_out = sync_wait(renderer.render(req, token));
        ASSERT_FALSE(rejected_hdr_out.has_value());
        EXPECT_EQ(rejected_hdr_out.error(), ErrorCode::unsupported_format);
      }
#endif
    }
#endif

    // 2. HEVC Main10 HLG (iPhone HDR / Dolby Vision 8.4 基底层风格)
    const std::filesystem::path hlg_mp4 = dir.path / "hevc_hlg.mp4";
    Encode10BitOptions o_hlg = o_pq;
    o_hlg.transfer = AVCOL_TRC_ARIB_STD_B67;
    o_hlg.y_top = 502;  // HLG 50% (64 + 876 * 0.5)
    o_hlg.y_mid = 721;  // HLG 75% (64 + 876 * 0.75 → 203 nits)
    o_hlg.y_bot = 922;  // HLG 98% (64 + 876 * 0.98 → ~920 nits)
    o_hlg.attach_hdr10_meta = false;
    ASSERT_TRUE(encode_10bit_fixture(hlg_mp4, o_hlg));

    FFmpegSoftVideoDecoder soft_hlg;
    auto hlg_fr = decode_first_frame_with(hlg_mp4, soft_hlg);
    ASSERT_TRUE(hlg_fr.has_value());
    EXPECT_EQ(hlg_fr.value().pixel_format, PixelFormat::yuv420p10le);
    EXPECT_EQ(hlg_fr.value().color.transfer, TransferFunction::hlg);

    DynamicDecodedPacket hlg_pkt;
    hlg_pkt.raw_frame = hlg_fr.value().frame;
    hlg_pkt.kind = TextureKind::cpu_buffer;
    hlg_pkt.layout = PixelFormat::yuv420p10le;
    hlg_pkt.width = hlg_fr.value().width;
    hlg_pkt.height = hlg_fr.value().height;
    hlg_pkt.color = hlg_fr.value().color;
    std::vector<std::uint8_t> hlg_cpu(
        static_cast<std::size_t>(hlg_pkt.width) * hlg_pkt.height * 4U, 0);
    ASSERT_TRUE(convert_cpu_packet_to_bgra(hlg_pkt, kWorkingColor, hlg_cpu.data()).ok());
    const auto hlg_r = [&](std::uint32_t y) {
      return hlg_cpu[(static_cast<std::size_t>(y) * hlg_pkt.width + hlg_pkt.width / 2U) * 4U + 2U];
    };
    EXPECT_TRUE(hlg_r(128) > hlg_r(40) + 50U);
    EXPECT_TRUE(hlg_r(220) > hlg_r(128) + 15U);
  }

  // 3. AV1 10-bit & VP9 Profile 2 10-bit
  if (avcodec_find_encoder_by_name("libsvtav1") != nullptr) {
    const std::filesystem::path av1_10 = dir.path / "av1_10bit.mp4";
    Encode10BitOptions o_av1;
    o_av1.container = "mp4";
    o_av1.encoder = "libsvtav1";
    o_av1.pix_fmt = AV_PIX_FMT_YUV420P10LE;
    ASSERT_TRUE(encode_10bit_fixture(av1_10, o_av1));
    FFmpegSoftVideoDecoder soft_av1;
    auto av1_fr = decode_first_frame_with(av1_10, soft_av1);
    ASSERT_TRUE(av1_fr.has_value());
    EXPECT_EQ(av1_fr.value().pixel_format, PixelFormat::yuv420p10le);
#if defined(_WIN32)
    if (probe_d3d11va_capabilities().supports_10bit("av1")) {
      FFmpegD3D11VAVideoDecoder hw_av1;
      auto hw_fr = decode_first_frame_with(av1_10, hw_av1);
      ASSERT_TRUE(hw_fr.has_value());
      EXPECT_EQ(hw_fr.value().pixel_format, PixelFormat::p010);
    }
#endif
  }

  if (avcodec_find_encoder_by_name("libvpx-vp9") != nullptr) {
    const std::filesystem::path vp9_10 = dir.path / "vp9_10bit.webm";
    Encode10BitOptions o_vp9;
    o_vp9.container = "webm";
    o_vp9.encoder = "libvpx-vp9";
    o_vp9.pix_fmt = AV_PIX_FMT_YUV420P10LE;
    ASSERT_TRUE(encode_10bit_fixture(vp9_10, o_vp9));
    FFmpegSoftVideoDecoder soft_vp9;
    auto vp9_fr = decode_first_frame_with(vp9_10, soft_vp9);
    ASSERT_TRUE(vp9_fr.has_value());
    EXPECT_EQ(vp9_fr.value().pixel_format, PixelFormat::yuv420p10le);
#if defined(_WIN32)
    if (probe_d3d11va_capabilities().supports_10bit("vp9")) {
      FFmpegD3D11VAVideoDecoder hw_vp9;
      auto hw_fr = decode_first_frame_with(vp9_10, hw_vp9);
      ASSERT_TRUE(hw_fr.has_value());
      EXPECT_EQ(hw_fr.value().pixel_format, PixelFormat::p010);
    }
#endif
  }

  // 4. 12-bit FFV1（纯 C++ 归一化至 10-bit，零 libswscale）
  if (avcodec_find_encoder_by_name("ffv1") != nullptr) {
    const std::filesystem::path ffv1_12 = dir.path / "ffv1_12bit.mkv";
    Encode10BitOptions o_12;
    o_12.container = "matroska";
    o_12.encoder = "ffv1";
    o_12.pix_fmt = AV_PIX_FMT_YUV420P12LE;
    o_12.width = 64;
    o_12.height = 64;
    o_12.frames = 2;
    ASSERT_TRUE(encode_10bit_fixture(ffv1_12, o_12));
    FFmpegSoftVideoDecoder soft_12;
    auto fr_12 = decode_first_frame_with(ffv1_12, soft_12);
    ASSERT_TRUE(fr_12.has_value());
    EXPECT_EQ(fr_12.value().pixel_format, PixelFormat::yuv420p10le);
    EXPECT_EQ(fr_12.value().color.bit_depth, BitDepth::bit10);
  }
}

TEST(ImageDecoderColorScience, EmitsSrgbTransferFunction) {
  TempDirGuard dir{make_temp_dir("img_srgb")};
  const std::filesystem::path png_path = dir.path / "sample.png";

  std::vector<std::uint8_t> rgba(16U * 16U * 4U, 180U);
  FFmpegSoftImageEncoder enc;
  ImageInput img;
  img.data = rgba.data();
  img.width = 16;
  img.height = 16;
  img.stride = 16 * 4;
  img.format = PixelFormat::rgba8;
  ImageEncodeOptions opts;
  opts.format = ImageEncodeFormat::png;
  ASSERT_TRUE(enc.encode_to_file(img, png_path.string(), opts).ok());

  FFmpegSoftImageDecoder soft_dec;
  auto soft_img = soft_dec.decode_file(png_path.string());
  ASSERT_TRUE(soft_img.has_value());
  EXPECT_EQ(soft_img.value().color.transfer, TransferFunction::srgb);

#if defined(_WIN32)
  yacut::platform::windows::WicImageDecoder wic_dec;
  auto wic_img = wic_dec.decode_file(png_path.string());
  ASSERT_TRUE(wic_img.has_value());
  EXPECT_EQ(wic_img.value().color.transfer, TransferFunction::srgb);
#endif
}
