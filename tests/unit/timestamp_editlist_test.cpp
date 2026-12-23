// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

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
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
}

#include "support/test_framework.hpp"
#include "yacut/config.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/timeline/timeline.hpp"
#include "yacut/editor/audio_pipeline.hpp"
#include "yacut/editor/editor_content.hpp"
#include "yacut/editor/editor_runtime.hpp"
#include "yacut/editor/media_probe.hpp"
#include "yacut/ffmpeg/media_stream_reader.hpp"
#include "yacut/ffmpeg/soft_audio_decoder.hpp"
#include "yacut/ffmpeg/soft_video_decoder.hpp"

namespace {

using yacut::core::AudioBlock;
using yacut::core::AudioClipRequest;
using yacut::core::AudioFormat;
using yacut::core::AudioRequest;
using yacut::core::AudioResult;
using yacut::core::Clip;
using yacut::core::ClipId;
using yacut::core::ErrorCode;
using yacut::core::Expected;
using yacut::core::IAudioCommitter;
using yacut::core::SampleRange;
using yacut::core::AssetId;
using yacut::core::Status;
using yacut::core::Timeline;
using yacut::core::TokenContext;
using yacut::core::TrackId;
using yacut::core::VideoToken;
using yacut::editor::AudioPipeline;
using yacut::editor::AudioPipelineConfig;
using yacut::editor::EditorRuntime;
using yacut::editor::EditorContent;
using yacut::editor::AssetEntry;
using yacut::editor::TrackKind;
using yacut::ffmpeg::ContainerInfo;
using yacut::ffmpeg::EncodedPacket;
using yacut::ffmpeg::FFmpegSoftAudioDecoder;
using yacut::ffmpeg::FFmpegSoftVideoDecoder;
using yacut::ffmpeg::MediaStreamReader;
using yacut::ffmpeg::PcmBlock;
using yacut::ffmpeg::ReaderOptions;
using yacut::ffmpeg::SoftAudioDecoderConfig;
using yacut::ffmpeg::StreamKind;
using yacut::hal::DecodedFrame;
using yacut::hal::DecoderConfig;
using yacut::hal::SideDataEntry;
using yacut::hal::SideDataType;

struct TempFileGuard {
  std::filesystem::path path;
  explicit TempFileGuard(const char* name) {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / "yacut_timestamp_editlist_tests";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    path = dir / name;
    std::filesystem::remove(path, ec);
  }
  ~TempFileGuard() {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }
  std::string utf8() const {
    const std::u8string u8 = path.u8string();
    return std::string(u8.begin(), u8.end());
  }
};

struct SynthMediaSpec {
  std::string format_name = "mp4";
  bool include_video = true;
  bool include_audio = false;
  bool include_attached_pic = false;
  int width = 128;
  int height = 96;
  int fps_num = 30;
  int fps_den = 1;
  int video_frames = 30;
  int gop_size = 15;
  int max_b_frames = 0;
  // 以流 time_base 计的起始 PTS 偏移（可为负，如用于 MP4 elst 裁切；或正，如延迟起点）。
  std::int64_t video_start_ticks = 0;
  // 若 > 0，显式指定视频流 time_base = {1, video_tb_den}，否则使用 {fps_den, fps_num}。
  int video_tb_den = 0;

  int sample_rate = 48000;
  int audio_frames = 25;  // 每个 AAC 帧 1024 样本 (~21.33ms)
  std::int64_t audio_start_samples = 0;
  // 可选：在指定音频包序号处插入正向 PTS 跳跃（样本数），用于构造音频流空洞。
  int audio_gap_at_frame = -1;
  std::int64_t audio_gap_samples = 0;
  bool audio_sine = true;
};

bool synthesize_media_file(const std::string& out_path, const SynthMediaSpec& spec) {
  AVFormatContext* fmt = nullptr;
  if (avformat_alloc_output_context2(&fmt, nullptr, spec.format_name.c_str(), out_path.c_str()) <
          0 ||
      fmt == nullptr) {
    return false;
  }

  AVCodecContext* vctx = nullptr;
  AVStream* vst = nullptr;
  AVCodecContext* actx = nullptr;
  AVStream* ast = nullptr;

  auto cleanup = [&]() {
    if (vctx != nullptr) {
      avcodec_free_context(&vctx);
    }
    if (actx != nullptr) {
      avcodec_free_context(&actx);
    }
    if (fmt != nullptr) {
      if ((fmt->oformat->flags & AVFMT_NOFILE) == 0 && fmt->pb != nullptr) {
        avio_closep(&fmt->pb);
      }
      avformat_free_context(fmt);
    }
  };

  if (spec.include_video) {
    const AVCodec* vcodec = nullptr;
#if YACUT_ALLOW_GPL_CODECS
    vcodec = avcodec_find_encoder_by_name("libx264");
#endif
    if (vcodec == nullptr) {
      // libopenh264 不支持 B 帧；需要 B 帧重排测试时回退到内置 LGPL mpeg2video 编码器。
      if (spec.max_b_frames == 0) {
        vcodec = avcodec_find_encoder_by_name("libopenh264");
      }
      if (vcodec == nullptr) {
        vcodec = avcodec_find_encoder(AV_CODEC_ID_MPEG2VIDEO);
      }
    }
    if (vcodec == nullptr) {
      cleanup();
      return false;
    }
    vst = avformat_new_stream(fmt, nullptr);
    vctx = avcodec_alloc_context3(vcodec);
    if (vst == nullptr || vctx == nullptr) {
      cleanup();
      return false;
    }
    vctx->width = spec.width;
    vctx->height = spec.height;
    vctx->pix_fmt = AV_PIX_FMT_YUV420P;
    vctx->framerate = AVRational{spec.fps_num, spec.fps_den};
    vctx->time_base = spec.video_tb_den > 0 ? AVRational{1, spec.video_tb_den}
                                            : AVRational{spec.fps_den, spec.fps_num};
    vctx->gop_size = spec.gop_size;
    vctx->max_b_frames = spec.max_b_frames;
    vctx->bit_rate = 200'000;
    if ((fmt->oformat->flags & AVFMT_GLOBALHEADER) != 0) {
      vctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }
    av_opt_set(vctx->priv_data, "preset", "ultrafast", 0);
    if (spec.max_b_frames == 0) {
      av_opt_set(vctx->priv_data, "tune", "zerolatency", 0);
    }
    if (avcodec_open2(vctx, vcodec, nullptr) < 0) {
      cleanup();
      return false;
    }
    vst->time_base = vctx->time_base;
    if (avcodec_parameters_from_context(vst->codecpar, vctx) < 0) {
      cleanup();
      return false;
    }
  }

  if (spec.include_audio) {
    const AVCodec* acodec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    if (acodec == nullptr) {
      cleanup();
      return false;
    }
    ast = avformat_new_stream(fmt, nullptr);
    actx = avcodec_alloc_context3(acodec);
    if (ast == nullptr || actx == nullptr) {
      cleanup();
      return false;
    }
    actx->sample_rate = spec.sample_rate;
    av_channel_layout_default(&actx->ch_layout, 2);
    actx->sample_fmt = AV_SAMPLE_FMT_FLTP;
    actx->bit_rate = 96'000;
    actx->time_base = AVRational{1, spec.sample_rate};
    if ((fmt->oformat->flags & AVFMT_GLOBALHEADER) != 0) {
      actx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }
    if (avcodec_open2(actx, acodec, nullptr) < 0) {
      cleanup();
      return false;
    }
    ast->time_base = actx->time_base;
    if (avcodec_parameters_from_context(ast->codecpar, actx) < 0) {
      cleanup();
      return false;
    }
  }

  AVStream* pic_st = nullptr;
  AVPacket* pic_pkt = nullptr;
  if (spec.include_attached_pic) {
    const AVCodec* pcodec = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    AVCodecContext* pctx = pcodec != nullptr ? avcodec_alloc_context3(pcodec) : nullptr;
    if (pcodec == nullptr || pctx == nullptr) {
      if (pctx != nullptr) {
        avcodec_free_context(&pctx);
      }
      cleanup();
      return false;
    }
    pctx->width = 32;
    pctx->height = 32;
    pctx->pix_fmt = AV_PIX_FMT_YUVJ420P;
    pctx->time_base = AVRational{1, 1};
    pctx->strict_std_compliance = FF_COMPLIANCE_UNOFFICIAL;
    if (avcodec_open2(pctx, pcodec, nullptr) < 0) {
      avcodec_free_context(&pctx);
      cleanup();
      return false;
    }
    pic_st = avformat_new_stream(fmt, nullptr);
    if (pic_st == nullptr || avcodec_parameters_from_context(pic_st->codecpar, pctx) < 0) {
      avcodec_free_context(&pctx);
      cleanup();
      return false;
    }
    pic_st->disposition |= AV_DISPOSITION_ATTACHED_PIC;
    pic_st->time_base = AVRational{1, 1};

    AVFrame* pframe = av_frame_alloc();
    pframe->format = pctx->pix_fmt;
    pframe->width = pctx->width;
    pframe->height = pctx->height;
    av_frame_get_buffer(pframe, 0);
    std::memset(pframe->data[0], 180, static_cast<std::size_t>(pframe->linesize[0]) * 32U);
    std::memset(pframe->data[1], 128, static_cast<std::size_t>(pframe->linesize[1]) * 16U);
    std::memset(pframe->data[2], 128, static_cast<std::size_t>(pframe->linesize[2]) * 16U);
    pframe->pts = 0;
    avcodec_send_frame(pctx, pframe);
    avcodec_send_frame(pctx, nullptr);
    pic_pkt = av_packet_alloc();
    const int rec = avcodec_receive_packet(pctx, pic_pkt);
    av_frame_free(&pframe);
    avcodec_free_context(&pctx);
    if (rec != 0) {
      av_packet_free(&pic_pkt);
      cleanup();
      return false;
    }
    pic_pkt->stream_index = pic_st->index;
    pic_pkt->pts = 0;
    pic_pkt->dts = 0;
    pic_pkt->flags |= AV_PKT_FLAG_KEY;
  }

  if ((fmt->oformat->flags & AVFMT_NOFILE) == 0) {
    if (avio_open(&fmt->pb, out_path.c_str(), AVIO_FLAG_WRITE) < 0) {
      if (pic_pkt != nullptr) {
        av_packet_free(&pic_pkt);
      }
      cleanup();
      return false;
    }
  }

  if (avformat_write_header(fmt, nullptr) < 0) {
    if (pic_pkt != nullptr) {
      av_packet_free(&pic_pkt);
    }
    cleanup();
    return false;
  }

  if (pic_pkt != nullptr) {
    av_interleaved_write_frame(fmt, pic_pkt);
    av_packet_free(&pic_pkt);
  }

  AVPacket* pkt = av_packet_alloc();
  if (pkt == nullptr) {
    cleanup();
    return false;
  }

  auto drain_encoder = [&](AVCodecContext* ctx, AVStream* st) -> bool {
    for (;;) {
      const int r = avcodec_receive_packet(ctx, pkt);
      if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) {
        return true;
      }
      if (r < 0) {
        return false;
      }
      av_packet_rescale_ts(pkt, ctx->time_base, st->time_base);
      pkt->stream_index = st->index;
      const int w = av_interleaved_write_frame(fmt, pkt);
      av_packet_unref(pkt);
      if (w < 0) {
        return false;
      }
    }
  };

  if (spec.include_video) {
    AVFrame* frame = av_frame_alloc();
    frame->format = vctx->pix_fmt;
    frame->width = vctx->width;
    frame->height = vctx->height;
    if (av_frame_get_buffer(frame, 0) < 0) {
      av_frame_free(&frame);
      av_packet_free(&pkt);
      cleanup();
      return false;
    }
    const std::int64_t ticks_per_frame =
        spec.video_tb_den > 0
            ? av_rescale_q(1, AVRational{spec.fps_den, spec.fps_num}, vctx->time_base)
            : 1;
    for (int i = 0; i < spec.video_frames; ++i) {
      av_frame_make_writable(frame);
      const auto y_val = static_cast<std::uint8_t>(32 + (i * 7) % 180);
      for (int y = 0; y < frame->height; ++y) {
        std::memset(frame->data[0] + y * frame->linesize[0], y_val,
                    static_cast<std::size_t>(frame->width));
      }
      for (int y = 0; y < frame->height / 2; ++y) {
        std::memset(frame->data[1] + y * frame->linesize[1], 128,
                    static_cast<std::size_t>(frame->width / 2));
        std::memset(frame->data[2] + y * frame->linesize[2], 128,
                    static_cast<std::size_t>(frame->width / 2));
      }
      frame->pts = spec.video_start_ticks + static_cast<std::int64_t>(i) * ticks_per_frame;
      if (avcodec_send_frame(vctx, frame) < 0 || !drain_encoder(vctx, vst)) {
        av_frame_free(&frame);
        av_packet_free(&pkt);
        cleanup();
        return false;
      }
    }
    avcodec_send_frame(vctx, nullptr);
    drain_encoder(vctx, vst);
    av_frame_free(&frame);
  }

  if (spec.include_audio) {
    AVFrame* aframe = av_frame_alloc();
    aframe->format = actx->sample_fmt;
    av_channel_layout_copy(&aframe->ch_layout, &actx->ch_layout);
    aframe->sample_rate = actx->sample_rate;
    aframe->nb_samples = actx->frame_size > 0 ? actx->frame_size : 1024;
    if (av_frame_get_buffer(aframe, 0) < 0) {
      av_frame_free(&aframe);
      av_packet_free(&pkt);
      cleanup();
      return false;
    }
    // 若显式要求音频流从正偏移起步（如 +100ms），补上 AAC 编码器自身 initial_padding，
    // 让容器内首包音频精确落在 audio_start_samples（如 4800 = +100ms）。
    std::int64_t sample_cursor =
        spec.audio_start_samples > 0 ? (spec.audio_start_samples + actx->initial_padding) : 0;
    for (int i = 0; i < spec.audio_frames; ++i) {
      if (i == spec.audio_gap_at_frame) {
        sample_cursor += spec.audio_gap_samples;
      }
      av_frame_make_writable(aframe);
      for (int s = 0; s < aframe->nb_samples; ++s) {
        const double t = static_cast<double>(sample_cursor + s) / spec.sample_rate;
        const float v = spec.audio_sine ? static_cast<float>(0.5 * std::sin(2.0 * 3.1415926535 * 440.0 * t))
                                        : 0.0F;
        reinterpret_cast<float*>(aframe->data[0])[s] = v;
        reinterpret_cast<float*>(aframe->data[1])[s] = v;
      }
      aframe->pts = sample_cursor;
      sample_cursor += aframe->nb_samples;
      if (avcodec_send_frame(actx, aframe) < 0 || !drain_encoder(actx, ast)) {
        av_frame_free(&aframe);
        av_packet_free(&pkt);
        cleanup();
        return false;
      }
    }
    avcodec_send_frame(actx, nullptr);
    drain_encoder(actx, ast);
    av_frame_free(&aframe);
  }

  av_packet_free(&pkt);
  const bool ok = av_write_trailer(fmt) >= 0;
  cleanup();
  return ok;
}

double compute_rms_interleaved(const std::vector<float>& interleaved, std::uint32_t sample_rate,
                             std::uint32_t channels, std::chrono::nanoseconds from_ts,
                             std::chrono::nanoseconds to_ts) {
  const std::int64_t total_frames =
      channels > 0 ? static_cast<std::int64_t>(interleaved.size() / channels) : 0;
  const std::int64_t start_f =
      std::max<std::int64_t>(0, from_ts.count() * sample_rate / 1'000'000'000LL);
  const std::int64_t end_f =
      std::min<std::int64_t>(total_frames, to_ts.count() * sample_rate / 1'000'000'000LL);
  if (end_f <= start_f) {
    return 0.0;
  }
  double sum_sq = 0.0;
  std::size_t count = 0;
  for (std::int64_t f = start_f; f < end_f; ++f) {
    for (std::uint32_t c = 0; c < channels; ++c) {
      const double v = interleaved[static_cast<std::size_t>(f) * channels + c];
      sum_sq += v * v;
      ++count;
    }
  }
  return count > 0 ? std::sqrt(sum_sq / static_cast<double>(count)) : 0.0;
}

}  // namespace

TEST(MediaTimestamp, SeekBeforeFirstReadKeepsDtsAlignedAndClearsReanchor) {
  TempFileGuard file("seek_before_first_read.mp4");
  SynthMediaSpec spec;
  spec.video_frames = 60;  // 2s @ 30fps
  spec.gop_size = 15;
  spec.max_b_frames = 0;
  ASSERT_TRUE(synthesize_media_file(file.utf8(), spec));

  MediaStreamReader reader;
  ASSERT_TRUE(reader.open(file.utf8()).has_value());

  // 打开后未读任何包直接 seek 到 1000ms（剪辑片段 source_in > 0 的常态路径）。
  ASSERT_TRUE(reader.seek(std::chrono::milliseconds(1000)).ok());

  std::vector<EncodedPacket> pkts;
  for (int i = 0; i < 6; ++i) {
    Expected<EncodedPacket> p = yacut::core::sync_wait(reader.next_packet(StreamKind::video));
    ASSERT_TRUE(p.has_value());
    pkts.push_back(std::move(p.value()));
  }

  // 无 B 帧流首包 DTS 必须与 PTS 同原点（均在 1000ms 附近，绝不是 dts == 0）。
  EXPECT_TRUE(pkts[0].pts >= std::chrono::milliseconds(500));
  EXPECT_TRUE(pkts[0].pts <= std::chrono::milliseconds(1050));
  EXPECT_EQ(pkts[0].dts, pkts[0].pts);
  for (std::size_t i = 1; i < pkts.size(); ++i) {
    EXPECT_TRUE(pkts[i].dts > pkts[i - 1].dts);
    EXPECT_EQ(pkts[i].dts, pkts[i].pts);
  }
  EXPECT_EQ(reader.stats().discontinuities, std::uint64_t{0});
}

TEST(MediaTimestamp, BFramePrerollKeepsDtsLessOrEqualPts) {
  TempFileGuard file("bframe_preroll.mp4");
  SynthMediaSpec spec;
  spec.video_frames = 30;
  spec.gop_size = 15;
  spec.max_b_frames = 2;
  ASSERT_TRUE(synthesize_media_file(file.utf8(), spec));

  MediaStreamReader reader;
  auto opened = reader.open(file.utf8());
  ASSERT_TRUE(opened.has_value());
  ASSERT_TRUE(opened.value().video_stream_index.has_value());

  std::vector<EncodedPacket> pkts;
  for (;;) {
    Expected<EncodedPacket> p = yacut::core::sync_wait(reader.next_packet(StreamKind::video));
    if (!p) {
      ASSERT_TRUE(p.error() == ErrorCode::container_eof);
      break;
    }
    pkts.push_back(std::move(p.value()));
  }
  ASSERT_EQ(pkts.size(), std::size_t{30});

  bool saw_negative_dts = false;
  bool saw_pts_reorder = false;
  std::chrono::nanoseconds max_pts = pkts[0].pts;
  for (std::size_t i = 0; i < pkts.size(); ++i) {
    if (pkts[i].dts.count() < 0) {
      saw_negative_dts = true;
    }
    // 统一原点后，全流严格满足 dts <= pts（不会因首包 dts 归零制造假 dts > pts）。
    EXPECT_TRUE(pkts[i].dts <= pkts[i].pts);
    if (i > 0) {
      EXPECT_TRUE(pkts[i].dts > pkts[i - 1].dts);
      if (pkts[i].pts < max_pts) {
        saw_pts_reorder = true;
      }
      if (pkts[i].pts > max_pts) {
        max_pts = pkts[i].pts;
      }
    }
  }
  EXPECT_TRUE(saw_negative_dts);
  EXPECT_TRUE(saw_pts_reorder);
}

TEST(MediaTimestamp, AudioDelayedBy100msPreservesRelativeOffset) {
  TempFileGuard file("audio_delay_100ms.mp4");
  SynthMediaSpec spec;
  spec.include_video = true;
  spec.include_audio = true;
  spec.video_frames = 20;
  spec.audio_frames = 20;
  spec.audio_start_samples = 4800;  // +100ms @ 48kHz
  ASSERT_TRUE(synthesize_media_file(file.utf8(), spec));

  MediaStreamReader reader;
  auto opened = reader.open(file.utf8());
  ASSERT_TRUE(opened.has_value());

  auto v0 = yacut::core::sync_wait(reader.next_packet(StreamKind::video));
  ASSERT_TRUE(v0.has_value());
  EXPECT_EQ(v0.value().pts.count(), std::int64_t{0});

  // 解码音频首块：有效音频起点应在 +100ms 附近（相对视频延迟不被抹平）。
  const auto& streams = opened.value().streams;
  const yacut::ffmpeg::StreamInfo* astream = nullptr;
  for (const auto& s : streams) {
    if (s.kind == StreamKind::audio) {
      astream = &s;
      break;
    }
  }
  ASSERT_TRUE(astream != nullptr);

  FFmpegSoftAudioDecoder dec;
  SoftAudioDecoderConfig dcfg;
  dcfg.codec = astream->audio.codec_name;
  dcfg.parameter_sets = astream->audio.parameter_sets;
  dcfg.initial_padding = astream->audio.initial_padding;
  dcfg.trailing_padding = astream->audio.trailing_padding;
  dcfg.seek_preroll = astream->audio.seek_preroll;
  ASSERT_TRUE(dec.configure(dcfg).ok());

  std::optional<std::chrono::nanoseconds> first_audio_pts;
  for (int i = 0; i < 10 && !first_audio_pts.has_value(); ++i) {
    auto ap = yacut::core::sync_wait(reader.next_packet(StreamKind::audio));
    ASSERT_TRUE(ap.has_value());
    ASSERT_TRUE(dec.submit_packet(ap.value()).ok());
    auto blk = yacut::core::sync_wait(dec.retrieve(TokenContext{}));
    if (blk.has_value()) {
      first_audio_pts = blk.value().pts;
    }
  }
  ASSERT_TRUE(first_audio_pts.has_value());
  // 允许 AAC 1024 priming / 容器 edit list 导致的 ±5ms 误差，核心验证保持 ~100ms 相对延迟。
  EXPECT_TRUE(*first_audio_pts >= std::chrono::milliseconds(90));
  EXPECT_TRUE(*first_audio_pts <= std::chrono::milliseconds(110));
}

TEST(MediaTimestamp, Mp4ItunesAacPrimingKeepsOriginZeroAndTrimsSamples) {
  TempFileGuard file("aac_priming.mp4");
  SynthMediaSpec spec;
  spec.include_video = true;
  spec.include_audio = true;
  spec.video_frames = 20;
  spec.audio_frames = 20;
  spec.audio_start_samples = 0;
  ASSERT_TRUE(synthesize_media_file(file.utf8(), spec));

  MediaStreamReader reader;
  auto opened = reader.open(file.utf8());
  ASSERT_TRUE(opened.has_value());

  // 关键验证：即使音频流存在 AAC priming（负 start_time），视频首帧仍必须准确对齐 0ns。
  auto v0 = yacut::core::sync_wait(reader.next_packet(StreamKind::video));
  ASSERT_TRUE(v0.has_value());
  EXPECT_EQ(v0.value().pts.count(), std::int64_t{0});

  const yacut::ffmpeg::StreamInfo* astream = nullptr;
  for (const auto& s : opened.value().streams) {
    if (s.kind == StreamKind::audio) {
      astream = &s;
      break;
    }
  }
  ASSERT_TRUE(astream != nullptr);

  FFmpegSoftAudioDecoder dec;
  SoftAudioDecoderConfig dcfg;
  dcfg.codec = astream->audio.codec_name;
  dcfg.parameter_sets = astream->audio.parameter_sets;
  dcfg.initial_padding = astream->audio.initial_padding;
  dcfg.trailing_padding = astream->audio.trailing_padding;
  dcfg.seek_preroll = astream->audio.seek_preroll;
  ASSERT_TRUE(dec.configure(dcfg).ok());

  std::optional<std::chrono::nanoseconds> first_audio_pts;
  for (int i = 0; i < 10 && !first_audio_pts.has_value(); ++i) {
    auto ap = yacut::core::sync_wait(reader.next_packet(StreamKind::audio));
    ASSERT_TRUE(ap.has_value());
    ASSERT_TRUE(dec.submit_packet(ap.value()).ok());
    auto blk = yacut::core::sync_wait(dec.retrieve(TokenContext{}));
    if (blk.has_value()) {
      first_audio_pts = blk.value().pts;
    }
  }
  ASSERT_TRUE(first_audio_pts.has_value());
  // priming 样本被 skip_samples 裁剪后，有效音频首帧落在 0ms 附近（不再偏移 -21.3ms 或 +21.3ms）。
  EXPECT_TRUE(*first_audio_pts >= std::chrono::milliseconds(-2));
  EXPECT_TRUE(*first_audio_pts <= std::chrono::milliseconds(2));

  // 同时验证对外 MediaProbe 契约正常（仅返回有效时长与流信息，不泄露底层 start_time）。
  auto probed = yacut::editor::probe_media(file.utf8());
  ASSERT_TRUE(probed.has_value());
  EXPECT_TRUE(probed.value().duration > std::chrono::milliseconds(400));
  EXPECT_TRUE(probed.value().video.has_value());
  EXPECT_TRUE(probed.value().audio.has_value());
}

TEST(MediaTimestamp, Mp4NonKeyframeEditListDecodesReferenceAndDiscardsPreroll) {
  TempFileGuard file("non_keyframe_elst.mp4");
  SynthMediaSpec spec;
  spec.include_video = true;
  spec.include_audio = false;
  spec.video_frames = 30;
  spec.gop_size = 60;  // 仅第 0 帧为 IDR，第 1..29 帧全部依赖第 0 帧
  spec.max_b_frames = 0;
  spec.fps_num = 30;
  spec.fps_den = 1;
  // 让前 15 帧落在负 PTS（-500ms..-33ms），MP4 muxer 生成 elst 裁掉前 500ms；
  // mov demuxer 会给前 15 帧（含唯一 IDR）打 AV_PKT_FLAG_DISCARD。
  spec.video_start_ticks = -15;
  ASSERT_TRUE(synthesize_media_file(file.utf8(), spec));

  MediaStreamReader reader;
  auto opened = reader.open(file.utf8());
  ASSERT_TRUE(opened.has_value());
  const yacut::ffmpeg::StreamInfo* vstream = nullptr;
  for (const auto& s : opened.value().streams) {
    if (s.kind == StreamKind::video) {
      vstream = &s;
      break;
    }
  }
  ASSERT_TRUE(vstream != nullptr);

  FFmpegSoftVideoDecoder dec;
  DecoderConfig vcfg;
  vcfg.selected_capabilities = dec.query_capabilities();
  vcfg.selected_capabilities.codec = vstream->video.codec_name;
  vcfg.width = vstream->video.width;
  vcfg.height = vstream->video.height;
  vcfg.parameter_sets = vstream->video.parameter_sets;
  ASSERT_TRUE(dec.configure(vcfg).ok());

  std::size_t discard_packets = 0;
  std::vector<std::chrono::nanoseconds> emitted_pts;
  VideoToken token;
  for (;;) {
    auto pkt = yacut::core::sync_wait(reader.next_packet(StreamKind::video));
    if (!pkt) {
      ASSERT_TRUE(pkt.error() == ErrorCode::container_eof);
      break;
    }
    if (pkt.value().is_discard) {
      ++discard_packets;
    }
    ASSERT_TRUE(dec.submit_packet(pkt.value()).ok());
    for (;;) {
      auto fr = yacut::core::sync_wait(dec.retrieve(token));
      if (!fr) {
        ASSERT_TRUE(fr.error() == ErrorCode::not_ready);
        break;
      }
      emitted_pts.push_back(fr.value().pts);
    }
  }
  ASSERT_TRUE(dec.signal_end_of_stream().ok());
  for (;;) {
    auto fr = yacut::core::sync_wait(dec.retrieve(token));
    if (!fr) {
      ASSERT_TRUE(fr.error() == ErrorCode::container_eof || fr.error() == ErrorCode::not_ready);
      break;
    }
    emitted_pts.push_back(fr.value().pts);
  }

  // 验证：1) 确实读到了 15 个 DISCARD 预滚包；2) 解码未报错；3) DISCARD 帧未输出，首帧 pts == 0。
  EXPECT_EQ(discard_packets, std::size_t{15});
  ASSERT_EQ(emitted_pts.size(), std::size_t{15});
  EXPECT_EQ(emitted_pts.front().count(), std::int64_t{0});
}

TEST(MediaTimestamp, PositiveStartContainerMpegTsNormalizedWithExactNs) {
  TempFileGuard file("positive_start.ts");
  SynthMediaSpec spec;
  spec.format_name = "mpegts";
  spec.include_video = true;
  spec.include_audio = false;
  spec.video_frames = 45;  // 1.5s @ 30fps
  spec.gop_size = 15;
  spec.max_b_frames = 0;
  ASSERT_TRUE(synthesize_media_file(file.utf8(), spec));

  ReaderOptions opts;
  opts.wrap_bits = 33;
  MediaStreamReader reader(opts);
  ASSERT_TRUE(reader.open(file.utf8()).has_value());

  auto v0 = yacut::core::sync_wait(reader.next_packet(StreamKind::video));
  ASSERT_TRUE(v0.has_value());
  // MPEG-TS 原生带 ~1.4s 正起点，流级 origin_ 归一化后首包精确落到 0ns。
  EXPECT_EQ(v0.value().pts.count(), std::int64_t{0});
  EXPECT_EQ(v0.value().dts.count(), std::int64_t{0});

  ASSERT_TRUE(reader.seek(std::chrono::milliseconds(500)).ok());
  auto after_seek = yacut::core::sync_wait(reader.next_packet(StreamKind::video));
  ASSERT_TRUE(after_seek.has_value());
  EXPECT_TRUE(after_seek.value().pts >= std::chrono::milliseconds(0));
  EXPECT_TRUE(after_seek.value().pts <= std::chrono::milliseconds(600));
  EXPECT_EQ(after_seek.value().dts, after_seek.value().pts);
}

TEST(MediaTimestamp, AttachedPicAudioIsNotTreatedAsVideoStream) {
  TempFileGuard file("audio_with_cover.mp4");
  SynthMediaSpec spec;
  spec.include_video = false;
  spec.include_audio = true;
  spec.include_attached_pic = true;
  spec.audio_frames = 15;
  ASSERT_TRUE(synthesize_media_file(file.utf8(), spec));

  MediaStreamReader reader;
  auto opened = reader.open(file.utf8());
  ASSERT_TRUE(opened.has_value());
  EXPECT_FALSE(opened.value().video_stream_index.has_value());
  EXPECT_TRUE(opened.value().audio_stream_index.has_value());
  for (const auto& s : opened.value().streams) {
    EXPECT_TRUE(s.kind == StreamKind::audio);
  }
}

TEST(MediaTimestamp, Rational23976And2997PrecisionHasNoMicrosecondBias) {
  auto verify_fractional_fps = [](const char* filename, int fps_num, int fps_den, int tb_den,
                                  std::int64_t start_ticks) {
    TempFileGuard file(filename);
    SynthMediaSpec spec;
    spec.include_video = true;
    spec.include_audio = false;
    spec.fps_num = fps_num;
    spec.fps_den = fps_den;
    spec.video_tb_den = tb_den;
    spec.video_start_ticks = start_ticks;
    spec.video_frames = 10;
    spec.gop_size = 10;
    ASSERT_TRUE(synthesize_media_file(file.utf8(), spec));

    MediaStreamReader reader;
    ASSERT_TRUE(reader.open(file.utf8()).has_value());
    auto v0 = yacut::core::sync_wait(reader.next_packet(StreamKind::video));
    ASSERT_TRUE(v0.has_value());
    // 1001/24000s = 41,708,333.33ns（非整微秒）；若错用 format->start_time(us) 会残留 333ns 偏差。
    // 流级精确 origin_ 下首帧 pts 与 dts 必须严格为 0ns。
    EXPECT_EQ(v0.value().pts.count(), std::int64_t{0});
    EXPECT_EQ(v0.value().dts.count(), std::int64_t{0});
  };

  verify_fractional_fps("fps_23976_offset.mp4", 24000, 1001, 24000, 1001);
  verify_fractional_fps("fps_2997_offset.mp4", 30000, 1001, 30000, 1001);
}

TEST(MediaTimestamp, SoftAudioDecoderAppliesSkipSamplesAndDiscardFlag) {
  TempFileGuard file("skip_samples_unit.mp4");
  SynthMediaSpec spec;
  spec.include_video = false;
  spec.include_audio = true;
  spec.audio_frames = 8;
  ASSERT_TRUE(synthesize_media_file(file.utf8(), spec));

  MediaStreamReader reader;
  auto opened = reader.open(file.utf8());
  ASSERT_TRUE(opened.has_value());
  ASSERT_FALSE(opened.value().streams.empty());
  const auto& ainfo = opened.value().streams[0].audio;

  std::vector<EncodedPacket> pkts;
  for (int i = 0; i < 4; ++i) {
    auto p = yacut::core::sync_wait(reader.next_packet(StreamKind::audio));
    ASSERT_TRUE(p.has_value());
    pkts.push_back(std::move(p.value()));
  }

  FFmpegSoftAudioDecoder dec;
  SoftAudioDecoderConfig dcfg;
  dcfg.codec = ainfo.codec_name;
  dcfg.parameter_sets = ainfo.parameter_sets;
  ASSERT_TRUE(dec.configure(dcfg).ok());

  // 包 0 标记 is_discard：应完成内部解码（预热 MDCT）但被丢弃，不产出 PCM 块。
  EncodedPacket p0 = pkts[0];
  p0.pts = std::chrono::nanoseconds{0};
  p0.dts = std::chrono::nanoseconds{0};
  p0.is_discard = true;
  p0.side_data = {};
  ASSERT_TRUE(dec.submit_packet(p0).ok());
  auto r0 = yacut::core::sync_wait(dec.retrieve(TokenContext{}));
  EXPECT_FALSE(r0.has_value());
  EXPECT_TRUE(r0.error() == ErrorCode::not_ready);

  // 包 1 携带 512 样本前导 skip_samples（小端 10 字节布局），解码结果应裁掉前 512 样本并推进 pts。
  std::uint8_t skip_buf[10] = {};
  const std::uint32_t skip_n = 512;
  std::memcpy(skip_buf, &skip_n, sizeof(skip_n));
  SideDataEntry sd_entry{SideDataType::skip_samples, skip_buf};

  EncodedPacket p1 = pkts[1];
  const auto base_pts = std::chrono::milliseconds(100);
  p1.pts = base_pts;
  p1.dts = base_pts;
  p1.is_discard = false;
  p1.side_data = std::span<const SideDataEntry>(&sd_entry, 1);
  ASSERT_TRUE(dec.submit_packet(p1).ok());

  auto r1 = yacut::core::sync_wait(dec.retrieve(TokenContext{}));
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1.value().frame_count, std::size_t{512});
  const std::int64_t expected_shift_ns =
      static_cast<std::int64_t>(512) * 1'000'000'000LL / ainfo.sample_rate;
  const std::int64_t actual_shift_ns = (r1.value().pts - base_pts).count();
  EXPECT_TRUE(std::abs(actual_shift_ns - expected_shift_ns) <= 2'000'000LL);
}

TEST(MediaTimestamp, AudioPipelinePadsMidStreamGapAndPreventsDrift) {
  TempFileGuard file("audio_mid_gap.mp4");
  SynthMediaSpec spec;
  spec.include_video = false;
  spec.include_audio = true;
  spec.sample_rate = 48000;
  spec.audio_frames = 24;
  // 第 10 帧后插入 200ms (9600 样本) 空洞：~0..213ms 有声，~213..413ms 空洞，~413..710ms 有声。
  spec.audio_gap_at_frame = 10;
  spec.audio_gap_samples = 9600;
  spec.audio_sine = true;
  ASSERT_TRUE(synthesize_media_file(file.utf8(), spec));

  class RecordingCommitter final : public IAudioCommitter {
   public:
    Status commit(const AudioRequest&, std::span<const float> interleaved_pcm,
                  std::size_t) override {
      pcm.insert(pcm.end(), interleaved_pcm.begin(), interleaved_pcm.end());
      return {};
    }
    std::vector<float> pcm;
  };

  RecordingCommitter committer;
  EditorRuntime runtime;
  AudioPipeline pipeline(runtime, committer, AudioPipelineConfig{});

  EditorContent content;
  Clip c;
  c.id = ClipId{1};
  c.track = TrackId{1};
  c.asset_id = AssetId{1};
  c.timeline_start = std::chrono::nanoseconds{0};
  c.source_in = std::chrono::nanoseconds{0};
  c.source_out = std::chrono::milliseconds(650);
  ASSERT_TRUE(content.timeline.add_clip(c).ok());
  content.track_kinds[TrackId{1}] = TrackKind::audio;
  content.assets[AssetId{1}] = AssetEntry{file.utf8()};
  content.duration = std::chrono::milliseconds(650);

  ASSERT_TRUE(pipeline.compile(content).ok());

  const std::int64_t total_frames = 48000 * 650 / 1000;
  AudioRequest req = pipeline.make_request(SampleRange{0, total_frames}, /*epoch=*/1,
                                           yacut::core::CancelView{}, /*transport_speed=*/1.0,
                                           /*master_gain=*/1.0F, /*master_muted=*/false);
  AudioResult res = yacut::core::sync_wait(pipeline.execute(req));
  ASSERT_TRUE(res.ok());
  ASSERT_EQ(committer.pcm.size(), static_cast<std::size_t>(total_frames) * 2U);

  const double rms_before_gap = compute_rms_interleaved(
      committer.pcm, 48000, 2, std::chrono::milliseconds(50), std::chrono::milliseconds(170));
  const double rms_in_gap = compute_rms_interleaved(
      committer.pcm, 48000, 2, std::chrono::milliseconds(250), std::chrono::milliseconds(370));
  const double rms_after_gap = compute_rms_interleaved(
      committer.pcm, 48000, 2, std::chrono::milliseconds(460), std::chrono::milliseconds(580));

  // 空洞前后均有明显 440Hz 正弦能量，空洞中段被补静音对齐（未发生提前漂移）。
  EXPECT_TRUE(rms_before_gap > 0.15);
  EXPECT_TRUE(rms_in_gap < 0.02);
  EXPECT_TRUE(rms_after_gap > 0.15);

  pipeline.shutdown();
}

TEST(MediaTimestamp, SoftVideoDecoderIgnoresDtsExceedsPtsAndPreservesPts) {
  TempFileGuard file("bframe_dts_gt_pts.mp4");
  SynthMediaSpec spec;
  spec.video_frames = 30;
  spec.gop_size = 15;
  spec.max_b_frames = 2;
  ASSERT_TRUE(synthesize_media_file(file.utf8(), spec));

  MediaStreamReader reader;
  auto opened = reader.open(file.utf8());
  ASSERT_TRUE(opened.has_value());
  ASSERT_TRUE(opened.value().video_stream_index.has_value());
  const auto& vinfo = opened.value().streams[*opened.value().video_stream_index].video;

  yacut::hal::DecoderConfig dcfg;
  dcfg.selected_capabilities.codec = vinfo.codec_name;
  dcfg.width = vinfo.width;
  dcfg.height = vinfo.height;
  dcfg.parameter_sets = vinfo.parameter_sets;

  FFmpegSoftVideoDecoder dec;
  ASSERT_TRUE(dec.configure(dcfg).ok());

  std::vector<std::chrono::nanoseconds> expected_pts;
  std::vector<std::chrono::nanoseconds> decoded_pts;

  for (;;) {
    auto pkt = yacut::core::sync_wait(reader.next_packet(StreamKind::video));
    if (!pkt) {
      ASSERT_EQ(pkt.error(), ErrorCode::container_eof);
      break;
    }
    // 模拟源流所有包都出现 dts > pts（+100ms 偏晚）：
    // 软解应将异常 pkt->dts 置 AV_NOPTS_VALUE，确保出帧 pts 严格保持原始值且 0 丢帧。
    EncodedPacket abnormal = pkt.value();
    abnormal.dts = abnormal.pts + std::chrono::milliseconds(100);
    if (!abnormal.is_discard) {
      expected_pts.push_back(abnormal.pts);
    }
    ASSERT_TRUE(dec.submit_packet(abnormal).ok());
    for (;;) {
      auto fr = yacut::core::sync_wait(dec.retrieve(VideoToken{}));
      if (!fr) {
        ASSERT_EQ(fr.error(), ErrorCode::not_ready);
        break;
      }
      decoded_pts.push_back(fr.value().pts);
    }
  }
  EXPECT_EQ(reader.stats().dts_exceeds_pts, std::uint64_t{0});

  ASSERT_TRUE(dec.signal_end_of_stream().ok());
  for (;;) {
    auto fr = yacut::core::sync_wait(dec.retrieve(VideoToken{}));
    if (!fr) {
      ASSERT_EQ(fr.error(), ErrorCode::container_eof);
      break;
    }
    decoded_pts.push_back(fr.value().pts);
  }

  std::sort(expected_pts.begin(), expected_pts.end());
  ASSERT_FALSE(expected_pts.empty());
  ASSERT_EQ(decoded_pts.size(), expected_pts.size());
  for (std::size_t i = 0; i < decoded_pts.size(); ++i) {
    EXPECT_EQ(decoded_pts[i], expected_pts[i]);
  }
}
