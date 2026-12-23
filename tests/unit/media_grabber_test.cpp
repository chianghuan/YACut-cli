// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/display.h>
#include <libavutil/opt.h>
}

#include "yacut/config.hpp"
#include "yacut/core/error.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/grabber.hpp"
#include "yacut/editor/media_grabber.hpp"
#include "yacut/editor/media_probe.hpp"
#include "yacut/ffmpeg/soft_image_decoder.hpp"
#include "support/test_framework.hpp"

namespace {

using yacut::core::ErrorCode;
using yacut::core::Expected;
using yacut::core::FillMode;
using yacut::core::AssetId;
using yacut::core::Status;
using yacut::draft::AssetOpener;
using yacut::editor::ContactSheetOptions;
using yacut::editor::EditorConfig;
using yacut::editor::GrabBatchItem;
using yacut::editor::GrabBatchSummary;
using yacut::editor::GrabOptions;
using yacut::editor::GrabSaveOptions;
using yacut::editor::GrabTolerance;
using yacut::editor::GrabbedFrame;
using yacut::editor::KeyframeFilterOptions;
using yacut::editor::MediaContactSheetOptions;
using yacut::editor::MediaGrabOptions;
using yacut::editor::MediaGrabSaveOptions;
using yacut::editor::MediaGrabber;
using yacut::editor::MediaGrabberConfig;
using yacut::editor::MediaKeyframeInfo;
using yacut::editor::MediaProbe;
using yacut::editor::YACutEditor;
using yacut::editor::probe_media;
using yacut::ffmpeg::FFmpegSoftImageDecoder;
using yacut::hal::DecodedImage;
using yacut::hal::ImageEncodeFormat;

struct TempDir {
  std::filesystem::path path;
  explicit TempDir(const char* name) {
    path = std::filesystem::temp_directory_path() /
           (std::string("yacut_mgrab_test_") + name + "_" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

std::filesystem::path data_path(const char* relative) {
  return std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / relative;
}

class SingleFileOpener final : public AssetOpener {
 public:
  Status open(std::string_view, std::string_view resolved_path) override {
    if (!std::filesystem::is_regular_file(std::filesystem::path(resolved_path))) {
      return ErrorCode::container_open_failed;
    }
    return {};
  }
};

std::string json_escape(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (char c : s) {
    if (c == '\\') {
      out += "\\\\";
    } else if (c == '"') {
      out += "\\\"";
    } else {
      out.push_back(c);
    }
  }
  return out;
}

Expected<std::unique_ptr<YACutEditor>> open_reference_editor_grabber(
    const std::filesystem::path& video_path) {
  Expected<MediaProbe> probed = probe_media(video_path.string());
  if (!probed || !probed.value().video.has_value()) {
    return ErrorCode::container_open_failed;
  }
  const MediaProbe& info = probed.value();
  const std::int64_t duration_ms = std::max<std::int64_t>(
      1, std::chrono::duration_cast<std::chrono::milliseconds>(info.duration).count());

  const std::string draft_json =
      std::string(R"json({"version":2,"canvas":{"width":)json") + std::to_string(info.width) +
      R"json(,"height":)json" + std::to_string(info.height) +
      R"json(},"assets":{"a":")json" + json_escape(video_path.filename().string()) +
      R"json("},"tracks":[{"id":"t1","kind":"video","clips":[{"id":"c1","type":"video",)json"
      R"json("asset":"a","timeline":{"start":0,"end":)json" +
      std::to_string(duration_ms) + R"json(},"source":{"in":0,"out":)json" +
      std::to_string(duration_ms) + R"json(}}]}]})json";

  auto opener = std::make_shared<SingleFileOpener>();
  EditorConfig cfg;
  cfg.resource_root = video_path.parent_path().string();
  cfg.asset_opener = opener;
  cfg.prefer_gpu = false;
  Expected<std::unique_ptr<YACutEditor>> created = YACutEditor::create(std::move(cfg));
  if (!created) {
    return created.error();
  }
  if (const Status st = created.value()->load(draft_json); !st.ok()) {
    return st.error();
  }
  if (const Status st = created.value()->attach_grabber(); !st.ok()) {
    return st.error();
  }
  return created;
}

bool write_rotated_90_cw_mp4(const std::filesystem::path& path, int coded_w, int coded_h) {
  AVFormatContext* fmt_ctx = nullptr;
  const std::string path_str = path.string();
  if (avformat_alloc_output_context2(&fmt_ctx, nullptr, "mp4", path_str.c_str()) < 0 ||
      fmt_ctx == nullptr) {
    return false;
  }
  const AVCodec* codec = nullptr;
#if YACUT_ALLOW_GPL_CODECS
  codec = avcodec_find_encoder_by_name("libx264");
#endif
  if (codec == nullptr) {
    codec = avcodec_find_encoder_by_name("libopenh264");
  }
  if (codec == nullptr) {
    codec = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
  }
  if (codec == nullptr) {
    avformat_free_context(fmt_ctx);
    return false;
  }
  AVStream* stream = avformat_new_stream(fmt_ctx, codec);
  AVCodecContext* enc = avcodec_alloc_context3(codec);
  if (stream == nullptr || enc == nullptr) {
    if (enc != nullptr) avcodec_free_context(&enc);
    avformat_free_context(fmt_ctx);
    return false;
  }

  enc->width = coded_w;
  enc->height = coded_h;
  enc->pix_fmt = AV_PIX_FMT_YUV420P;
  enc->time_base = AVRational{1, 30};
  enc->framerate = AVRational{30, 1};
  enc->gop_size = 15;
  enc->max_b_frames = 0;
  enc->bit_rate = 400'000;
  enc->color_primaries = AVCOL_PRI_BT709;
  enc->color_trc = AVCOL_TRC_BT709;
  enc->colorspace = AVCOL_SPC_BT709;
  enc->color_range = AVCOL_RANGE_MPEG;
  if ((fmt_ctx->oformat->flags & AVFMT_GLOBALHEADER) != 0) {
    enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
  }
  av_opt_set(enc->priv_data, "preset", "ultrafast", 0);
  av_opt_set(enc->priv_data, "crf", "16", 0);

  bool ok = (avcodec_open2(enc, codec, nullptr) >= 0) &&
            (avcodec_parameters_from_context(stream->codecpar, enc) >= 0);
  stream->time_base = enc->time_base;

  // 顺时针 90° DisplayMatrix（FFmpeg 约定正角度为逆时针，故传 -90）。
  if (ok) {
    auto* matrix = static_cast<std::int32_t*>(av_mallocz(9 * sizeof(std::int32_t)));
    if (matrix == nullptr) {
      ok = false;
    } else {
      av_display_rotation_set(matrix, -90.0);
      if (av_packet_side_data_add(&stream->codecpar->coded_side_data,
                                  &stream->codecpar->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX,
                                  matrix, 9 * sizeof(std::int32_t), 0) == nullptr) {
        av_free(matrix);
        ok = false;
      }
    }
  }

  if (ok && avio_open(&fmt_ctx->pb, path_str.c_str(), AVIO_FLAG_WRITE) < 0) ok = false;
  if (ok && avformat_write_header(fmt_ctx, nullptr) < 0) ok = false;

  AVFrame* frame = av_frame_alloc();
  AVPacket* pkt = av_packet_alloc();
  if (ok && (frame == nullptr || pkt == nullptr)) ok = false;

  auto flush_packets = [&]() -> bool {
    for (;;) {
      const int ret = avcodec_receive_packet(enc, pkt);
      if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) return true;
      if (ret < 0) return false;
      av_packet_rescale_ts(pkt, enc->time_base, stream->time_base);
      pkt->stream_index = stream->index;
      const int wr = av_interleaved_write_frame(fmt_ctx, pkt);
      av_packet_unref(pkt);
      if (wr < 0) return false;
    }
  };

  if (ok) {
    frame->format = enc->pix_fmt;
    frame->width = enc->width;
    frame->height = enc->height;
    ok = (av_frame_get_buffer(frame, 32) >= 0);
  }
  if (ok) {
    // 四象限不同亮色度，便于严格检验旋转方向完全一致。
    for (int f = 0; f < 6 && ok; ++f) {
      ok = (av_frame_make_writable(frame) >= 0);
      if (!ok) break;
      for (int y = 0; y < coded_h; ++y) {
        for (int x = 0; x < coded_w; ++x) {
          const bool right = (x >= coded_w / 2);
          const bool bottom = (y >= coded_h / 2);
          std::uint8_t yv = 60;
          if (!right && !bottom) yv = 76;
          else if (right && !bottom) yv = 149;
          else if (!right && bottom) yv = 40;
          else yv = 210;
          frame->data[0][y * frame->linesize[0] + x] = yv;
        }
      }
      for (int y = 0; y < coded_h / 2; ++y) {
        for (int x = 0; x < coded_w / 2; ++x) {
          const bool right = (x >= coded_w / 4);
          const bool bottom = (y >= coded_h / 4);
          std::uint8_t u = 128;
          std::uint8_t v = 128;
          if (!right && !bottom) { u = 90; v = 220; }       // 红
          else if (right && !bottom) { u = 54; v = 34; }    // 绿
          else if (!right && bottom) { u = 230; v = 110; }  // 蓝
          else { u = 32; v = 146; }                         // 黄
          frame->data[1][y * frame->linesize[1] + x] = u;
          frame->data[2][y * frame->linesize[2] + x] = v;
        }
      }
      frame->pts = f;
      if (avcodec_send_frame(enc, frame) < 0 || !flush_packets()) ok = false;
    }
    if (ok && (avcodec_send_frame(enc, nullptr) < 0 || !flush_packets())) ok = false;
    if (ok && av_write_trailer(fmt_ctx) < 0) ok = false;
  }

  if (pkt != nullptr) av_packet_free(&pkt);
  if (frame != nullptr) av_frame_free(&frame);
  if (fmt_ctx->pb != nullptr) avio_closep(&fmt_ctx->pb);
  avcodec_free_context(&enc);
  avformat_free_context(fmt_ctx);
  return ok;
}

bool decoded_images_equal(const DecodedImage& a, const DecodedImage& b) {
  if (a.width != b.width || a.height != b.height || !a.frame.valid() || !b.frame.valid()) {
    return false;
  }
  const auto* pa = a.frame.as<std::uint8_t>();
  const auto* pb = b.frame.as<std::uint8_t>();
  if (pa == nullptr || pb == nullptr) {
    return false;
  }
  const std::size_t row_bytes = static_cast<std::size_t>(a.width) * 4U;
  for (std::uint32_t y = 0; y < a.height; ++y) {
    if (std::memcmp(pa + static_cast<std::size_t>(y) * a.stride,
                    pb + static_cast<std::size_t>(y) * b.stride, row_bytes) != 0) {
      return false;
    }
  }
  return true;
}

TEST(MediaGrabber, DirectConstructionOpenAndLifecycleSafety) {
  // 1) 无效路径直构：不抛异常，valid() 为 false，grab 返回错误
  MediaGrabber missing("definitely_missing_video_file_12345.mp4");
  EXPECT_FALSE(missing.valid());
  EXPECT_FALSE(missing.status().ok());
  EXPECT_EQ(missing.width(), 0U);
  EXPECT_EQ(missing.height(), 0U);
  EXPECT_EQ(missing.duration(), std::chrono::nanoseconds::zero());
  EXPECT_FALSE(missing.grab(std::chrono::milliseconds(0)).has_value());

  // 2) 空路径工厂打开返回 invalid_argument
  auto empty_open = MediaGrabber::open("");
  ASSERT_FALSE(empty_open.has_value());
  EXPECT_EQ(empty_open.error(), ErrorCode::invalid_argument);

  // 3) 合法视频直构 + 移动语义 + 显式 close
  const std::filesystem::path video = data_path("media-720p/BigBuckBunny-720p-av.mp4");
  ASSERT_TRUE(std::filesystem::exists(video));

  MediaGrabber g1(video.string());
  ASSERT_TRUE(g1.valid());
  EXPECT_TRUE(g1.status().ok());
  EXPECT_FALSE(g1.using_gpu_renderer());
  EXPECT_FALSE(g1.batch_running());
  EXPECT_EQ(g1.width(), 1280U);
  EXPECT_EQ(g1.height(), 720U);
  EXPECT_TRUE(g1.duration() > std::chrono::seconds(1));

  // 负时间戳单帧抓取返回 invalid_argument
  auto neg = g1.grab(std::chrono::milliseconds(-10));
  ASSERT_FALSE(neg.has_value());
  EXPECT_EQ(neg.error(), ErrorCode::invalid_argument);

  // 移动后原对象失效、新对象正常抓帧
  MediaGrabber g2(std::move(g1));
  EXPECT_FALSE(g1.valid());
  ASSERT_TRUE(g2.valid());
  auto f = g2.grab(std::chrono::milliseconds(500));
  ASSERT_TRUE(f.has_value());
  EXPECT_EQ(f.value().width, 1280U);
  EXPECT_EQ(f.value().height, 720U);

  // 显式关闭后返回 not_ready
  g2.close();
  EXPECT_FALSE(g2.valid());
  auto after_close = g2.grab(std::chrono::milliseconds(500));
  ASSERT_FALSE(after_close.has_value());
  EXPECT_EQ(after_close.error(), ErrorCode::not_ready);
}

TEST(MediaGrabber, CrossValidateSingleFrameAgainstEditorGrabber) {
  TempDir dir("cross_single");
  const std::filesystem::path video = data_path("media-720p/BigBuckBunny-720p-av.mp4");
  ASSERT_TRUE(std::filesystem::exists(video));

  MediaGrabber light(video.string());
  ASSERT_TRUE(light.valid());

  auto ref_editor = open_reference_editor_grabber(video);
  ASSERT_TRUE(ref_editor.has_value());
  auto& ref = ref_editor.value()->grabber();

  // 1) 多时刻内存像素逐字节对比：MediaGrabber vs YACutEditor + YACutGrabber
  const std::vector<std::chrono::nanoseconds> test_pts = {
      std::chrono::milliseconds(0),
      std::chrono::milliseconds(500),
      std::chrono::milliseconds(1500),
      std::chrono::milliseconds(3000),
  };
  for (std::chrono::nanoseconds ts : test_pts) {
    auto f_light = light.grab(ts);
    auto f_ref = ref.grab(ts);
    ASSERT_TRUE(f_light.has_value());
    ASSERT_TRUE(f_ref.has_value());
    EXPECT_EQ(f_light.value().width, f_ref.value().width);
    EXPECT_EQ(f_light.value().height, f_ref.value().height);
    EXPECT_EQ(f_light.value().stride, f_ref.value().stride);
    EXPECT_EQ(f_light.value().pixels, f_ref.value().pixels);
  }

  // 2) 缩放（单边推算 / aspect_fill）与 keyframe_before 逐字节对比
  MediaGrabOptions scaled_mopts;
  scaled_mopts.width = 320;
  scaled_mopts.height = 0;
  GrabOptions scaled_opts;
  scaled_opts.width = 320;
  scaled_opts.height = 0;
  auto s_light = light.grab(std::chrono::milliseconds(1200), scaled_mopts);
  auto s_ref = ref.grab(std::chrono::milliseconds(1200), scaled_opts);
  ASSERT_TRUE(s_light.has_value());
  ASSERT_TRUE(s_ref.has_value());
  EXPECT_EQ(s_light.value().width, 320U);
  EXPECT_EQ(s_light.value().height, 180U);
  EXPECT_EQ(s_light.value().pixels, s_ref.value().pixels);

  MediaGrabOptions kf_mopts;
  kf_mopts.width = 300;
  kf_mopts.height = 300;
  kf_mopts.fill_mode = FillMode::aspect_fill;
  kf_mopts.tolerance = GrabTolerance::keyframe_before();
  GrabOptions kf_opts;
  kf_opts.width = 300;
  kf_opts.height = 300;
  kf_opts.fill_mode = FillMode::aspect_fill;
  kf_opts.keyframe_only = true;
  auto k_light = light.grab(std::chrono::milliseconds(2200), kf_mopts);
  auto k_ref = ref.grab(std::chrono::milliseconds(2200), kf_opts);
  ASSERT_TRUE(k_light.has_value());
  ASSERT_TRUE(k_ref.has_value());
  EXPECT_EQ(k_light.value().pixels, k_ref.value().pixels);

  // 3) 落盘 PNG 对比：MediaGrabber::save vs YACutEditor + YACutGrabber::save
  const std::filesystem::path light_png = dir.path / "light.png";
  const std::filesystem::path ref_png = dir.path / "ref.png";
  MediaGrabSaveOptions msave_opts;
  msave_opts.grab.width = 480;
  msave_opts.format = ImageEncodeFormat::png;
  GrabSaveOptions save_opts;
  save_opts.grab.width = 480;
  save_opts.format = ImageEncodeFormat::png;
  ASSERT_TRUE(light.save(std::chrono::milliseconds(1800), light_png.string(), msave_opts).ok());
  ASSERT_TRUE(ref.save(std::chrono::milliseconds(1800), ref_png.string(), save_opts).ok());

  FFmpegSoftImageDecoder decoder;
  auto img_light = decoder.decode_file(light_png.string());
  auto img_ref = decoder.decode_file(ref_png.string());
  ASSERT_TRUE(img_light.has_value());
  ASSERT_TRUE(img_ref.has_value());
  EXPECT_EQ(img_light.value().width, img_ref.value().width);
  EXPECT_EQ(img_light.value().height, img_ref.value().height);
  EXPECT_TRUE(decoded_images_equal(img_light.value(), img_ref.value()));
}

TEST(MediaGrabber, CrossValidateBatchAndContactSheetAgainstEditorGrabber) {
  TempDir dir("cross_batch");
  const std::filesystem::path video = data_path("media-720p/BigBuckBunny-720p-av.mp4");
  ASSERT_TRUE(std::filesystem::exists(video));

  auto opened = MediaGrabber::open(video.string());
  ASSERT_TRUE(opened.has_value());
  MediaGrabber& light = *opened.value();

  auto ref_editor = open_reference_editor_grabber(video);
  ASSERT_TRUE(ref_editor.has_value());
  auto& ref = ref_editor.value()->grabber();

  // 含乱序、重复、负值、超 duration 越界的请求列表
  const std::vector<std::chrono::nanoseconds> timestamps = {
      std::chrono::milliseconds(2500),
      std::chrono::milliseconds(500),
      std::chrono::milliseconds(500),
      std::chrono::milliseconds(-200),
      std::chrono::seconds(999),
      std::chrono::milliseconds(1500),
  };

  MediaGrabSaveOptions mbatch_opts;
  mbatch_opts.grab.width = 240;
  mbatch_opts.format = ImageEncodeFormat::png;
  GrabSaveOptions batch_opts;
  batch_opts.grab.width = 240;
  batch_opts.format = ImageEncodeFormat::png;

  const std::filesystem::path light_dir = dir.path / "light_batch";
  const std::filesystem::path ref_dir = dir.path / "ref_batch";
  std::filesystem::create_directories(light_dir);
  std::filesystem::create_directories(ref_dir);

  auto light_paths = light.save_batch(timestamps, light_dir.string(), "f_", mbatch_opts);
  auto ref_paths = ref.save_batch(timestamps, ref_dir.string(), "f_", batch_opts);
  ASSERT_TRUE(light_paths.has_value());
  ASSERT_TRUE(ref_paths.has_value());
  ASSERT_EQ(light_paths.value().size(), timestamps.size());
  ASSERT_EQ(ref_paths.value().size(), timestamps.size());

  FFmpegSoftImageDecoder decoder;
  for (std::size_t i = 0; i < timestamps.size(); ++i) {
    auto img_a = decoder.decode_file(light_paths.value()[i]);
    auto img_b = decoder.decode_file(ref_paths.value()[i]);
    ASSERT_TRUE(img_a.has_value());
    ASSERT_TRUE(img_b.has_value());
    EXPECT_EQ(img_a.value().width, img_b.value().width);
    EXPECT_EQ(img_a.value().height, img_b.value().height);
    EXPECT_TRUE(decoded_images_equal(img_a.value(), img_b.value()));
  }

  // Contact Sheet（PNG 无损含时间码角标）逐像素对比
  MediaContactSheetOptions msheet_opts;
  msheet_opts.timestamps = {
      std::chrono::milliseconds(200),
      std::chrono::milliseconds(1200),
      std::chrono::milliseconds(2400),
      std::chrono::milliseconds(3600),
  };
  msheet_opts.columns = 2;
  msheet_opts.rows = 2;
  msheet_opts.cell_width = 160;
  msheet_opts.padding = 4;
  msheet_opts.draw_timecode = true;
  msheet_opts.format = ImageEncodeFormat::png;

  ContactSheetOptions sheet_opts;
  sheet_opts.timestamps = msheet_opts.timestamps;
  sheet_opts.columns = 2;
  sheet_opts.rows = 2;
  sheet_opts.cell_width = 160;
  sheet_opts.padding = 4;
  sheet_opts.draw_timecode = true;
  sheet_opts.format = ImageEncodeFormat::png;

  const std::filesystem::path light_sheet = dir.path / "light_sheet.png";
  const std::filesystem::path ref_sheet = dir.path / "ref_sheet.png";
  ASSERT_TRUE(light.save_contact_sheet(light_sheet.string(), msheet_opts).ok());
  ASSERT_TRUE(ref.save_contact_sheet(ref_sheet.string(), sheet_opts).ok());

  auto sheet_a = decoder.decode_file(light_sheet.string());
  auto sheet_b = decoder.decode_file(ref_sheet.string());
  ASSERT_TRUE(sheet_a.has_value());
  ASSERT_TRUE(sheet_b.has_value());
  EXPECT_EQ(sheet_a.value().width, sheet_b.value().width);
  EXPECT_EQ(sheet_a.value().height, sheet_b.value().height);
  EXPECT_TRUE(decoded_images_equal(sheet_a.value(), sheet_b.value()));
}

TEST(MediaGrabber, AsyncBatchDedupFaultToleranceCancelAndRecovery) {
  const std::filesystem::path video = data_path("media-720p/BigBuckBunny-720p-av.mp4");
  ASSERT_TRUE(std::filesystem::exists(video));

  MediaGrabber grabber(video.string());
  ASSERT_TRUE(grabber.valid());

  // 1) 乱序 + 重复 + 越界异步批量抓帧
  const std::vector<std::chrono::nanoseconds> reqs = {
      std::chrono::milliseconds(2000),
      std::chrono::milliseconds(-50),
      std::chrono::milliseconds(0),
      std::chrono::milliseconds(2000),
      std::chrono::seconds(999),
      std::chrono::seconds(888),
      std::chrono::milliseconds(1000),
  };

  std::mutex mu;
  std::vector<bool> seen(reqs.size(), false);
  std::vector<GrabbedFrame> frames(reqs.size());
  bool finished = false;
  bool item_after_finish = false;
  GrabBatchSummary summary{};

  MediaGrabOptions opts;
  opts.width = 160;

  ASSERT_TRUE(grabber
                  .grab_batch_async(
                      reqs,
                      [&](GrabBatchItem item) {
                        std::lock_guard<std::mutex> lock(mu);
                        if (finished) {
                          item_after_finish = true;
                        }
                        if (item.request_index < reqs.size() && item.frame.has_value()) {
                          seen[item.request_index] = true;
                          frames[item.request_index] = std::move(item.frame.value());
                        }
                      },
                      [&](const GrabBatchSummary& s) {
                        std::lock_guard<std::mutex> lock(mu);
                        summary = s;
                        finished = true;
                      },
                      opts)
                  .ok());

  ASSERT_TRUE(grabber.wait_batch().ok());
  EXPECT_FALSE(grabber.batch_running());
  EXPECT_TRUE(finished);
  EXPECT_FALSE(item_after_finish);
  EXPECT_TRUE(summary.status.ok());
  EXPECT_EQ(summary.requested_count, reqs.size());
  EXPECT_EQ(summary.completed_count, reqs.size());
  // 7 个请求去重后应为 4 个唯一时刻（0ms, 1000ms, 2000ms, duration-1ns）
  EXPECT_EQ(summary.unique_decoded_count, std::size_t{4});

  for (std::size_t i = 0; i < reqs.size(); ++i) {
    EXPECT_TRUE(seen[i]);
    EXPECT_EQ(frames[i].width, 160U);
    EXPECT_EQ(frames[i].height, 90U);
  }
  // 负值与 0 归并、相同 2000ms 归并、两个超 duration 归并，像素应严格一致
  EXPECT_EQ(frames[1].pixels, frames[2].pixels);
  EXPECT_EQ(frames[0].pixels, frames[3].pixels);
  EXPECT_EQ(frames[4].pixels, frames[5].pixels);

  // 2) 运行中取消 + wait_batch + 后续单帧恢复
  std::vector<std::chrono::nanoseconds> many;
  many.reserve(60);
  for (int i = 0; i < 60; ++i) {
    many.push_back(std::chrono::milliseconds(i * 150));
  }
  std::atomic<int> finish_calls{0};
  ASSERT_TRUE(grabber
                  .grab_batch_async(
                      many,
                      [](GrabBatchItem) {},
                      [&](const GrabBatchSummary&) { finish_calls.fetch_add(1); }, opts)
                  .ok());
  ASSERT_TRUE(grabber.cancel_batch().ok());
  ASSERT_TRUE(grabber.wait_batch().ok());
  EXPECT_EQ(finish_calls.load(), 1);
  EXPECT_FALSE(grabber.batch_running());

  auto recovered = grabber.grab(std::chrono::milliseconds(800), opts);
  ASSERT_TRUE(recovered.has_value());
  EXPECT_EQ(recovered.value().width, 160U);
  EXPECT_EQ(recovered.value().height, 90U);
}

TEST(MediaGrabber, WaitBatchAndRestartFromFinishReturnInvalidArgumentWithoutDeadlock) {
  const std::filesystem::path video = data_path("media-720p/BigBuckBunny-720p-av.mp4");
  ASSERT_TRUE(std::filesystem::exists(video));

  MediaGrabber grabber(video.string());
  ASSERT_TRUE(grabber.valid());

  MediaGrabOptions opts;
  opts.width = 160;
  std::atomic<bool> finish_called{false};
  std::atomic<int> wait_error{static_cast<int>(ErrorCode::none)};
  std::atomic<int> restart_error{static_cast<int>(ErrorCode::none)};

  ASSERT_TRUE(grabber
                  .grab_batch_async(
                      {std::chrono::milliseconds(0)},
                      [](GrabBatchItem) {},
                      [&](const GrabBatchSummary&) {
                        wait_error.store(static_cast<int>(grabber.wait_batch().error()),
                                         std::memory_order_release);
                        restart_error.store(
                            static_cast<int>(grabber
                                                 .grab_batch_async(
                                                     {std::chrono::milliseconds(0)},
                                                     [](GrabBatchItem) {},
                                                     [](const GrabBatchSummary&) {}, opts)
                                                 .error()),
                            std::memory_order_release);
                        finish_called.store(true, std::memory_order_release);
                      },
                      opts)
                  .ok());

  ASSERT_TRUE(grabber.wait_batch().ok());
  EXPECT_TRUE(finish_called.load(std::memory_order_acquire));
  EXPECT_EQ(wait_error.load(std::memory_order_acquire),
            static_cast<int>(ErrorCode::invalid_argument));
  EXPECT_EQ(restart_error.load(std::memory_order_acquire),
            static_cast<int>(ErrorCode::invalid_argument));
  EXPECT_FALSE(grabber.batch_running());
}

TEST(MediaGrabber, CrossValidateRotatedOrientationAgainstEditorGrabber) {
  TempDir dir("cross_rotate");
  const std::filesystem::path rotated_mp4 = dir.path / "rot90.mp4";
  ASSERT_TRUE(write_rotated_90_cw_mp4(rotated_mp4, 160, 96));

  MediaGrabber light(rotated_mp4.string());
  ASSERT_TRUE(light.valid());
  // 编码 160x96 + 顺时针 90° -> 显示宽高应为 96x160
  EXPECT_EQ(light.width(), 96U);
  EXPECT_EQ(light.height(), 160U);

  auto ref_editor = open_reference_editor_grabber(rotated_mp4);
  ASSERT_TRUE(ref_editor.has_value());
  auto& ref = ref_editor.value()->grabber();

  const std::filesystem::path light_png = dir.path / "rot_light.png";
  const std::filesystem::path ref_png = dir.path / "rot_ref.png";
  MediaGrabSaveOptions mopts;
  mopts.format = ImageEncodeFormat::png;
  GrabSaveOptions opts;
  opts.format = ImageEncodeFormat::png;
  ASSERT_TRUE(light.save(std::chrono::milliseconds(66), light_png.string(), mopts).ok());
  ASSERT_TRUE(ref.save(std::chrono::milliseconds(66), ref_png.string(), opts).ok());

  FFmpegSoftImageDecoder decoder;
  auto img_light = decoder.decode_file(light_png.string());
  auto img_ref = decoder.decode_file(ref_png.string());
  ASSERT_TRUE(img_light.has_value());
  ASSERT_TRUE(img_ref.has_value());
  EXPECT_EQ(img_light.value().width, 96U);
  EXPECT_EQ(img_light.value().height, 160U);
  EXPECT_EQ(img_light.value().width, img_ref.value().width);
  EXPECT_EQ(img_light.value().height, img_ref.value().height);
  EXPECT_TRUE(decoded_images_equal(img_light.value(), img_ref.value()));
}

TEST(MediaGrabber, ToleranceShortCircuitsExpectVsActualPtsAndBatchCoalescing) {
  const std::filesystem::path video = data_path("media-720p/BigBuckBunny-720p-av.mp4");
  ASSERT_TRUE(std::filesystem::exists(video));

  MediaGrabber grabber(video.string());
  ASSERT_TRUE(grabber.valid());

  // 取得容器关键帧时间戳，便于精确验证前后关键帧吸附与非关键帧提前停解。
  KeyframeFilterOptions all_kf_filter;
  all_kf_filter.min_interval = std::chrono::nanoseconds::zero();
  all_kf_filter.max_frames = 0;
  const std::vector<std::chrono::nanoseconds> kfs = grabber.keyframe_timestamps(all_kf_filter);
  ASSERT_TRUE(kfs.size() >= 2U);

  // 1) 精确模式：expect_pts == 请求时刻，actual_pts <= expect_pts 且落在紧邻帧内。
  const auto exact_target = std::chrono::milliseconds(1500);
  auto exact_f = grabber.grab(exact_target);
  ASSERT_TRUE(exact_f.has_value());
  EXPECT_EQ(exact_f.value().expect_pts, exact_target);
  EXPECT_TRUE(exact_f.value().actual_pts <= exact_target);
  EXPECT_TRUE(exact_target - exact_f.value().actual_pts < std::chrono::milliseconds(100));

  // 2) 第 0 层（缓存窗口零解码命中）：刚解完 exact_target，在其 ±120ms 半径内再次请求，
  //    直接复用同一已缓存帧（actual_pts 与像素均完全一致）。
  MediaGrabOptions cache_opts;
  cache_opts.tolerance = GrabTolerance::within(std::chrono::milliseconds(120));
  const auto near_after = exact_f.value().actual_pts + std::chrono::milliseconds(60);
  auto cached_hit_after = grabber.grab(near_after, cache_opts);
  ASSERT_TRUE(cached_hit_after.has_value());
  EXPECT_EQ(cached_hit_after.value().expect_pts, near_after);
  EXPECT_EQ(cached_hit_after.value().actual_pts, exact_f.value().actual_pts);
  EXPECT_EQ(cached_hit_after.value().pixels, exact_f.value().pixels);

  const auto near_before = exact_f.value().actual_pts - std::chrono::milliseconds(60);
  auto cached_hit_before = grabber.grab(near_before, cache_opts);
  ASSERT_TRUE(cached_hit_before.has_value());
  EXPECT_EQ(cached_hit_before.value().expect_pts, near_before);
  EXPECT_EQ(cached_hit_before.value().actual_pts, exact_f.value().actual_pts);
  EXPECT_EQ(cached_hit_before.value().pixels, exact_f.value().pixels);

  // 3) 第 1 层（向后关键帧吸附）：请求紧邻 kfs[1] 之前 80ms，允许 after=200ms 时直接吸附到 kfs[1]。
  if (kfs[1] > std::chrono::milliseconds(300)) {
    const auto before_kf1 = kfs[1] - std::chrono::milliseconds(80);
    MediaGrabOptions snap_after_opts;
    snap_after_opts.tolerance = GrabTolerance{std::chrono::milliseconds(0),
                                              std::chrono::milliseconds(200)};
    auto snapped = grabber.grab(before_kf1, snap_after_opts);
    ASSERT_TRUE(snapped.has_value());
    EXPECT_EQ(snapped.value().expect_pts, before_kf1);
    EXPECT_TRUE(snapped.value().actual_pts >= before_kf1);
    EXPECT_TRUE(snapped.value().actual_pts <= before_kf1 + std::chrono::milliseconds(200));

    // nearest_keyframe 也应选距离更近的 kfs[1]（仅差 80ms，远小于到 kfs[0] 的距离）。
    MediaGrabOptions nearest_opts;
    nearest_opts.tolerance = GrabTolerance::nearest_keyframe();
    auto nearest = grabber.grab(before_kf1, nearest_opts);
    ASSERT_TRUE(nearest.has_value());
    EXPECT_EQ(nearest.value().expect_pts, before_kf1);
    EXPECT_EQ(nearest.value().actual_pts, snapped.value().actual_pts);

    // keyframe_before 则严格不跨过目标，应落在 kfs[0]。
    MediaGrabOptions kb_opts;
    kb_opts.tolerance = GrabTolerance::keyframe_before();
    auto kb = grabber.grab(before_kf1, kb_opts);
    ASSERT_TRUE(kb.has_value());
    EXPECT_EQ(kb.value().expect_pts, before_kf1);
    EXPECT_TRUE(kb.value().actual_pts <= before_kf1);
  }

  // 4) 第 2 层（无关键帧落入窗口时的提前停解）：
  //    选取远离任意关键帧的 GOP 中段，设 before=350ms, after=0，验证 actual_pts 落在 [target-350ms, target] 内
  //    且显著早于 target（证明解码在进入容差窗口后即刻停解，没有一直解到 target）。
  const auto gop = kfs[1] - kfs[0];
  ASSERT_TRUE(gop >= std::chrono::milliseconds(800));
  {
    // 先用 keyframe_before 复位缓存，确保不走第 0 层缓存命中。
    MediaGrabOptions reset_opts;
    reset_opts.tolerance = GrabTolerance::keyframe_before();
    ASSERT_TRUE(grabber.grab(std::chrono::milliseconds(0), reset_opts).has_value());

    const auto mid_gop =
        kfs[0] + std::min<std::chrono::nanoseconds>(std::chrono::milliseconds(1000), gop * 3 / 4);
    constexpr auto kBeforeTol = std::chrono::milliseconds(350);
    MediaGrabOptions early_opts;
    early_opts.tolerance = GrabTolerance{kBeforeTol, std::chrono::milliseconds(0)};
    auto early = grabber.grab(mid_gop, early_opts);
    ASSERT_TRUE(early.has_value());
    EXPECT_EQ(early.value().expect_pts, mid_gop);
    EXPECT_TRUE(early.value().actual_pts >= mid_gop - kBeforeTol);
    EXPECT_TRUE(early.value().actual_pts <= mid_gop);
    // 提前停解应在进入 [mid_gop - 350ms, mid_gop] 后首帧即返回，早于 mid_gop 至少 150ms。
    EXPECT_TRUE(early.value().actual_pts <= mid_gop - std::chrono::milliseconds(150));
  }

  // 5) 第 3 层（批量容差关键帧归并）：同一关键帧附近的多个不同时间戳在容差模式下自动合并为 1 次解码。
  if (kfs[1] > std::chrono::milliseconds(200)) {
    const std::vector<std::chrono::nanoseconds> around_kf1 = {
        kfs[1] - std::chrono::milliseconds(80),
        kfs[1],
        kfs[1] + std::chrono::milliseconds(80),
    };
    MediaGrabOptions batch_tol_opts;
    batch_tol_opts.width = 160;
    batch_tol_opts.tolerance = GrabTolerance::within(std::chrono::milliseconds(150));

    std::mutex mu;
    std::vector<GrabbedFrame> items(around_kf1.size());
    GrabBatchSummary summary{};
    ASSERT_TRUE(grabber
                    .grab_batch_async(
                        around_kf1,
                        [&](GrabBatchItem item) {
                          std::lock_guard<std::mutex> lock(mu);
                          if (item.request_index < items.size() && item.frame.has_value()) {
                            items[item.request_index] = std::move(item.frame.value());
                          }
                        },
                        [&](const GrabBatchSummary& s) {
                          std::lock_guard<std::mutex> lock(mu);
                          summary = s;
                        },
                        batch_tol_opts)
                    .ok());
    ASSERT_TRUE(grabber.wait_batch().ok());
    EXPECT_TRUE(summary.status.ok());
    EXPECT_EQ(summary.requested_count, around_kf1.size());
    EXPECT_EQ(summary.completed_count, around_kf1.size());
    EXPECT_EQ(summary.unique_decoded_count, std::size_t{1});
    for (std::size_t i = 0; i < around_kf1.size(); ++i) {
      EXPECT_EQ(items[i].expect_pts, around_kf1[i]);
      EXPECT_EQ(items[i].actual_pts, items[0].actual_pts);
    }
    EXPECT_EQ(items[0].pixels, items[1].pixels);
    EXPECT_EQ(items[1].pixels, items[2].pixels);
  }
}

TEST(MediaGrabber, KeyframeTimestampsAndSaveKeyframesRespectFilterAndOrientation) {
  TempDir dir("save_keyframes");
  const std::filesystem::path video = data_path("media-720p/BigBuckBunny-720p-av.mp4");
  ASSERT_TRUE(std::filesystem::exists(video));

  MediaGrabber grabber(video.string());
  ASSERT_TRUE(grabber.valid());

  KeyframeFilterOptions filter;
  filter.min_interval = std::chrono::seconds(2);
  filter.max_frames = 3;
  const std::vector<std::chrono::nanoseconds> ts = grabber.keyframe_timestamps(filter);
  ASSERT_TRUE(!ts.empty());
  EXPECT_TRUE(ts.size() <= std::size_t{3});
  for (std::size_t i = 1; i < ts.size(); ++i) {
    EXPECT_TRUE(ts[i] - ts[i - 1] >= std::chrono::seconds(2));
  }

  MediaGrabSaveOptions save_opts;
  save_opts.grab.width = 240;
  save_opts.format = ImageEncodeFormat::png;
  auto saved = grabber.save_keyframes(dir.path.string(), "kf_", filter, save_opts);
  ASSERT_TRUE(saved.has_value());
  ASSERT_EQ(saved.value().size(), ts.size());

  FFmpegSoftImageDecoder decoder;
  for (std::size_t i = 0; i < saved.value().size(); ++i) {
    const MediaKeyframeInfo& info = saved.value()[i];
    EXPECT_TRUE(std::filesystem::exists(info.path));
    EXPECT_EQ(info.width, 240U);
    EXPECT_EQ(info.height, 135U);
    if (i > 0) {
      EXPECT_TRUE(info.pts > saved.value()[i - 1].pts);
    }
    auto img = decoder.decode_file(info.path);
    ASSERT_TRUE(img.has_value());
    EXPECT_EQ(img.value().width, 240U);
    EXPECT_EQ(img.value().height, 135U);
  }

  // 旋转 90° CW 视频导出关键帧时同样自动应用显示方向（96x160）。
  const std::filesystem::path rotated_mp4 = dir.path / "rot_kf.mp4";
  ASSERT_TRUE(write_rotated_90_cw_mp4(rotated_mp4, 160, 96));
  MediaGrabber rot_grabber(rotated_mp4.string());
  ASSERT_TRUE(rot_grabber.valid());

  const std::filesystem::path rot_dir = dir.path / "rot_kfs";
  std::filesystem::create_directories(rot_dir);
  KeyframeFilterOptions rot_filter;
  rot_filter.min_interval = std::chrono::nanoseconds::zero();
  MediaGrabSaveOptions rot_save;
  rot_save.format = ImageEncodeFormat::png;
  auto rot_kfs = rot_grabber.save_keyframes(rot_dir.string(), "rkf_", rot_filter, rot_save);
  ASSERT_TRUE(rot_kfs.has_value());
  ASSERT_TRUE(!rot_kfs.value().empty());
  EXPECT_EQ(rot_kfs.value()[0].width, 96U);
  EXPECT_EQ(rot_kfs.value()[0].height, 160U);
}

}  // namespace
