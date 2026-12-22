// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/export_checkpoint.hpp"
#include "yacut/editor/exporter.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "yacut/config.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/dsp/loudness.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/media_probe.hpp"
#include "yacut/ffmpeg/media_stream_reader.hpp"
#include "yacut/ffmpeg/soft_audio_decoder.hpp"
#include "yacut/ffmpeg/soft_video_decoder.hpp"
#include "support/test_framework.hpp"

extern "C" {
#include <libavformat/avformat.h>
}

namespace {

using yacut::core::ChannelLayout;
using yacut::core::ErrorCode;
using yacut::core::Expected;
using yacut::core::LoudnessMeter;
using yacut::core::RationalFps;
using yacut::core::Status;
using yacut::core::TokenContext;
using yacut::core::VideoToken;
using yacut::core::sync_wait;
using yacut::draft::AssetOpener;
using yacut::editor::AudioExportCodec;
using yacut::editor::EditorConfig;
using yacut::editor::ExportCheckpoint;
using yacut::editor::ExportConfig;
using yacut::editor::ExportSnapshot;
using yacut::editor::ExportState;
using yacut::editor::YACutEditor;
using yacut::editor::YACutExporter;
using yacut::ffmpeg::ContainerInfo;
using yacut::ffmpeg::EncodedPacket;
using yacut::ffmpeg::FFmpegSoftAudioDecoder;
using yacut::ffmpeg::FFmpegSoftVideoDecoder;
using yacut::ffmpeg::MediaStreamReader;
using yacut::ffmpeg::StreamKind;

class FileExistsOpener final : public AssetOpener {
 public:
  Status open(std::string_view, std::string_view path) override {
    if (!std::filesystem::exists(std::filesystem::path(path))) {
      return ErrorCode::container_open_failed;
    }
    return {};
  }
};

struct TempDirGuard {
  std::filesystem::path dir;
  explicit TempDirGuard(const char* suffix) {
    dir = std::filesystem::temp_directory_path() / suffix;
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
  }
  ~TempDirGuard() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

std::string test_video_container_format() {
#if YACUT_ALLOW_GPL_CODECS
  return "mp4";
#else
  return "mov";
#endif
}

std::string test_video_container_ext() {
#if YACUT_ALLOW_GPL_CODECS
  return ".mp4";
#else
  return ".mov";
#endif
}

void configure_test_soft_video(ExportConfig& cfg, RationalFps fps) {
  cfg.container.format = test_video_container_format();
  cfg.video.enabled = true;
#if YACUT_ALLOW_GPL_CODECS
  cfg.video.codec = yacut::hal::VideoCodec::h264;
#else
  cfg.video.codec = yacut::hal::VideoCodec::prores;
  cfg.video.profile = yacut::hal::VideoProfile::prores_422;
#endif
  cfg.video.fps = fps;
  cfg.video.speed_preset = yacut::hal::EncoderSpeedPreset::balanced;
  cfg.video.preferred_backend = "__force_soft_fallback__";
  cfg.video.allow_software_fallback = true;
}

std::filesystem::path test_media_720p_dir() {
  return std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / "media-720p";
}

std::string make_av_draft(const std::string& video_file, const std::string& audio_file,
                          std::uint32_t canvas_w, std::uint32_t canvas_h,
                          std::int64_t duration_ms) {
  return R"json({"version":2,"canvas":{"width":)json" + std::to_string(canvas_w) +
         R"json(,"height":)json" + std::to_string(canvas_h) +
         R"json(},"assets":{"v1":")json" + video_file + R"json(","a1":")json" + audio_file +
         R"json("},"tracks":[{"id":"tv1","kind":"video","clips":[{"id":"cv1","type":"video","asset":"v1","layer":0,"has_audio":false,"timeline":{"start":0,"end":)json" +
         std::to_string(duration_ms) + R"json(},"source":{"in":0,"out":)json" +
         std::to_string(duration_ms) +
         R"json(}}]},{"id":"ta1","kind":"audio","clips":[{"id":"ca1","type":"audio","asset":"a1","timeline":{"start":0,"end":)json" +
         std::to_string(duration_ms) + R"json(},"source":{"in":0,"out":)json" +
         std::to_string(duration_ms) + R"json(}}]}]})json";
}

std::string make_audio_only_draft(const std::string& audio_file, std::int64_t duration_ms) {
  return R"json({"version":2,"canvas":{"width":320,"height":180},"assets":{"a1":")json" +
         audio_file +
         R"json("},"tracks":[{"id":"ta1","kind":"audio","clips":[{"id":"ca1","type":"audio","asset":"a1","timeline":{"start":0,"end":)json" +
         std::to_string(duration_ms) + R"json(},"source":{"in":0,"out":)json" +
         std::to_string(duration_ms) + R"json(}}]}]})json";
}

struct Mp4TimingInfo {
  bool opened = false;
  int video_tb_num = 0;
  int video_tb_den = 0;
  int video_avg_fps_num = 0;
  int video_avg_fps_den = 0;
  std::int64_t video_stream_duration = 0;
  std::vector<std::int64_t> video_pts;
  std::vector<std::int64_t> video_dts;
  bool has_audio = false;
  int audio_tb_num = 0;
  int audio_tb_den = 0;
  std::vector<std::int64_t> audio_dts;
  std::vector<std::int64_t> audio_durations;
};

Mp4TimingInfo inspect_mp4_timing(const std::filesystem::path& mp4) {
  Mp4TimingInfo out;
  AVFormatContext* fmt = nullptr;
  if (avformat_open_input(&fmt, mp4.string().c_str(), nullptr, nullptr) < 0 || fmt == nullptr) {
    return out;
  }
  if (avformat_find_stream_info(fmt, nullptr) < 0) {
    avformat_close_input(&fmt);
    return out;
  }
  out.opened = true;
  int v_idx = -1;
  int a_idx = -1;
  for (unsigned int i = 0; i < fmt->nb_streams; ++i) {
    const AVStream* st = fmt->streams[i];
    if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && v_idx < 0) {
      v_idx = static_cast<int>(i);
      out.video_tb_num = st->time_base.num;
      out.video_tb_den = st->time_base.den;
      out.video_avg_fps_num = st->avg_frame_rate.num;
      out.video_avg_fps_den = st->avg_frame_rate.den;
      out.video_stream_duration = st->duration;
    } else if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && a_idx < 0) {
      a_idx = static_cast<int>(i);
      out.has_audio = true;
      out.audio_tb_num = st->time_base.num;
      out.audio_tb_den = st->time_base.den;
    }
  }
  AVPacket* pkt = av_packet_alloc();
  while (pkt != nullptr && av_read_frame(fmt, pkt) >= 0) {
    if (pkt->stream_index == v_idx) {
      out.video_pts.push_back(pkt->pts);
      out.video_dts.push_back(pkt->dts);
    } else if (pkt->stream_index == a_idx) {
      out.audio_dts.push_back(pkt->dts);
      out.audio_durations.push_back(pkt->duration);
    }
    av_packet_unref(pkt);
  }
  av_packet_free(&pkt);
  avformat_close_input(&fmt);
  return out;
}

// 验证 MP4 fast_start：顶层 moov 盒必须位于 mdat 盒之前。
bool check_mp4_moov_before_mdat(const std::filesystem::path& mp4) {
  std::ifstream in(mp4, std::ios::binary);
  if (!in) {
    return false;
  }
  std::int64_t moov_pos = -1;
  std::int64_t mdat_pos = -1;
  std::uint64_t offset = 0;
  for (;;) {
    std::uint8_t hdr[8]{};
    in.read(reinterpret_cast<char*>(hdr), 8);
    if (in.gcount() != 8) {
      break;
    }
    std::uint64_t box_size = (static_cast<std::uint64_t>(hdr[0]) << 24U) |
                             (static_cast<std::uint64_t>(hdr[1]) << 16U) |
                             (static_cast<std::uint64_t>(hdr[2]) << 8U) |
                             static_cast<std::uint64_t>(hdr[3]);
    std::string_view type(reinterpret_cast<const char*>(hdr + 4), 4);
    if (type == "moov" && moov_pos < 0) {
      moov_pos = static_cast<std::int64_t>(offset);
    } else if (type == "mdat" && mdat_pos < 0) {
      mdat_pos = static_cast<std::int64_t>(offset);
    }
    if (box_size == 1U) {
      std::uint8_t ext[8]{};
      in.read(reinterpret_cast<char*>(ext), 8);
      if (in.gcount() != 8) {
        break;
      }
      box_size = 0;
      for (int i = 0; i < 8; ++i) {
        box_size = (box_size << 8U) | ext[i];
      }
    }
    if (box_size < 8U) {
      break;
    }
    offset += box_size;
    in.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
  }
  return moov_pos >= 0 && mdat_pos >= 0 && moov_pos < mdat_pos;
}

struct DecodedVideoY {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::vector<std::vector<std::uint8_t>> y_planes;
};

DecodedVideoY decode_all_y_planes(const std::filesystem::path& mp4) {
  DecodedVideoY out;
  MediaStreamReader reader;
  auto opened = reader.open(mp4.string());
  if (!opened || !opened.value().video_stream_index.has_value()) {
    return out;
  }
  const yacut::ffmpeg::StreamInfo* video = nullptr;
  for (const auto& s : opened.value().streams) {
    if (s.kind == StreamKind::video) {
      video = &s;
      break;
    }
  }
  if (video == nullptr) {
    return out;
  }

  FFmpegSoftVideoDecoder decoder;
  yacut::hal::DecoderConfig cfg;
  cfg.selected_capabilities = decoder.query_capabilities();
  cfg.selected_capabilities.codec = video->video.codec_name;
  cfg.width = video->video.width;
  cfg.height = video->video.height;
  cfg.parameter_sets = video->video.parameter_sets;
  cfg.extradata = video->video.extradata;
  cfg.bitstream_format = video->video.bitstream_format;
  if (!decoder.configure(cfg).ok()) {
    return out;
  }

  VideoToken token;
  auto drain = [&]() {
    for (;;) {
      auto f = sync_wait(decoder.retrieve(token));
      if (!f) {
        break;
      }
      out.width = f.value().width;
      out.height = f.value().height;
      const auto lay = decoder.layout();
      if (!lay.has_value() || lay->total_bytes() == 0U) {
        continue;
      }
      std::vector<std::uint8_t> yuv(lay->total_bytes());
      if (decoder.copy_yuv(f.value().frame, yuv).ok()) {
        const std::size_t y_samples = static_cast<std::size_t>(out.width) * out.height;
        if (lay->bytes_per_sample == 2U) {
          if (yuv.size() >= y_samples * 2U) {
            std::vector<std::uint8_t> y8(y_samples);
            for (std::size_t i = 0; i < y_samples; ++i) {
              const std::uint32_t lo = yuv[2U * i];
              const std::uint32_t hi = yuv[2U * i + 1U];
              const std::uint32_t s10 = lo | (hi << 8U);
              y8[i] = static_cast<std::uint8_t>(std::min<std::uint32_t>(s10 >> 2U, 255U));
            }
            out.y_planes.push_back(std::move(y8));
          }
        } else if (yuv.size() >= y_samples) {
          out.y_planes.emplace_back(yuv.begin(),
                                    yuv.begin() + static_cast<std::ptrdiff_t>(y_samples));
        }
      }
    }
  };
  for (;;) {
    auto pkt = sync_wait(reader.next_packet(StreamKind::video));
    if (!pkt) {
      if (pkt.error() == ErrorCode::container_eof) {
        static_cast<void>(decoder.signal_end_of_stream());
        drain();
      }
      break;
    }
    if (!decoder.submit_packet(pkt.value()).ok()) {
      break;
    }
    drain();
  }
  return out;
}

double compute_psnr(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
  if (a.empty() || a.size() != b.size()) {
    return 0.0;
  }
  double mse = 0.0;
  for (std::size_t i = 0; i < a.size(); ++i) {
    const double diff = static_cast<double>(a[i]) - static_cast<double>(b[i]);
    mse += diff * diff;
  }
  mse /= static_cast<double>(a.size());
  if (mse <= 1e-12) {
    return 99.0;
  }
  return 10.0 * std::log10((255.0 * 255.0) / mse);
}

struct DecodedAudioPcm {
  std::uint32_t sample_rate = 0;
  std::uint32_t channels = 0;
  std::vector<float> interleaved;
};

DecodedAudioPcm decode_all_audio(const std::filesystem::path& mp4) {
  DecodedAudioPcm out;
  MediaStreamReader reader;
  auto opened = reader.open(mp4.string());
  if (!opened || !opened.value().audio_stream_index.has_value()) {
    return out;
  }
  const yacut::ffmpeg::StreamInfo* audio = nullptr;
  for (const auto& s : opened.value().streams) {
    if (s.kind == StreamKind::audio) {
      audio = &s;
      break;
    }
  }
  if (audio == nullptr) {
    return out;
  }
  out.sample_rate = audio->audio.sample_rate;
  out.channels = audio->audio.channel_count;

  FFmpegSoftAudioDecoder decoder;
  yacut::hal::AudioDecoderConfig cfg;
  cfg.codec = audio->audio.codec_name;
  cfg.sample_rate = audio->audio.sample_rate;
  cfg.channel_count = audio->audio.channel_count;
  cfg.channel_layout = audio->audio.channel_layout;
  cfg.parameter_sets = audio->audio.parameter_sets;
  cfg.initial_padding = audio->audio.initial_padding;
  cfg.trailing_padding = audio->audio.trailing_padding;
  if (!decoder.configure(cfg).ok()) {
    return out;
  }

  TokenContext ctx{};
  auto drain = [&]() {
    for (;;) {
      auto blk = sync_wait(decoder.retrieve(ctx));
      if (!blk) {
        break;
      }
      const auto& b = blk.value();
      const auto* data = b.samples.as<float>();
      if (data == nullptr) {
        continue;
      }
      const std::size_t ch = b.channel_count;
      const std::size_t frames = b.frame_count;
      for (std::size_t f = 0; f < frames; ++f) {
        for (std::size_t c = 0; c < ch; ++c) {
          out.interleaved.push_back(data[c * frames + f]);
        }
      }
    }
  };
  for (;;) {
    auto pkt = sync_wait(reader.next_packet(StreamKind::audio));
    if (!pkt) {
      if (pkt.error() == ErrorCode::container_eof) {
        static_cast<void>(decoder.signal_end_of_stream());
        drain();
      }
      break;
    }
    if (!decoder.submit_packet(pkt.value()).ok()) {
      break;
    }
    drain();
  }
  return out;
}

double compute_rms(const std::vector<float>& pcm) {
  if (pcm.empty()) {
    return 0.0;
  }
  double sum_sq = 0.0;
  for (float s : pcm) {
    sum_sq += static_cast<double>(s) * static_cast<double>(s);
  }
  return std::sqrt(sum_sq / static_cast<double>(pcm.size()));
}

// 启动导出并在进度达到 threshold_progress 时从外部线程触发 pause_and_checkpoint()。
Expected<ExportCheckpoint> run_until_progress_and_pause(
    YACutExporter& exporter, const std::optional<ExportCheckpoint>& resume_cp,
    double threshold_progress, std::vector<double>& observed_progress) {
  std::mutex mtx;
  std::condition_variable cv;
  bool reached = false;
  bool finished = false;

  auto cb = [&](const ExportSnapshot& snap) {
    std::lock_guard<std::mutex> lock(mtx);
    observed_progress.push_back(snap.progress);
    if (snap.progress >= threshold_progress && !reached) {
      reached = true;
      cv.notify_all();
    }
    if (snap.state == ExportState::completed || snap.state == ExportState::failed ||
        snap.state == ExportState::cancelled || snap.state == ExportState::paused) {
      finished = true;
      cv.notify_all();
    }
  };

  const Status started =
      resume_cp.has_value() ? exporter.start_from_checkpoint(*resume_cp, cb) : exporter.start(cb);
  if (!started.ok()) {
    return started.error();
  }

  {
    std::unique_lock<std::mutex> lock(mtx);
    cv.wait_for(lock, std::chrono::seconds(30), [&] { return reached || finished; });
  }
  auto cp = exporter.pause_and_checkpoint();
  // 清除捕获局部栈变量 mtx/cv 的回调，防止同一 exporter 门面后续无回调续导时悬空引用。
  exporter.set_progress_callback({});
  return cp;
}

}  // namespace

TEST(ExportResume, CheckpointJsonRoundTripAndValidation) {
  ExportCheckpoint cp;
  cp.schema_version = ExportCheckpoint::kCurrentSchemaVersion;
  cp.output_path = "/tmp/final_out.mp4";
  cp.staging_dir = "/tmp/.final_out.mp4.yacut_resume";
  cp.draft_fingerprint = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
  cp.config.container_format = "mp4";
  cp.config.fast_start = true;
  cp.config.video_enabled = true;
  cp.config.video_codec = yacut::hal::VideoCodec::h264;
  cp.config.video_profile = yacut::hal::VideoProfile::h264_high;
  cp.config.video_width = 1280;
  cp.config.video_height = 720;
  cp.config.video_fps = RationalFps::ntsc_29_97();
  cp.config.preserve_alpha = false;
  cp.config.audio_enabled = true;
  cp.config.has_audio_stream = true;
  cp.config.audio_codec = yacut::hal::AudioCodec::aac;
  cp.config.audio_sample_rate = 44100;
  cp.config.audio_channel_count = 2;
  cp.config.audio_channel_layout = ChannelLayout::stereo();
  cp.config.audio_bitrate_bps = 192000;
  cp.config.target_lufs = -14.0F;
  cp.config.true_peak_limit_dbtp = -1.0F;
  cp.config.audio_source_sample_rate = 48000;
  cp.config.audio_source_channels = 2;
  cp.next_video_frame_index = 42;
  cp.total_video_frames = 120;
  cp.next_audio_sample = 67200;
  cp.audio_pcm_frames = 67200;
  cp.measured_lufs = -18.25;
  cp.segment_paths = {"/tmp/.final_out.mp4.yacut_resume/seg_000.mp4",
                      "/tmp/.final_out.mp4.yacut_resume/seg_001.mp4"};
  cp.segment_frame_counts = {20, 22};
  cp.audio_pcm_path = "/tmp/.final_out.mp4.yacut_resume/audio.pcm";
  cp.export_in = std::chrono::milliseconds(100);
  cp.export_out = std::chrono::milliseconds(4100);

  ASSERT_TRUE(cp.valid());
  const std::string json_str = cp.to_json();
  ASSERT_FALSE(json_str.empty());

  auto parsed = ExportCheckpoint::from_json(json_str);
  ASSERT_TRUE(parsed.has_value());
  const ExportCheckpoint& out = parsed.value();
  EXPECT_EQ(out.schema_version, cp.schema_version);
  EXPECT_EQ(out.output_path, cp.output_path);
  EXPECT_EQ(out.staging_dir, cp.staging_dir);
  EXPECT_EQ(out.draft_fingerprint, cp.draft_fingerprint);
  EXPECT_EQ(out.config.container_format, cp.config.container_format);
  EXPECT_EQ(out.config.video_width, cp.config.video_width);
  EXPECT_EQ(out.config.video_height, cp.config.video_height);
  EXPECT_EQ(out.config.video_fps, cp.config.video_fps);
  EXPECT_EQ(out.config.audio_sample_rate, cp.config.audio_sample_rate);
  EXPECT_EQ(out.config.audio_channel_layout, cp.config.audio_channel_layout);
  ASSERT_TRUE(out.config.target_lufs.has_value());
  EXPECT_NEAR(*out.config.target_lufs, -14.0F, 1e-4);
  EXPECT_EQ(out.next_video_frame_index, std::uint64_t{42});
  EXPECT_EQ(out.total_video_frames, std::uint64_t{120});
  EXPECT_EQ(out.next_audio_sample, std::int64_t{67200});
  EXPECT_EQ(out.audio_pcm_frames, std::uint64_t{67200});
  ASSERT_TRUE(out.measured_lufs.has_value());
  EXPECT_NEAR(*out.measured_lufs, -18.25, 1e-6);
  ASSERT_EQ(out.segment_paths.size(), std::size_t{2});
  EXPECT_EQ(out.segment_paths[1], cp.segment_paths[1]);
  EXPECT_EQ(out.segment_frame_counts[0], std::uint64_t{20});
  EXPECT_EQ(out.segment_frame_counts[1], std::uint64_t{22});
  EXPECT_EQ(out.audio_pcm_path, cp.audio_pcm_path);
  EXPECT_EQ(out.export_in.count(), cp.export_in.count());
  EXPECT_EQ(out.export_out.count(), cp.export_out.count());

  // 静音 -inf LUFS 序列化往返保持 has_value() == true 且不产生非法 JSON。
  cp.measured_lufs = yacut::core::kSilenceLufs;
  auto silent_parsed = ExportCheckpoint::from_json(cp.to_json());
  ASSERT_TRUE(silent_parsed.has_value());
  const std::optional<double> silent_lufs = silent_parsed.value().measured_lufs;
  ASSERT_TRUE(silent_lufs.has_value());
  if (silent_lufs.has_value()) {
    EXPECT_FALSE(std::isfinite(*silent_lufs));
  }

  // 非法 JSON / 错误 schema_version 必须被拒绝。
  EXPECT_EQ(ExportCheckpoint::from_json("").error(), ErrorCode::invalid_argument);
  EXPECT_EQ(ExportCheckpoint::from_json("{not json").error(), ErrorCode::invalid_argument);
  EXPECT_EQ(ExportCheckpoint::from_json(R"({"schema_version":999})").error(),
            ErrorCode::invalid_argument);
}

TEST(ExportResume, TwoPausesAt30And70PercentMatchUninterruptedOutput) {
  const std::filesystem::path media_dir = test_media_720p_dir();
  const std::filesystem::path video_src = media_dir / "BigBuckBunny-720p-av.mp4";
  const std::filesystem::path audio_src = media_dir / "bgm-11s.m4a";
  ASSERT_TRUE(std::filesystem::exists(video_src));
  ASSERT_TRUE(std::filesystem::exists(audio_src));

  TempDirGuard tmp("yacut_export_resume_two_pauses");
  const std::filesystem::path oneshot_mp4 = tmp.dir / ("oneshot" + test_video_container_ext());
  const std::filesystem::path resumed_mp4 = tmp.dir / ("resumed" + test_video_container_ext());

  // 3.0s @ 30fps = 90 帧，确保软编运行足够稳定以便在 ~30% 与 ~70% 精确暂停两次。
  const std::string draft_json =
      make_av_draft(video_src.filename().string(), audio_src.filename().string(), 320, 180, 3000);
  auto opener = std::make_shared<FileExistsOpener>();

  auto make_config = [](const std::filesystem::path& out_path) {
    ExportConfig cfg{};
    cfg.output_path = out_path.string();
    // 固定走软件编码器确保单段对照与多段续导采用完全一致的编码器参数，便于严格 PSNR 对齐。
    configure_test_soft_video(cfg, RationalFps{30, 1});
    cfg.container.fast_start = true;
    cfg.video.closed_gop = true;
    cfg.audio.enabled = true;
    cfg.audio.codec = AudioExportCodec::aac_lc;
    cfg.audio.sample_rate = 48000;
    cfg.audio.channel_count = 2;
    cfg.audio.bitrate_bps = 192000;
    return cfg;
  };

  // 1. 一次性无中断导出基线（同时验证零额外暂存目录创建，即快路径无 Remux/拷贝开销）。
  {
    auto created = YACutEditor::create(EditorConfig{media_dir.string(), opener});
    ASSERT_TRUE(created.has_value());
    YACutEditor& editor = *created.value();
    ASSERT_TRUE(editor.load(draft_json).ok());
    ASSERT_TRUE(editor.attach_exporter(make_config(oneshot_mp4)).ok());
    ASSERT_TRUE(editor.exporter().start().ok());
    ASSERT_TRUE(editor.exporter().wait().ok());
    EXPECT_EQ(editor.exporter().snapshot().state, ExportState::completed);
    EXPECT_EQ(editor.exporter().snapshot().committed_frames, std::uint64_t{90});
    EXPECT_EQ(editor.exporter().snapshot().progress, 1.0);
    ASSERT_TRUE(editor.release_resources().ok());

    const std::filesystem::path fast_staging =
        tmp.dir / (std::string(".") + oneshot_mp4.filename().string() + ".yacut_resume");
    EXPECT_FALSE(std::filesystem::exists(fast_staging));
  }

  // 2. 分段断点续导：30% 首次暂停 -> JSON 序列化/反序列化 -> 冷重启新 Editor 续导 -> 70% 二次暂停 ->
  //    JSON 序列化/反序列化 -> 续导至 100% 完成。
  ExportCheckpoint cp1_restored;
  {
    auto created = YACutEditor::create(EditorConfig{media_dir.string(), opener});
    ASSERT_TRUE(created.has_value());
    YACutEditor& editor = *created.value();
    ASSERT_TRUE(editor.load(draft_json).ok());
    ASSERT_TRUE(editor.attach_exporter(make_config(resumed_mp4)).ok());

    std::vector<double> prog1;
    auto cp1 = run_until_progress_and_pause(editor.exporter(), std::nullopt, 0.25, prog1);
    ASSERT_TRUE(cp1.has_value());
    EXPECT_EQ(editor.exporter().snapshot().state, ExportState::paused);
    EXPECT_TRUE(cp1.value().next_video_frame_index > 0U);
    EXPECT_TRUE(cp1.value().next_video_frame_index < 90U);
    ASSERT_EQ(cp1.value().segment_paths.size(), std::size_t{1});
    EXPECT_TRUE(std::filesystem::exists(cp1.value().segment_paths[0]));

    const std::string json1 = cp1.value().to_json();
    auto dec1 = ExportCheckpoint::from_json(json1);
    ASSERT_TRUE(dec1.has_value());
    cp1_restored = std::move(dec1.value());
    ASSERT_TRUE(editor.release_resources().ok());
  }

  ExportCheckpoint cp2_restored;
  {
    // 模拟退后台杀进程后重建全新 YACutEditor 冷恢复。
    auto created = YACutEditor::create(EditorConfig{media_dir.string(), opener});
    ASSERT_TRUE(created.has_value());
    YACutEditor& editor = *created.value();
    ASSERT_TRUE(editor.load(draft_json).ok());
    ASSERT_TRUE(editor.attach_exporter(make_config(resumed_mp4)).ok());

    std::vector<double> prog2;
    auto cp2 = run_until_progress_and_pause(editor.exporter(), cp1_restored, 0.65, prog2);
    ASSERT_TRUE(cp2.has_value());
    EXPECT_EQ(editor.exporter().snapshot().state, ExportState::paused);
    EXPECT_TRUE(cp2.value().next_video_frame_index > cp1_restored.next_video_frame_index);
    EXPECT_TRUE(cp2.value().next_video_frame_index < 90U);
    ASSERT_EQ(cp2.value().segment_paths.size(), std::size_t{2});
    EXPECT_TRUE(cp2.value().next_audio_sample > 0);
    EXPECT_TRUE(cp2.value().audio_pcm_frames > 0U);
    EXPECT_TRUE(std::filesystem::exists(cp2.value().audio_pcm_path));
    // 验证续导进度保持整体 [0..1] 连续推进，不回退到 0。
    ASSERT_FALSE(prog2.empty());
    EXPECT_TRUE(prog2.front() >= 0.20);

    const std::string json2 = cp2.value().to_json();
    auto dec2 = ExportCheckpoint::from_json(json2);
    ASSERT_TRUE(dec2.has_value());
    cp2_restored = std::move(dec2.value());
    ASSERT_TRUE(editor.release_resources().ok());
  }

  // 模拟续导中途崩溃/Jetsam：
  // 1) 若 audio.pcm 遭截断（< expected_bytes），必须拒绝；
  // 2) 若 audio.pcm 尾部残留上次崩溃未提交的孤儿字节（> expected_bytes），续导应自动截断回断点位置并无损完成。
  {
    const std::filesystem::path pcm_path(cp2_restored.audio_pcm_path);
    const std::uint64_t expected_pcm_bytes = std::filesystem::file_size(pcm_path);
    ASSERT_TRUE(expected_pcm_bytes >= 64U);

    // 备份原 PCM，临时截断验证拒绝后再恢复并追加尾部孤儿垃圾字节。
    std::vector<char> orig_pcm(expected_pcm_bytes);
    {
      std::ifstream in(pcm_path, std::ios::binary);
      in.read(orig_pcm.data(), static_cast<std::streamsize>(orig_pcm.size()));
      ASSERT_EQ(static_cast<std::uint64_t>(in.gcount()), expected_pcm_bytes);
    }

    std::error_code ec;
    std::filesystem::resize_file(pcm_path, expected_pcm_bytes - 16U, ec);
    ASSERT_FALSE(ec);
    {
      auto created = YACutEditor::create(EditorConfig{media_dir.string(), opener});
      ASSERT_TRUE(created.has_value());
      ASSERT_TRUE(created.value()->load(draft_json).ok());
      ASSERT_TRUE(created.value()->attach_exporter(make_config(resumed_mp4)).ok());
      EXPECT_EQ(created.value()->exporter().start_from_checkpoint(cp2_restored).error(),
                ErrorCode::container_read_failed);
      ASSERT_TRUE(created.value()->release_resources().ok());
    }

    // 恢复完整 PCM 并在尾部写入 4096 字节崩溃孤儿垃圾数据，验证幂等恢复。
    {
      std::ofstream out(pcm_path, std::ios::binary | std::ios::trunc);
      out.write(orig_pcm.data(), static_cast<std::streamsize>(orig_pcm.size()));
      std::vector<char> junk(4096U, static_cast<char>(0x7F));
      out.write(junk.data(), static_cast<std::streamsize>(junk.size()));
      ASSERT_TRUE(out.good());
    }
    EXPECT_EQ(std::filesystem::file_size(pcm_path), expected_pcm_bytes + 4096U);
  }

  {
    auto created = YACutEditor::create(EditorConfig{media_dir.string(), opener});
    ASSERT_TRUE(created.has_value());
    YACutEditor& editor = *created.value();
    ASSERT_TRUE(editor.load(draft_json).ok());
    ASSERT_TRUE(editor.attach_exporter(make_config(resumed_mp4)).ok());

    std::mutex mtx;
    std::vector<double> prog3;
    ASSERT_TRUE(editor.exporter()
                    .start_from_checkpoint(cp2_restored,
                                           [&](const ExportSnapshot& snap) {
                                             std::lock_guard<std::mutex> lock(mtx);
                                             prog3.push_back(snap.progress);
                                           })
                    .ok());
    ASSERT_TRUE(editor.exporter().wait().ok());
    EXPECT_EQ(editor.exporter().snapshot().state, ExportState::completed);
    EXPECT_EQ(editor.exporter().snapshot().committed_frames, std::uint64_t{90});
    EXPECT_EQ(editor.exporter().snapshot().progress, 1.0);
    ASSERT_FALSE(prog3.empty());
    EXPECT_TRUE(prog3.front() >= 0.55);
    EXPECT_EQ(prog3.back(), 1.0);
    ASSERT_TRUE(editor.release_resources().ok());
  }

  // 3. 验证 staging_dir 已在合并完成后自动清理。
  EXPECT_FALSE(std::filesystem::exists(cp2_restored.staging_dir));

  // 4. 容器结构与严格单调 PTS/DTS + fast_start 对比验证。
  EXPECT_TRUE(check_mp4_moov_before_mdat(resumed_mp4));
  const Mp4TimingInfo ref_timing = inspect_mp4_timing(oneshot_mp4);
  const Mp4TimingInfo res_timing = inspect_mp4_timing(resumed_mp4);
  ASSERT_TRUE(ref_timing.opened);
  ASSERT_TRUE(res_timing.opened);
  EXPECT_EQ(res_timing.video_tb_num, ref_timing.video_tb_num);
  EXPECT_EQ(res_timing.video_tb_den, ref_timing.video_tb_den);
  EXPECT_EQ(res_timing.video_avg_fps_num, ref_timing.video_avg_fps_num);
  EXPECT_EQ(res_timing.video_avg_fps_den, ref_timing.video_avg_fps_den);
  ASSERT_EQ(res_timing.video_pts.size(), std::size_t{90});
  EXPECT_EQ(res_timing.video_stream_duration, ref_timing.video_stream_duration);
  for (std::size_t i = 1; i < res_timing.video_dts.size(); ++i) {
    EXPECT_EQ(res_timing.video_dts[i] - res_timing.video_dts[i - 1], std::int64_t{1000});
  }
  std::vector<std::int64_t> sorted_pts = res_timing.video_pts;
  std::sort(sorted_pts.begin(), sorted_pts.end());
  for (std::size_t i = 0; i < sorted_pts.size(); ++i) {
    EXPECT_EQ(sorted_pts[i], static_cast<std::int64_t>(i) * 1000);
  }
  ASSERT_TRUE(res_timing.has_audio);
  EXPECT_EQ(res_timing.audio_tb_den, 48000);
  EXPECT_EQ(res_timing.audio_dts.size(), ref_timing.audio_dts.size());
  for (std::size_t i = 1; i < res_timing.audio_dts.size(); ++i) {
    EXPECT_EQ(res_timing.audio_dts[i] - res_timing.audio_dts[i - 1], std::int64_t{1024});
  }

  // 5. 逐帧像素 PSNR 对比（含 30% / 70% 分段拼接点）。
  const DecodedVideoY ref_y = decode_all_y_planes(oneshot_mp4);
  const DecodedVideoY res_y = decode_all_y_planes(resumed_mp4);
  ASSERT_EQ(ref_y.y_planes.size(), std::size_t{90});
  ASSERT_EQ(res_y.y_planes.size(), std::size_t{90});
  EXPECT_EQ(res_y.width, ref_y.width);
  EXPECT_EQ(res_y.height, ref_y.height);
  double min_psnr = 99.0;
  for (std::size_t i = 0; i < ref_y.y_planes.size(); ++i) {
    min_psnr = std::min(min_psnr, compute_psnr(ref_y.y_planes[i], res_y.y_planes[i]));
  }
  EXPECT_TRUE(min_psnr >= 30.0);

  // 6. 音频连续性与无 NaN/静音缝对比验证。
  const DecodedAudioPcm ref_pcm = decode_all_audio(oneshot_mp4);
  const DecodedAudioPcm res_pcm = decode_all_audio(resumed_mp4);
  ASSERT_FALSE(ref_pcm.interleaved.empty());
  ASSERT_FALSE(res_pcm.interleaved.empty());
  EXPECT_EQ(res_pcm.sample_rate, ref_pcm.sample_rate);
  EXPECT_EQ(res_pcm.channels, ref_pcm.channels);
  const std::size_t len_diff = (res_pcm.interleaved.size() > ref_pcm.interleaved.size())
                                   ? (res_pcm.interleaved.size() - ref_pcm.interleaved.size())
                                   : (ref_pcm.interleaved.size() - res_pcm.interleaved.size());
  EXPECT_TRUE(len_diff <= std::size_t{2048} * ref_pcm.channels);
  for (float sample : res_pcm.interleaved) {
    EXPECT_TRUE(std::isfinite(sample));
  }
  const double ref_rms = compute_rms(ref_pcm.interleaved);
  const double res_rms = compute_rms(res_pcm.interleaved);
  EXPECT_TRUE(ref_rms > 0.01);
  EXPECT_NEAR(res_rms, ref_rms, ref_rms * 0.05);

  // 分窗（100ms）校验全片能量连续性，确认 30% / 70% 分段边界无 AAC priming 静音缝或突变。
  const std::size_t win_samples =
      static_cast<std::size_t>(ref_pcm.sample_rate / 10U) * ref_pcm.channels;
  const std::size_t common_len = std::min(ref_pcm.interleaved.size(), res_pcm.interleaved.size());
  ASSERT_TRUE(common_len >= win_samples * 10U);
  for (std::size_t pos = 0; pos + win_samples <= common_len; pos += win_samples) {
    double r_sq = 0.0;
    double s_sq = 0.0;
    for (std::size_t i = 0; i < win_samples; ++i) {
      const double a = ref_pcm.interleaved[pos + i];
      const double b = res_pcm.interleaved[pos + i];
      r_sq += a * a;
      s_sq += b * b;
    }
    const double win_ref = std::sqrt(r_sq / static_cast<double>(win_samples));
    const double win_res = std::sqrt(s_sq / static_cast<double>(win_samples));
    if (win_ref > 0.01) {
      EXPECT_NEAR(win_res, win_ref, win_ref * 0.15 + 0.005);
    }
  }
}

TEST(ExportResume, TwoPassLufsCachesMeasuredLufsAcrossPause) {
  const std::filesystem::path media_dir = test_media_720p_dir();
  const std::filesystem::path video_src = media_dir / "BigBuckBunny-720p-av.mp4";
  const std::filesystem::path audio_src = media_dir / "bgm-11s.m4a";
  ASSERT_TRUE(std::filesystem::exists(video_src));
  ASSERT_TRUE(std::filesystem::exists(audio_src));

  TempDirGuard tmp("yacut_export_resume_lufs");
  const std::filesystem::path oneshot_mp4 = tmp.dir / ("oneshot_lufs" + test_video_container_ext());
  const std::filesystem::path resumed_mp4 = tmp.dir / ("resumed_lufs" + test_video_container_ext());
  const std::string draft_json =
      make_av_draft(video_src.filename().string(), audio_src.filename().string(), 320, 180, 2000);
  auto opener = std::make_shared<FileExistsOpener>();

  auto make_cfg = [](const std::filesystem::path& out_path) {
    ExportConfig cfg{};
    cfg.output_path = out_path.string();
    configure_test_soft_video(cfg, RationalFps{30, 1});
    cfg.audio.enabled = true;
    cfg.audio.codec = AudioExportCodec::aac_lc;
    cfg.audio.sample_rate = 48000;
    cfg.audio.channel_count = 2;
    cfg.audio.target_lufs = -16.0F;
    cfg.audio.true_peak_limit_dbtp = -1.0F;
    return cfg;
  };

  // 基线一次性 2-Pass LUFS 导出。
  {
    auto created = YACutEditor::create(EditorConfig{media_dir.string(), opener});
    ASSERT_TRUE(created.has_value());
    ASSERT_TRUE(created.value()->load(draft_json).ok());
    ASSERT_TRUE(created.value()->attach_exporter(make_cfg(oneshot_mp4)).ok());
    ASSERT_TRUE(created.value()->exporter().start().ok());
    ASSERT_TRUE(created.value()->exporter().wait().ok());
    EXPECT_EQ(created.value()->exporter().snapshot().state, ExportState::completed);
    ASSERT_TRUE(created.value()->release_resources().ok());
  }

  // 暂停于 ~35%，校验 Pass 1 响度已缓存于 checkpoint.measured_lufs 并通过 JSON 往返后跳过 Pass 1。
  ExportCheckpoint cp_restored;
  {
    auto created = YACutEditor::create(EditorConfig{media_dir.string(), opener});
    ASSERT_TRUE(created.has_value());
    ASSERT_TRUE(created.value()->load(draft_json).ok());
    ASSERT_TRUE(created.value()->attach_exporter(make_cfg(resumed_mp4)).ok());

    std::vector<double> prog;
    auto cp = run_until_progress_and_pause(created.value()->exporter(), std::nullopt, 0.35, prog);
    ASSERT_TRUE(cp.has_value());
    const std::optional<double> cp_lufs = cp.value().measured_lufs;
    ASSERT_TRUE(cp_lufs.has_value());
    if (cp_lufs.has_value()) {
      EXPECT_TRUE(std::isfinite(*cp_lufs));
    }
    auto parsed = ExportCheckpoint::from_json(cp.value().to_json());
    ASSERT_TRUE(parsed.has_value());
    const std::optional<double> parsed_lufs = parsed.value().measured_lufs;
    ASSERT_TRUE(parsed_lufs.has_value());
    if (parsed_lufs.has_value() && cp_lufs.has_value()) {
      EXPECT_NEAR(*parsed_lufs, *cp_lufs, 1e-6);
    }
    cp_restored = std::move(parsed.value());
    ASSERT_TRUE(created.value()->release_resources().ok());
  }

  {
    auto created = YACutEditor::create(EditorConfig{media_dir.string(), opener});
    ASSERT_TRUE(created.has_value());
    ASSERT_TRUE(created.value()->load(draft_json).ok());
    ASSERT_TRUE(created.value()->attach_exporter(make_cfg(resumed_mp4)).ok());
    ASSERT_TRUE(created.value()->exporter().start_from_checkpoint(cp_restored).ok());
    ASSERT_TRUE(created.value()->exporter().wait().ok());
    EXPECT_EQ(created.value()->exporter().snapshot().state, ExportState::completed);
    ASSERT_TRUE(created.value()->release_resources().ok());
  }

  const DecodedAudioPcm ref_pcm = decode_all_audio(oneshot_mp4);
  const DecodedAudioPcm res_pcm = decode_all_audio(resumed_mp4);
  ASSERT_FALSE(ref_pcm.interleaved.empty());
  ASSERT_FALSE(res_pcm.interleaved.empty());

  LoudnessMeter ref_meter(ref_pcm.sample_rate, ref_pcm.channels);
  ref_meter.process_interleaved(ref_pcm.interleaved, ref_pcm.interleaved.size() / ref_pcm.channels);
  LoudnessMeter res_meter(res_pcm.sample_rate, res_pcm.channels);
  res_meter.process_interleaved(res_pcm.interleaved, res_pcm.interleaved.size() / res_pcm.channels);

  EXPECT_NEAR(res_meter.integrated_lufs(), ref_meter.integrated_lufs(), 0.5);
  EXPECT_NEAR(res_meter.integrated_lufs(), -16.0, 1.5);
}

TEST(ExportResume, RejectsFingerprintMismatchMissingSegmentAndDiscardCleansStaging) {
  const std::filesystem::path media_dir = test_media_720p_dir();
  const std::filesystem::path video_src = media_dir / "BigBuckBunny-720p-av.mp4";
  const std::filesystem::path audio_src = media_dir / "bgm-11s.m4a";
  ASSERT_TRUE(std::filesystem::exists(video_src));
  ASSERT_TRUE(std::filesystem::exists(audio_src));

  TempDirGuard tmp("yacut_export_resume_validate");
  const std::filesystem::path out_mp4 = tmp.dir / ("target" + test_video_container_ext());
  {
    std::ofstream existing(out_mp4, std::ios::binary | std::ios::trunc);
    existing << "PREEXISTING_SENTINEL";
  }

  const std::string draft_a =
      make_av_draft(video_src.filename().string(), audio_src.filename().string(), 320, 180, 2000);
  const std::string draft_b =
      make_av_draft(video_src.filename().string(), audio_src.filename().string(), 320, 180, 2200);
  auto opener = std::make_shared<FileExistsOpener>();

  ExportConfig cfg{};
  cfg.output_path = out_mp4.string();
  configure_test_soft_video(cfg, RationalFps{30, 1});

  auto created = YACutEditor::create(EditorConfig{media_dir.string(), opener});
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(draft_a).ok());
  ASSERT_TRUE(editor.attach_exporter(cfg).ok());

  std::vector<double> prog;
  auto cp_res = run_until_progress_and_pause(editor.exporter(), std::nullopt, 0.25, prog);
  ASSERT_TRUE(cp_res.has_value());
  const ExportCheckpoint& cp = cp_res.value();
  ASSERT_TRUE(std::filesystem::exists(cp.staging_dir));
  ASSERT_FALSE(cp.segment_paths.empty());

  // 1) 篡改指纹必须拒绝。
  ExportCheckpoint bad_fp = cp;
  bad_fp.draft_fingerprint[0] = (bad_fp.draft_fingerprint[0] == 'a') ? 'b' : 'a';
  EXPECT_EQ(editor.exporter().start_from_checkpoint(bad_fp).error(), ErrorCode::invalid_argument);

  // 2) 分段文件缺失必须拒绝。
  ExportCheckpoint missing_seg = cp;
  missing_seg.segment_paths[0] = (tmp.dir / "does_not_exist.mp4").string();
  EXPECT_EQ(editor.exporter().start_from_checkpoint(missing_seg).error(),
            ErrorCode::container_open_failed);

  // 3) 草稿内容变化后，原断点指纹不匹配必须拒绝。
  ASSERT_TRUE(editor.detach_target().ok());
  ASSERT_TRUE(editor.load(draft_b).ok());
  ASSERT_TRUE(editor.attach_exporter(cfg).ok());
  EXPECT_EQ(editor.exporter().start_from_checkpoint(cp).error(), ErrorCode::invalid_argument);

  // 4) discard_checkpoint 彻底清理 staging_dir 与分段文件，同时绝不触碰已有 target.mp4。
  YACutExporter::discard_checkpoint(cp);
  EXPECT_FALSE(std::filesystem::exists(cp.staging_dir));
  EXPECT_FALSE(std::filesystem::exists(cp.segment_paths[0]));
  {
    std::ifstream check(out_mp4, std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(check)), std::istreambuf_iterator<char>());
    EXPECT_EQ(content, std::string("PREEXISTING_SENTINEL"));
  }
  ASSERT_TRUE(editor.release_resources().ok());
}

TEST(ExportResume, NtscRationalTimebaseAndPureAudioWavResume) {
  const std::filesystem::path media_dir = test_media_720p_dir();
  const std::filesystem::path video_src = media_dir / "BigBuckBunny-720p-av.mp4";
  const std::filesystem::path audio_src = media_dir / "bgm-11s.m4a";
  ASSERT_TRUE(std::filesystem::exists(video_src));
  ASSERT_TRUE(std::filesystem::exists(audio_src));

  TempDirGuard tmp("yacut_export_resume_ntsc_wav");
  auto opener = std::make_shared<FileExistsOpener>();

  // 1) NTSC 23.976fps 子区间 [200ms, 2200ms] 暂停续导 -> 精确 1/24000 时间基与 1001 刻度步长。
  {
    const std::filesystem::path ntsc_mp4 = tmp.dir / ("ntsc_resumed" + test_video_container_ext());
    const std::string draft_json = make_av_draft(video_src.filename().string(),
                                                 audio_src.filename().string(), 320, 180, 2600);
    ExportConfig cfg{};
    cfg.output_path = ntsc_mp4.string();
    configure_test_soft_video(cfg, RationalFps::ntsc_23_976());
    cfg.audio.enabled = true;
    cfg.audio.sample_rate = 44100;
    cfg.export_in = std::chrono::milliseconds(200);
    cfg.export_out = std::chrono::milliseconds(2200);

    auto created = YACutEditor::create(EditorConfig{media_dir.string(), opener});
    ASSERT_TRUE(created.has_value());
    YACutEditor& editor = *created.value();
    ASSERT_TRUE(editor.load(draft_json).ok());
    ASSERT_TRUE(editor.attach_exporter(cfg).ok());

    std::vector<double> prog;
    auto cp = run_until_progress_and_pause(editor.exporter(), std::nullopt, 0.35, prog);
    ASSERT_TRUE(cp.has_value());
    ASSERT_TRUE(editor.exporter().start_from_checkpoint(cp.value()).ok());
    ASSERT_TRUE(editor.exporter().wait().ok());
    EXPECT_EQ(editor.exporter().snapshot().state, ExportState::completed);

    const Mp4TimingInfo timing = inspect_mp4_timing(ntsc_mp4);
    ASSERT_TRUE(timing.opened);
    EXPECT_EQ(timing.video_tb_num, 1);
    EXPECT_EQ(timing.video_tb_den, 24000);
    EXPECT_EQ(timing.video_avg_fps_num, 24000);
    EXPECT_EQ(timing.video_avg_fps_den, 1001);
    ASSERT_EQ(timing.video_pts.size(),
              static_cast<std::size_t>(editor.exporter().snapshot().committed_frames));
    for (std::size_t i = 1; i < timing.video_dts.size(); ++i) {
      EXPECT_EQ(timing.video_dts[i] - timing.video_dts[i - 1], std::int64_t{1001});
    }
    ASSERT_TRUE(timing.has_audio);
    EXPECT_EQ(timing.audio_tb_den, 44100);
    ASSERT_TRUE(editor.release_resources().ok());
  }

  // 2) 纯音频 WAV 断点续导与无中断 WAV 对比。
  {
    const std::filesystem::path ref_wav = tmp.dir / "ref.wav";
    const std::filesystem::path res_wav = tmp.dir / "resumed.wav";
    const std::string draft_json = make_audio_only_draft(audio_src.filename().string(), 2000);

    auto make_wav_cfg = [](const std::filesystem::path& out_path) {
      ExportConfig cfg{};
      cfg.output_path = out_path.string();
      cfg.container.format = "wav";
      cfg.video.enabled = false;
      cfg.audio.enabled = true;
      cfg.audio.codec = AudioExportCodec::pcm_s16le;
      cfg.audio.sample_rate = 48000;
      cfg.audio.channel_count = 2;
      return cfg;
    };

    auto created = YACutEditor::create(EditorConfig{media_dir.string(), opener});
    ASSERT_TRUE(created.has_value());
    YACutEditor& editor = *created.value();
    ASSERT_TRUE(editor.load(draft_json).ok());
    ASSERT_TRUE(editor.attach_exporter(make_wav_cfg(ref_wav)).ok());
    ASSERT_TRUE(editor.exporter().start().ok());
    ASSERT_TRUE(editor.exporter().wait().ok());
    EXPECT_EQ(editor.exporter().snapshot().state, ExportState::completed);
    ASSERT_TRUE(editor.detach_target().ok());

    ASSERT_TRUE(editor.attach_exporter(make_wav_cfg(res_wav)).ok());
    std::vector<double> prog;
    auto cp = run_until_progress_and_pause(editor.exporter(), std::nullopt, 0.20, prog);
    // 若纯音频极快在暂停前已完成则跳过续导分支，否则走完整续导验证。
    if (cp.has_value()) {
      ASSERT_TRUE(editor.exporter().start_from_checkpoint(cp.value()).ok());
      ASSERT_TRUE(editor.exporter().wait().ok());
    }
    EXPECT_EQ(editor.exporter().snapshot().state, ExportState::completed);
    EXPECT_EQ(std::filesystem::file_size(res_wav), std::filesystem::file_size(ref_wav));
    ASSERT_TRUE(editor.release_resources().ok());
  }
}

TEST(ExportResume, EquivalentJsonFormattingProducesIdenticalFingerprintAndResumes) {
  const std::filesystem::path media_dir = test_media_720p_dir();
  const std::filesystem::path video_src = media_dir / "BigBuckBunny-720p-av.mp4";
  const std::filesystem::path audio_src = media_dir / "bgm-11s.m4a";
  ASSERT_TRUE(std::filesystem::exists(video_src));
  ASSERT_TRUE(std::filesystem::exists(audio_src));

  TempDirGuard tmp("yacut_export_resume_canonical_json");
  const std::filesystem::path out_mp4 = tmp.dir / ("canonical" + test_video_container_ext());
  auto opener = std::make_shared<FileExistsOpener>();

  const std::string vname = video_src.filename().string();
  const std::string aname = audio_src.filename().string();
  const std::string draft_compact = make_av_draft(vname, aname, 320, 180, 2000);
  // 语义完全等价，但顶层与嵌套键顺序打乱且包含多行缩进与多余空白。
  const std::string draft_reordered_pretty =
      "{\n"
      "  \"tracks\": [\n"
      "    {\n"
      "      \"clips\": [\n"
      "        {\n"
      "          \"source\": { \"out\": 2000, \"in\": 0 },\n"
      "          \"timeline\": { \"end\": 2000, \"start\": 0 },\n"
      "          \"has_audio\": false,\n"
      "          \"layer\": 0,\n"
      "          \"asset\": \"v1\",\n"
      "          \"type\": \"video\",\n"
      "          \"id\": \"cv1\"\n"
      "        }\n"
      "      ],\n"
      "      \"kind\": \"video\",\n"
      "      \"id\": \"tv1\"\n"
      "    },\n"
      "    {\n"
      "      \"clips\": [\n"
      "        {\n"
      "          \"source\": { \"out\": 2000, \"in\": 0 },\n"
      "          \"timeline\": { \"end\": 2000, \"start\": 0 },\n"
      "          \"asset\": \"a1\",\n"
      "          \"type\": \"audio\",\n"
      "          \"id\": \"ca1\"\n"
      "        }\n"
      "      ],\n"
      "      \"kind\": \"audio\",\n"
      "      \"id\": \"ta1\"\n"
      "    }\n"
      "  ],\n"
      "  \"assets\": {\n"
      "    \"a1\": \"" +
      aname +
      "\",\n"
      "    \"v1\": \"" +
      vname +
      "\"\n"
      "  },\n"
      "  \"canvas\": { \"height\": 180, \"width\": 320 },\n"
      "  \"version\": 2\n"
      "}\n";

  ExportConfig cfg{};
  cfg.output_path = out_mp4.string();
  configure_test_soft_video(cfg, RationalFps{30, 1});
  cfg.audio.enabled = true;

  ExportCheckpoint cp_compact;
  {
    auto created = YACutEditor::create(EditorConfig{media_dir.string(), opener});
    ASSERT_TRUE(created.has_value());
    YACutEditor& editor = *created.value();
    ASSERT_TRUE(editor.load(draft_compact).ok());
    ASSERT_TRUE(editor.attach_exporter(cfg).ok());

    std::vector<double> prog;
    auto cp = run_until_progress_and_pause(editor.exporter(), std::nullopt, 0.25, prog);
    ASSERT_TRUE(cp.has_value());
    cp_compact = std::move(cp.value());
    ASSERT_TRUE(editor.release_resources().ok());
  }

  // 使用键序打乱且带缩进的等价 JSON 加载新 Editor，续导应严格命中同一指纹并完整收尾。
  {
    auto created = YACutEditor::create(EditorConfig{media_dir.string(), opener});
    ASSERT_TRUE(created.has_value());
    YACutEditor& editor = *created.value();
    ASSERT_TRUE(editor.load(draft_reordered_pretty).ok());
    ASSERT_TRUE(editor.attach_exporter(cfg).ok());

    std::vector<double> prog2;
    auto cp2 = run_until_progress_and_pause(editor.exporter(), cp_compact, 0.65, prog2);
    ASSERT_TRUE(cp2.has_value());
    EXPECT_EQ(cp2.value().draft_fingerprint, cp_compact.draft_fingerprint);

    ASSERT_TRUE(editor.exporter().start_from_checkpoint(cp2.value()).ok());
    ASSERT_TRUE(editor.exporter().wait().ok());
    EXPECT_EQ(editor.exporter().snapshot().state, ExportState::completed);
    EXPECT_EQ(editor.exporter().snapshot().committed_frames, std::uint64_t{60});
    ASSERT_TRUE(editor.release_resources().ok());
  }
}

TEST(ExportResume, RejectsRichTextStyleOnlyMutations) {
  const std::filesystem::path media_dir = test_media_720p_dir();
  const std::filesystem::path video_src = media_dir / "BigBuckBunny-720p-av.mp4";
  ASSERT_TRUE(std::filesystem::exists(video_src));

  TempDirGuard tmp("yacut_export_resume_richtext");
  const std::filesystem::path out_mp4 = tmp.dir / ("richtext" + test_video_container_ext());
  auto opener = std::make_shared<FileExistsOpener>();

  auto make_rich_text_draft = [&](double font_size, double stroke_width,
                                  const std::string& span_color, int anim_duration_ms) {
    return R"json({"version":2,"canvas":{"width":320,"height":180},"assets":{"v1":")json" +
           video_src.filename().string() +
           R"json("},"tracks":[{"id":"tv1","kind":"video","clips":[{"id":"cv1","type":"video","asset":"v1","layer":0,"has_audio":false,"timeline":{"start":0,"end":2000},"source":{"in":0,"out":2000}}]},{"id":"tt1","kind":"video","clips":[{"id":"ct1","type":"text","text":"Hello World","layer":1,"timeline":{"start":0,"end":2000}}]}],"params":{"clips":{"ct1":{"text_style":{"font_size":)json" +
           std::to_string(font_size) + R"json(,"stroke_width":)json" +
           std::to_string(stroke_width) +
           R"json(,"spans":[{"start":0,"end":5,"color":")json" + span_color +
           R"json("}],"animators":[{"preset":"fade_up","unit":"word","phase":"in","duration_ms":)json" +
           std::to_string(anim_duration_ms) + R"json(}]}}}}})json";
  };

  const std::string base_draft = make_rich_text_draft(48.0, 2.0, "#FF0000FF", 300);

  ExportConfig cfg{};
  cfg.output_path = out_mp4.string();
  configure_test_soft_video(cfg, RationalFps{30, 1});
  cfg.audio.enabled = false;

  auto created = YACutEditor::create(EditorConfig{media_dir.string(), opener});
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(base_draft).ok());
  ASSERT_TRUE(editor.attach_exporter(cfg).ok());

  std::vector<double> prog;
  auto cp_res = run_until_progress_and_pause(editor.exporter(), std::nullopt, 0.25, prog);
  ASSERT_TRUE(cp_res.has_value());
  const ExportCheckpoint cp = std::move(cp_res.value());

  // 文本字符串保持 "Hello World" 不变，仅修改富文本样式细节均必须拒绝续导。
  const std::vector<std::string> mutated_drafts = {
      make_rich_text_draft(64.0, 2.0, "#FF0000FF", 300),   // 仅改 font_size
      make_rich_text_draft(48.0, 6.0, "#FF0000FF", 300),   // 仅改 stroke_width
      make_rich_text_draft(48.0, 2.0, "#00FF00FF", 300),   // 仅改 spans 局部颜色
      make_rich_text_draft(48.0, 2.0, "#FF0000FF", 600),   // 仅改 animators 时长
  };
  for (const std::string& mutated : mutated_drafts) {
    ASSERT_TRUE(editor.load(mutated).ok());
    EXPECT_EQ(editor.exporter().start_from_checkpoint(cp).error(), ErrorCode::invalid_argument);
  }

  // 恢复原始样式后必须可正常续导完成。
  ASSERT_TRUE(editor.load(base_draft).ok());
  ASSERT_TRUE(editor.exporter().start_from_checkpoint(cp).ok());
  ASSERT_TRUE(editor.exporter().wait().ok());
  EXPECT_EQ(editor.exporter().snapshot().state, ExportState::completed);
  ASSERT_TRUE(editor.release_resources().ok());
}

TEST(ExportResume, RejectsInPlaceModifiedReferencedAssetFile) {
  const std::filesystem::path media_dir = test_media_720p_dir();
  const std::filesystem::path video_src = media_dir / "BigBuckBunny-720p-av.mp4";
  const std::filesystem::path audio_src = media_dir / "bgm-11s.m4a";
  ASSERT_TRUE(std::filesystem::exists(video_src));
  ASSERT_TRUE(std::filesystem::exists(audio_src));

  TempDirGuard tmp("yacut_export_resume_asset_meta");
  const std::filesystem::path local_video = tmp.dir / "clip.mp4";
  const std::filesystem::path local_audio = tmp.dir / "bgm.m4a";
  const std::filesystem::path out_mp4 = tmp.dir / ("out" + test_video_container_ext());
  std::filesystem::copy_file(video_src, local_video);
  std::filesystem::copy_file(audio_src, local_audio);

  const std::string draft_json = make_av_draft("clip.mp4", "bgm.m4a", 320, 180, 2000);
  auto opener = std::make_shared<FileExistsOpener>();

  ExportConfig cfg{};
  cfg.output_path = out_mp4.string();
  configure_test_soft_video(cfg, RationalFps{30, 1});
  cfg.audio.enabled = true;

  ExportCheckpoint cp;
  {
    auto created = YACutEditor::create(EditorConfig{tmp.dir.string(), opener});
    ASSERT_TRUE(created.has_value());
    YACutEditor& editor = *created.value();
    ASSERT_TRUE(editor.load(draft_json).ok());
    ASSERT_TRUE(editor.attach_exporter(cfg).ok());

    std::vector<double> prog;
    auto cp_res = run_until_progress_and_pause(editor.exporter(), std::nullopt, 0.25, prog);
    ASSERT_TRUE(cp_res.has_value());
    cp = std::move(cp_res.value());
    ASSERT_TRUE(editor.release_resources().ok());
  }

  // 同路径原地修改底层素材文件（大小与 mtime 均变更），草稿 JSON 保持逐字节一致。
  {
    std::ofstream append_out(local_audio, std::ios::binary | std::ios::app);
    const char extra_bytes[] = "YACUT_ASSET_MUTATION";
    append_out.write(extra_bytes, static_cast<std::streamsize>(sizeof(extra_bytes) - 1U));
    ASSERT_TRUE(append_out.good());
  }
  {
    std::error_code ec;
    const auto old_time = std::filesystem::last_write_time(local_audio, ec);
    if (!ec) {
      std::filesystem::last_write_time(local_audio, old_time + std::chrono::seconds(2), ec);
    }
  }

  {
    auto created = YACutEditor::create(EditorConfig{tmp.dir.string(), opener});
    ASSERT_TRUE(created.has_value());
    YACutEditor& editor = *created.value();
    ASSERT_TRUE(editor.load(draft_json).ok());
    ASSERT_TRUE(editor.attach_exporter(cfg).ok());
    EXPECT_EQ(editor.exporter().start_from_checkpoint(cp).error(), ErrorCode::invalid_argument);
    ASSERT_TRUE(editor.release_resources().ok());
  }

  YACutExporter::discard_checkpoint(cp);
  EXPECT_FALSE(std::filesystem::exists(cp.staging_dir));
}
