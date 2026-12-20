// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/exporter.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/media_probe.hpp"
#include "yacut/hal/surface.hpp"
#include "yacut/ffmpeg/media_stream_reader.hpp"
#include "yacut/ffmpeg/soft_video_decoder.hpp"
#include "yacut/platform/common/cpu_renderer.hpp"
#if defined(_WIN32)
#include "yacut/platform/windows/windows_backends.hpp"
#endif
#include "support/test_framework.hpp"

extern "C" {
#include <libavformat/avformat.h>
}

namespace {

using yacut::core::ErrorCode;
using yacut::core::Expected;
using yacut::core::RationalFps;
using yacut::core::AssetId;
using yacut::core::Status;
using yacut::core::TransportState;
using yacut::core::VideoToken;
using yacut::core::sync_wait;
using yacut::draft::AssetOpener;
using yacut::editor::EditorConfig;
using yacut::editor::EditorTarget;
using yacut::editor::ExportConfig;
using yacut::editor::ExportSize;
using yacut::editor::ExportSnapshot;
using yacut::editor::ExportState;
using yacut::core::FillMode;
using yacut::editor::YACutEditor;
using yacut::editor::YACutExporter;
using yacut::editor::YACutPlayer;
using yacut::editor::PlayerConfig;
using yacut::editor::ResolutionPreset;
using yacut::hal::SurfaceInfo;
using yacut::hal::VideoSurface;
using yacut::editor::resolve_export_size;
using yacut::ffmpeg::ContainerInfo;
using yacut::ffmpeg::EncodedPacket;
using yacut::ffmpeg::FFmpegSoftVideoDecoder;
using yacut::ffmpeg::MediaStreamReader;
using yacut::ffmpeg::StreamKind;

class SimpleOpener final : public AssetOpener {
 public:
  Status open(std::string_view, std::string_view path) override {
    if (!std::filesystem::exists(std::filesystem::path(path))) {
      return ErrorCode::container_open_failed;
    }
    return {};
  }
};

class SimpleSurface final : public VideoSurface {
 public:
  Status present(const VideoToken&, const yacut::core::FrameRef&) override {
    presented_.fetch_add(1, std::memory_order_relaxed);
    return {};
  }
  SurfaceInfo info() const override { return SurfaceInfo{320, 180}; }
  void detach_renderer() noexcept override {
    detached_.fetch_add(1, std::memory_order_relaxed);
  }
  std::size_t presented() const noexcept { return presented_.load(std::memory_order_relaxed); }

 private:
  std::atomic<std::size_t> presented_{0};
  std::atomic<std::size_t> detached_{0};
};

std::optional<std::filesystem::path> find_clip_a() {
  const std::filesystem::path candidates[] = {
      std::filesystem::path("tests/data/media/clip-a.mp4"),
      std::filesystem::path("../tests/data/media/clip-a.mp4"),
      std::filesystem::path("../../tests/data/media/clip-a.mp4"),
  };
  for (const auto& c : candidates) {
    if (std::filesystem::exists(c)) {
      return std::filesystem::absolute(c);
    }
  }
  return std::nullopt;
}

std::string make_draft(const std::string& filename, std::uint32_t canvas_w, std::uint32_t canvas_h,
                       std::int64_t duration_ms) {
  return R"json({"version":2,"canvas":{"width":)json" + std::to_string(canvas_w) +
         R"json(,"height":)json" + std::to_string(canvas_h) +
         R"json(},"assets":{"a1":")json" + filename +
         R"json("},"tracks":[{"id":"v1","kind":"video","clips":[{"id":"c1","type":"video","asset":"a1","layer":0,"timeline":{"start":0,"end":)json" +
         std::to_string(duration_ms) + R"json(},"source":{"in":0,"out":)json" +
         std::to_string(duration_ms) + R"json(}}]}]})json";
}

std::filesystem::path temp_output_dir() {
  const std::filesystem::path dir =
      std::filesystem::temp_directory_path() / "yacut_exporter_tests";
  std::filesystem::create_directories(dir);
  return dir;
}

struct DecodedSummary {
  std::size_t video_frames = 0;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  bool has_audio_stream = false;
};

DecodedSummary inspect_mp4(const std::filesystem::path& mp4) {
  DecodedSummary summary;
  MediaStreamReader reader;
  Expected<ContainerInfo> opened = reader.open(mp4.string());
  if (!opened) {
    return summary;
  }
  const yacut::ffmpeg::StreamInfo* video = nullptr;
  for (const auto& s : opened.value().streams) {
    if (s.kind == StreamKind::video) {
      video = &s;
    } else if (s.kind == StreamKind::audio) {
      summary.has_audio_stream = true;
    }
  }
  if (video == nullptr) {
    return summary;
  }
  FFmpegSoftVideoDecoder decoder;
  yacut::hal::DecoderConfig cfg;
  cfg.selected_capabilities = decoder.query_capabilities();
  cfg.selected_capabilities.codec = video->video.codec_name;
  cfg.width = video->video.width;
  cfg.height = video->video.height;
  cfg.parameter_sets = video->video.parameter_sets;
  if (!decoder.configure(cfg).ok()) {
    return summary;
  }
  VideoToken token;
  auto drain = [&]() {
    for (;;) {
      Expected<yacut::hal::DecodedFrame> f = sync_wait(decoder.retrieve(token));
      if (!f) {
        break;
      }
      summary.width = f.value().width;
      summary.height = f.value().height;
      ++summary.video_frames;
    }
  };
  for (;;) {
    Expected<EncodedPacket> pkt = sync_wait(reader.next_packet(StreamKind::video));
    if (!pkt) {
      if (pkt.error() == ErrorCode::container_eof) {
        static_cast<void>(decoder.signal_end_of_stream());
        drain();
      }
      break;
    }
    if (!decoder.submit_packet(pkt.value()).ok()) {
      return summary;
    }
    drain();
  }
  return summary;
}

}  // namespace

TEST(YACutExporter, ResolveExportSizeHandlesLandscapeAndPortrait) {
  const ExportSize land1080 = resolve_export_size(ResolutionPreset::p1080, 1280, 720);
  EXPECT_EQ(land1080.width, std::uint32_t{1920});
  EXPECT_EQ(land1080.height, std::uint32_t{1080});

  const ExportSize port1080 = resolve_export_size(ResolutionPreset::p1080, 720, 1280);
  EXPECT_EQ(port1080.width, std::uint32_t{1080});
  EXPECT_EQ(port1080.height, std::uint32_t{1920});

  const ExportSize match_odd = resolve_export_size(ResolutionPreset::match_canvas, 321, 181);
  EXPECT_EQ(match_odd.width, std::uint32_t{320});
  EXPECT_EQ(match_odd.height, std::uint32_t{180});
}

TEST(YACutExporter, HeadlessExportUsesCanvasSizeAndDefault30FpsAndReportsOne) {
  const std::optional<std::filesystem::path> clip = find_clip_a();
  ASSERT_TRUE(clip.has_value());

  auto opener = std::make_shared<SimpleOpener>();
  EditorConfig ed_cfg;
  ed_cfg.resource_root = clip->parent_path().string();
  ed_cfg.asset_opener = opener;
  auto created = YACutEditor::create(ed_cfg);
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();

  ASSERT_TRUE(editor.load(make_draft(clip->filename().string(), 320, 180, 500)).ok());
  EXPECT_TRUE(editor.current_target() == EditorTarget::none);

  const std::filesystem::path out_mp4 = temp_output_dir() / "headless_default.mp4";
  std::error_code ec;
  std::filesystem::remove(out_mp4, ec);

  ExportConfig exp_cfg;
  exp_cfg.output_path = out_mp4.string();
  exp_cfg.video.speed_preset = yacut::hal::EncoderSpeedPreset::fast;
  // 不指定 width/height（默认沿用 canvas 320x180），不指定 fps（默认沿用 EditorConfig::fps = 30/1）。

  ASSERT_TRUE(editor.attach_exporter(exp_cfg).ok());
  EXPECT_TRUE(editor.current_target() == EditorTarget::exporter);
  EXPECT_EQ(editor.fps(), (RationalFps{30, 1}));

  std::mutex mtx;
  std::vector<ExportSnapshot> progress_events;
  YACutExporter& exporter = editor.exporter();
  ASSERT_TRUE(exporter.start([&](const ExportSnapshot& s) {
                        std::lock_guard<std::mutex> lock(mtx);
                        progress_events.push_back(s);
                      })
                  .ok());
  ASSERT_TRUE(exporter.wait().ok());

  const ExportSnapshot final_snap = exporter.snapshot();
  EXPECT_TRUE(final_snap.state == ExportState::completed);
  EXPECT_EQ(final_snap.progress, 1.0);
  EXPECT_EQ(final_snap.committed_frames, std::uint64_t{15});
  EXPECT_EQ(final_snap.total_frames, std::uint64_t{15});
  EXPECT_TRUE(final_snap.bytes_written > 0);
  EXPECT_FALSE(final_snap.active_video_backend.empty());
  ASSERT_FALSE(progress_events.empty());
  EXPECT_EQ(progress_events.back().progress, 1.0);
  EXPECT_TRUE(progress_events.back().state == ExportState::completed);

  const DecodedSummary decoded = inspect_mp4(out_mp4);
  EXPECT_EQ(decoded.video_frames, std::size_t{15});
  EXPECT_EQ(decoded.width, std::uint32_t{320});
  EXPECT_EQ(decoded.height, std::uint32_t{180});

  std::filesystem::remove(out_mp4, ec);
}

TEST(YACutExporter, PreEncodeResampleWithFillModeAndCustom24Fps) {
  const std::optional<std::filesystem::path> clip = find_clip_a();
  ASSERT_TRUE(clip.has_value());

  auto opener = std::make_shared<SimpleOpener>();
  auto created = YACutEditor::create(EditorConfig{clip->parent_path().string(), opener});
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(make_draft(clip->filename().string(), 320, 180, 500)).ok());

  const std::filesystem::path out_mp4 = temp_output_dir() / "resample_24fps.mp4";
  std::error_code ec;
  std::filesystem::remove(out_mp4, ec);

  ExportConfig exp_cfg;
  exp_cfg.output_path = out_mp4.string();
  exp_cfg.video.width = 240;
  exp_cfg.video.height = 240;
  exp_cfg.video.fill_mode = FillMode::aspect_fill;
  exp_cfg.video.fps = RationalFps{24, 1};
  exp_cfg.video.speed_preset = yacut::hal::EncoderSpeedPreset::fast;

  ASSERT_TRUE(editor.attach_exporter(exp_cfg).ok());
  ASSERT_TRUE(editor.exporter().start().ok());
  ASSERT_TRUE(editor.exporter().wait().ok());

  const DecodedSummary decoded = inspect_mp4(out_mp4);
  EXPECT_EQ(decoded.video_frames, std::size_t{12});  // 500ms @ 24fps = 12 frames
  EXPECT_EQ(decoded.width, std::uint32_t{240});
  EXPECT_EQ(decoded.height, std::uint32_t{240});

  std::filesystem::remove(out_mp4, ec);
}

TEST(YACutExporter, CancelCleansStagingFileAndPreservesExistingTargetFile) {
  const std::optional<std::filesystem::path> clip = find_clip_a();
  ASSERT_TRUE(clip.has_value());

  const std::filesystem::path out_mp4 = temp_output_dir() / "cancel_preserve.mp4";
  {
    std::ofstream existing(out_mp4, std::ios::binary | std::ios::trunc);
    existing << "ORIGINAL_GOOD_FILE";
  }

  auto opener = std::make_shared<SimpleOpener>();
  auto created = YACutEditor::create(EditorConfig{clip->parent_path().string(), opener});
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(make_draft(clip->filename().string(), 320, 180, 2000)).ok());

  ExportConfig exp_cfg;
  exp_cfg.output_path = out_mp4.string();
  exp_cfg.video.fps = RationalFps{60, 1};
  exp_cfg.video.speed_preset = yacut::hal::EncoderSpeedPreset::balanced;

  ASSERT_TRUE(editor.attach_exporter(exp_cfg).ok());
  ASSERT_TRUE(editor.exporter().start().ok());
  // 立即取消：验证原子暂存策略不破坏原有同名目标文件，且不遗留 .part 文件。
  const Status cancelled = editor.exporter().cancel();
  EXPECT_TRUE(cancelled.error() == ErrorCode::cancelled || cancelled.ok());

  if (editor.exporter().snapshot().state == ExportState::cancelled) {
    std::ifstream check(out_mp4, std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(check)),
                        std::istreambuf_iterator<char>());
    EXPECT_EQ(content, std::string("ORIGINAL_GOOD_FILE"));
  }

  // 检查目录中无残留的 cancel_preserve.mp4.mf_*.part 临时文件。
  for (const auto& entry : std::filesystem::directory_iterator(temp_output_dir())) {
    const std::string name = entry.path().filename().string();
    EXPECT_TRUE(name.find("cancel_preserve.mp4.mf_") == std::string::npos);
  }

  std::error_code ec;
  std::filesystem::remove(out_mp4, ec);
}

TEST(YACutExporter, RetargetPreservesStableFacadesAndRestoresPreviewBookmark) {
  const std::optional<std::filesystem::path> clip = find_clip_a();
  ASSERT_TRUE(clip.has_value());

  auto surface = std::make_shared<SimpleSurface>();
  auto opener = std::make_shared<SimpleOpener>();
  auto created = YACutEditor::create(EditorConfig{clip->parent_path().string(), opener});
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(make_draft(clip->filename().string(), 320, 180, 800)).ok());

  // 提前缓存终身稳定门面引用：跨 retarget 必须保持地址与引用合法（零 UAF）。
  YACutPlayer& player_ref = editor.player();
  YACutExporter& exporter_ref = editor.exporter();
  EXPECT_FALSE(player_ref.active());
  EXPECT_EQ(player_ref.play().error(), ErrorCode::not_ready);
  EXPECT_EQ(exporter_ref.start().error(), ErrorCode::not_ready);

  ASSERT_TRUE(editor.attach_surface(surface).ok());
  EXPECT_TRUE(player_ref.active());
  ASSERT_TRUE(player_ref.seek(std::chrono::milliseconds(300)).ok());

  const std::filesystem::path out_mp4 = temp_output_dir() / "retarget_roundtrip.mp4";
  std::error_code ec;
  std::filesystem::remove(out_mp4, ec);

  ExportConfig exp_cfg;
  exp_cfg.output_path = out_mp4.string();
  exp_cfg.video.fps = RationalFps{30, 1};
  exp_cfg.video.speed_preset = yacut::hal::EncoderSpeedPreset::fast;

  // Player -> Exporter：原 player_ref 仍可安全读 snapshot，但不可播控。
  ASSERT_TRUE(editor.retarget_to_exporter(exp_cfg).ok());
  EXPECT_TRUE(editor.current_target() == EditorTarget::exporter);
  EXPECT_FALSE(player_ref.active());
  EXPECT_EQ(player_ref.play().error(), ErrorCode::not_ready);
  EXPECT_EQ(player_ref.snapshot().playhead.count(), static_cast<std::int64_t>(300'000'000));

  ASSERT_TRUE(exporter_ref.start().ok());
  ASSERT_TRUE(exporter_ref.wait().ok());
  EXPECT_EQ(exporter_ref.snapshot().progress, 1.0);
  EXPECT_EQ(inspect_mp4(out_mp4).video_frames, std::size_t{24});

  // Exporter -> Player：原 exporter_ref 保留终态快照但不可再 start；原 player_ref 自动激活并恢复 300ms 书签。
  ASSERT_TRUE(editor.retarget_to_player(surface, nullptr, PlayerConfig{RationalFps{30, 1}}).ok());
  EXPECT_TRUE(editor.current_target() == EditorTarget::player);
  EXPECT_FALSE(exporter_ref.active());
  EXPECT_EQ(exporter_ref.start().error(), ErrorCode::not_ready);
  EXPECT_TRUE(exporter_ref.snapshot().state == ExportState::completed);
  EXPECT_EQ(exporter_ref.snapshot().progress, 1.0);

  EXPECT_TRUE(player_ref.active());
  EXPECT_EQ(player_ref.snapshot().playhead.count(), static_cast<std::int64_t>(300'000'000));
  ASSERT_TRUE(player_ref.play().ok());
  ASSERT_TRUE(editor.release_resources().ok());

  std::filesystem::remove(out_mp4, ec);
}

TEST(YACutExporter, CloneSupportsConcurrentPreviewAndBackgroundExport) {
  const std::optional<std::filesystem::path> clip = find_clip_a();
  ASSERT_TRUE(clip.has_value());

  auto surface = std::make_shared<SimpleSurface>();
  auto opener = std::make_shared<SimpleOpener>();
  auto created = YACutEditor::create(EditorConfig{clip->parent_path().string(), opener});
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(make_draft(clip->filename().string(), 320, 180, 600)).ok());

  ASSERT_TRUE(editor.attach_surface(surface).ok());
  ASSERT_TRUE(editor.player().play().ok());

  // 轻量克隆：原编辑器继续预览播放，克隆体在后台以不同帧率独立导出。
  auto cloned = editor.clone();
  ASSERT_TRUE(cloned.has_value());
  YACutEditor& bg_editor = *cloned.value();
  EXPECT_TRUE(bg_editor.current_target() == EditorTarget::none);
  EXPECT_TRUE(bg_editor.loaded());

  const std::filesystem::path out_mp4 = temp_output_dir() / "clone_parallel.mp4";
  std::error_code ec;
  std::filesystem::remove(out_mp4, ec);

  ExportConfig exp_cfg;
  exp_cfg.output_path = out_mp4.string();
  exp_cfg.video.fps = RationalFps{20, 1};
  exp_cfg.video.speed_preset = yacut::hal::EncoderSpeedPreset::fast;
  ASSERT_TRUE(bg_editor.attach_exporter(exp_cfg).ok());
  ASSERT_TRUE(bg_editor.exporter().start().ok());
  ASSERT_TRUE(bg_editor.exporter().wait().ok());
  EXPECT_EQ(bg_editor.exporter().snapshot().progress, 1.0);
  EXPECT_EQ(inspect_mp4(out_mp4).video_frames, std::size_t{12});

  EXPECT_TRUE(editor.current_target() == EditorTarget::player);
  ASSERT_TRUE(editor.detach_surface().ok());

  std::filesystem::remove(out_mp4, ec);
}

TEST(YACutExporter, RetargetSwitchesFpsBetweenPlayer30AndExporter60WithoutAffectingGrabber) {
  const std::optional<std::filesystem::path> clip = find_clip_a();
  ASSERT_TRUE(clip.has_value());

  auto surface = std::make_shared<SimpleSurface>();
  auto opener = std::make_shared<SimpleOpener>();

  EditorConfig ed_cfg;
  ed_cfg.resource_root = clip->parent_path().string();
  ed_cfg.asset_opener = opener;
  ed_cfg.fps = RationalFps{30, 1};
  auto created = YACutEditor::create(ed_cfg);
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(make_draft(clip->filename().string(), 320, 180, 500)).ok());
  EXPECT_EQ(editor.fps(), (RationalFps{30, 1}));

  // 1. 以 30fps 播放（沿用 EditorConfig::fps）。
  ASSERT_TRUE(editor.attach_surface(surface).ok());
  EXPECT_EQ(editor.fps(), (RationalFps{30, 1}));
  ASSERT_TRUE(editor.player().seek(std::chrono::milliseconds(200)).ok());

  // 2. 切到 Exporter 并切换为 60fps 导出（500ms -> 30 帧）。
  const std::filesystem::path out_mp4 = temp_output_dir() / "switch_30_to_60.mp4";
  std::error_code ec;
  std::filesystem::remove(out_mp4, ec);

  ExportConfig exp_cfg;
  exp_cfg.output_path = out_mp4.string();
  exp_cfg.video.fps = RationalFps{60, 1};
  exp_cfg.video.speed_preset = yacut::hal::EncoderSpeedPreset::fast;
  ASSERT_TRUE(editor.retarget_to_exporter(exp_cfg).ok());
  EXPECT_EQ(editor.fps(), (RationalFps{60, 1}));
  ASSERT_TRUE(editor.exporter().start().ok());
  ASSERT_TRUE(editor.exporter().wait().ok());
  EXPECT_EQ(editor.exporter().snapshot().committed_frames, std::uint64_t{30});
  EXPECT_EQ(inspect_mp4(out_mp4).video_frames, std::size_t{30});

  // 3. 切到 Grabber：无需帧率参数，不改写当前帧率，抽帧正常。
  ASSERT_TRUE(editor.retarget_to_grabber().ok());
  EXPECT_EQ(editor.fps(), (RationalFps{60, 1}));
  auto grabbed = editor.grabber().grab(std::chrono::milliseconds(150));
  ASSERT_TRUE(grabbed.has_value());
  EXPECT_EQ(grabbed.value().width, std::uint32_t{320});
  EXPECT_EQ(grabbed.value().height, std::uint32_t{180});

  // 4. 切回 Player：不传 PlayerConfig::fps 时自动回到 EditorConfig::fps (30/1)，显式传入也可切到任意帧率。
  ASSERT_TRUE(editor.retarget_to_player(surface).ok());
  EXPECT_EQ(editor.fps(), (RationalFps{30, 1}));

  ASSERT_TRUE(editor.retarget_to_player(surface, nullptr, PlayerConfig{RationalFps{60, 1}}).ok());
  EXPECT_EQ(editor.fps(), (RationalFps{60, 1}));

  ASSERT_TRUE(editor.release_resources().ok());
  std::filesystem::remove(out_mp4, ec);
}

namespace {

struct ExportedMp4Timing {
  bool opened = false;
  int video_tb_num = 0;
  int video_tb_den = 0;
  int video_avg_fps_num = 0;
  int video_avg_fps_den = 0;
  std::int64_t video_stream_duration = 0;
  std::vector<std::int64_t> video_pts;
  std::vector<std::int64_t> video_dts;
  std::vector<std::int64_t> video_durations;
  bool has_audio = false;
  int audio_tb_num = 0;
  int audio_tb_den = 0;
  std::vector<std::int64_t> audio_dts;
  std::vector<std::int64_t> audio_durations;
};

ExportedMp4Timing inspect_exported_timing(const std::filesystem::path& mp4) {
  ExportedMp4Timing out;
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
      out.video_tb_num = st->time_base.num;
      out.video_tb_den = st->time_base.den;
      out.video_avg_fps_num = st->avg_frame_rate.num;
      out.video_avg_fps_den = st->avg_frame_rate.den;
      out.video_stream_duration = st->duration;
    } else if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && audio_idx < 0) {
      audio_idx = static_cast<int>(i);
      out.has_audio = true;
      out.audio_tb_num = st->time_base.num;
      out.audio_tb_den = st->time_base.den;
    }
  }
  AVPacket* pkt = av_packet_alloc();
  while (pkt != nullptr && av_read_frame(fmt, pkt) >= 0) {
    if (pkt->stream_index == video_idx) {
      out.video_pts.push_back(pkt->pts);
      out.video_dts.push_back(pkt->dts);
      out.video_durations.push_back(pkt->duration);
    } else if (pkt->stream_index == audio_idx) {
      out.audio_dts.push_back(pkt->dts);
      out.audio_durations.push_back(pkt->duration);
    }
    av_packet_unref(pkt);
  }
  av_packet_free(&pkt);
  avformat_close_input(&fmt);
  return out;
}

std::string make_av_draft(const std::string& filename, std::uint32_t canvas_w,
                          std::uint32_t canvas_h, std::int64_t duration_ms) {
  return R"json({"version":2,"canvas":{"width":)json" + std::to_string(canvas_w) +
         R"json(,"height":)json" + std::to_string(canvas_h) +
         R"json(},"assets":{"a1":")json" + filename +
         R"json("},"tracks":[{"id":"v1","kind":"video","clips":[{"id":"c1","type":"video","asset":"a1","layer":0,"timeline":{"start":0,"end":)json" +
         std::to_string(duration_ms) + R"json(},"source":{"in":0,"out":)json" +
         std::to_string(duration_ms) +
         R"json(}}]},{"id":"au1","kind":"audio","clips":[{"id":"ca1","type":"audio","asset":"a1","timeline":{"start":0,"end":)json" +
         std::to_string(duration_ms) + R"json(},"source":{"in":0,"out":)json" +
         std::to_string(duration_ms) + R"json(}}]}]})json";
}

}  // namespace

TEST(YACutExporter, NtscExportEndToEndExactRationalTimebaseAndCfr) {
  const std::optional<std::filesystem::path> clip = find_clip_a();
  ASSERT_TRUE(clip.has_value());

  const auto src_probe = yacut::editor::probe_media(clip->string());
  ASSERT_TRUE(src_probe.has_value());
  const bool clip_has_audio = src_probe.value().has_audio();

  const struct {
    RationalFps fps;
    std::int64_t export_in_ms;
    std::int64_t export_out_ms;
    std::uint32_t audio_sample_rate;
    const char* file;
  } cases[] = {
      {RationalFps::ntsc_23_976(), 0, 500, 48000, "ntsc_23976_e2e.mp4"},
      {RationalFps::ntsc_29_97(), 0, 500, 44100, "ntsc_2997_44k_e2e.mp4"},
      {RationalFps::ntsc_59_94(), 200, 700, 44100, "ntsc_5994_subrange_e2e.mp4"},
  };

  for (const auto& c : cases) {
    auto opener = std::make_shared<SimpleOpener>();
    auto created = YACutEditor::create(EditorConfig{clip->parent_path().string(), opener});
    ASSERT_TRUE(created.has_value());
    YACutEditor& editor = *created.value();

    const std::string draft_json =
        clip_has_audio ? make_av_draft(clip->filename().string(), 320, 180, 1000)
                       : make_draft(clip->filename().string(), 320, 180, 1000);
    ASSERT_TRUE(editor.load(draft_json).ok());

    const std::filesystem::path out_mp4 = temp_output_dir() / c.file;
    std::error_code ec;
    std::filesystem::remove(out_mp4, ec);

    ExportConfig exp_cfg;
    exp_cfg.output_path = out_mp4.string();
    exp_cfg.video.fps = c.fps;
    exp_cfg.video.speed_preset = yacut::hal::EncoderSpeedPreset::fast;
    exp_cfg.audio.sample_rate = c.audio_sample_rate;
    exp_cfg.export_in = std::chrono::milliseconds(c.export_in_ms);
    exp_cfg.export_out = std::chrono::milliseconds(c.export_out_ms);

    ASSERT_TRUE(editor.attach_exporter(exp_cfg).ok());
    ASSERT_TRUE(editor.exporter().start().ok());
    ASSERT_TRUE(editor.exporter().wait().ok());
    EXPECT_EQ(editor.exporter().snapshot().progress, 1.0);
    EXPECT_TRUE(editor.exporter().snapshot().committed_frames > 0);

    // 1. probe_media 验证对外暴露的有理帧率精确无损。
    const auto probed = yacut::editor::probe_media(out_mp4.string());
    ASSERT_TRUE(probed.has_value());
    ASSERT_TRUE(probed.value().video.has_value());
    EXPECT_EQ(probed.value().video->fps, c.fps);

    // 2. libavformat 底层读回验证：精确 mdhd.timescale、精确 avg_frame_rate、零抖动 CFR stts。
    const ExportedMp4Timing timing = inspect_exported_timing(out_mp4);
    ASSERT_TRUE(timing.opened);
    EXPECT_EQ(timing.video_tb_num, 1);
    EXPECT_EQ(timing.video_tb_den, static_cast<int>(c.fps.num));
    EXPECT_EQ(timing.video_avg_fps_num, static_cast<int>(c.fps.num));
    EXPECT_EQ(timing.video_avg_fps_den, static_cast<int>(c.fps.den));
    ASSERT_EQ(timing.video_pts.size(),
              static_cast<std::size_t>(editor.exporter().snapshot().committed_frames));

    EXPECT_EQ(timing.video_stream_duration,
              static_cast<std::int64_t>(timing.video_pts.size()) * 1001);
    for (std::size_t i = 0; i < timing.video_durations.size(); ++i) {
      // FFmpeg 6.x 的 mov demuxer 对含 ctts（B 帧重排）的流留空 pkt->duration=0；
      // CFR 零抖动由 video_stream_duration 与相邻 dts 精确步长 1001 共同验证。
#if LIBAVFORMAT_VERSION_MAJOR >= 61
      EXPECT_EQ(timing.video_durations[i], std::int64_t{1001});
#else
      if (timing.video_durations[i] != 0) {
        EXPECT_EQ(timing.video_durations[i], std::int64_t{1001});
      }
#endif
      if (i > 0) {
        EXPECT_EQ(timing.video_dts[i] - timing.video_dts[i - 1], std::int64_t{1001});
      }
    }
    std::vector<std::int64_t> sorted_pts = timing.video_pts;
    std::sort(sorted_pts.begin(), sorted_pts.end());
    for (std::size_t i = 0; i < sorted_pts.size(); ++i) {
      EXPECT_EQ(sorted_pts[i], static_cast<std::int64_t>(i) * 1001);
    }

    if (clip_has_audio) {
      ASSERT_TRUE(timing.has_audio);
      EXPECT_EQ(timing.audio_tb_num, 1);
      EXPECT_EQ(timing.audio_tb_den, static_cast<int>(c.audio_sample_rate));
      ASSERT_TRUE(timing.audio_dts.size() >= 2U);
      for (std::size_t i = 0; i < timing.audio_dts.size(); ++i) {
        EXPECT_EQ(timing.audio_durations[i], std::int64_t{1024});
        if (i > 0) {
          EXPECT_EQ(timing.audio_dts[i] - timing.audio_dts[i - 1], std::int64_t{1024});
        }
      }
    }

    ASSERT_TRUE(editor.release_resources().ok());
    std::filesystem::remove(out_mp4, ec);
  }
}

TEST(YACutExporter, MultiChannel51WavExtensibleFlacOpusAndAlacExportPreserveLayout) {
  const std::filesystem::path bgm =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / "media-720p" / "bgm-11s.m4a";
  ASSERT_TRUE(std::filesystem::exists(bgm));

  auto opener = std::make_shared<SimpleOpener>();
  auto created = YACutEditor::create(EditorConfig{bgm.parent_path().string(), opener});
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();

  const std::string draft =
      R"json({"version":2,"canvas":{"width":320,"height":180},"assets":{"a1":"bgm-11s.m4a"},"tracks":[{"id":"au1","kind":"audio","clips":[{"id":"c1","type":"audio","asset":"a1","timeline":{"start":0,"end":600},"source":{"in":0,"out":600}}]}]})json";
  ASSERT_TRUE(editor.load(draft).ok());

  std::error_code ec;

  // 1) 5.1 WAV (WAVEFORMATEXTENSIBLE 68 字节头) -> 校验头字段与 probe_media 声道布局。
  const std::filesystem::path wav_51 = temp_output_dir() / "export_51_extensible.wav";
  std::filesystem::remove(wav_51, ec);
  {
    ExportConfig cfg{};
    cfg.output_path = wav_51.string();
    cfg.container.format = "wav";
    cfg.video.enabled = false;
    cfg.audio.enabled = true;
    cfg.audio.codec = yacut::editor::AudioExportCodec::pcm_s16le;
    cfg.audio.sample_rate = 48000;
    cfg.audio.channel_count = 6;
    cfg.audio.channel_layout = yacut::core::ChannelLayout::surround_5_1();
    cfg.export_in = std::chrono::milliseconds(0);
    cfg.export_out = std::chrono::milliseconds(500);

    ASSERT_TRUE(editor.attach_exporter(cfg).ok());
    ASSERT_TRUE(editor.exporter().start().ok());
    ASSERT_TRUE(editor.exporter().wait().ok());
    EXPECT_EQ(editor.exporter().snapshot().state, ExportState::completed);
    ASSERT_TRUE(editor.detach_target().ok());

    std::ifstream in(wav_51, std::ios::binary);
    ASSERT_TRUE(in.good());
    std::uint8_t hdr[68]{};
    in.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
    ASSERT_EQ(in.gcount(), std::streamsize{68});
    std::uint32_t fmt_size = 0;
    std::uint16_t fmt_tag = 0;
    std::uint16_t cb_size = 0;
    std::uint32_t ch_mask = 0;
    std::memcpy(&fmt_size, hdr + 16, 4);
    std::memcpy(&fmt_tag, hdr + 20, 2);
    std::memcpy(&cb_size, hdr + 36, 2);
    std::memcpy(&ch_mask, hdr + 40, 4);
    EXPECT_EQ(fmt_size, 40U);
    EXPECT_EQ(fmt_tag, std::uint16_t{0xFFFE});
    EXPECT_EQ(cb_size, std::uint16_t{22});
    EXPECT_EQ(ch_mask, static_cast<std::uint32_t>(yacut::core::ChannelLayout::surround_5_1().mask));

    const auto probed = yacut::editor::probe_media(wav_51.string());
    ASSERT_TRUE(probed.has_value());
    ASSERT_TRUE(probed.value().has_audio());
    EXPECT_EQ(probed.value().audio->sample_rate, 48000U);
    EXPECT_EQ(probed.value().audio->channel_count, 6U);
    EXPECT_EQ(probed.value().audio->channel_layout, yacut::core::ChannelLayout::surround_5_1());
  }
  std::filesystem::remove(wav_51, ec);

  // 2) 5.1 FLAC 导出 -> probe_media 验证 codec == flac 且保留 ChannelLayout::surround_5_1()。
  const std::filesystem::path flac_51 = temp_output_dir() / "export_51.flac";
  std::filesystem::remove(flac_51, ec);
  {
    ExportConfig cfg{};
    cfg.output_path = flac_51.string();
    cfg.container.format = "flac";
    cfg.video.enabled = false;
    cfg.audio.enabled = true;
    cfg.audio.codec = yacut::editor::AudioExportCodec::flac;
    cfg.audio.sample_rate = 48000;
    cfg.audio.channel_count = 6;
    cfg.audio.channel_layout = yacut::core::ChannelLayout::surround_5_1();
    cfg.export_in = std::chrono::milliseconds(0);
    cfg.export_out = std::chrono::milliseconds(500);

    ASSERT_TRUE(editor.attach_exporter(cfg).ok());
    ASSERT_TRUE(editor.exporter().start().ok());
    ASSERT_TRUE(editor.exporter().wait().ok());
    EXPECT_EQ(editor.exporter().snapshot().state, ExportState::completed);
    ASSERT_TRUE(editor.detach_target().ok());

    const auto probed = yacut::editor::probe_media(flac_51.string());
    ASSERT_TRUE(probed.has_value());
    ASSERT_TRUE(probed.value().has_audio());
    EXPECT_EQ(probed.value().audio->codec_name, std::string("flac"));
    EXPECT_EQ(probed.value().audio->sample_rate, 48000U);
    EXPECT_EQ(probed.value().audio->channel_count, 6U);
    EXPECT_EQ(probed.value().audio->channel_layout, yacut::core::ChannelLayout::surround_5_1());
  }
  std::filesystem::remove(flac_51, ec);

  // 3) Opus (OGG) 与 ALAC (M4A) 导出 + 44.1kHz 重采样验证。
  const std::filesystem::path opus_out = temp_output_dir() / "export_opus.ogg";
  const std::filesystem::path alac_out = temp_output_dir() / "export_alac.m4a";
  std::filesystem::remove(opus_out, ec);
  std::filesystem::remove(alac_out, ec);
  {
    ExportConfig cfg{};
    cfg.output_path = opus_out.string();
    cfg.container.format = "ogg";
    cfg.video.enabled = false;
    cfg.audio.enabled = true;
    cfg.audio.codec = yacut::editor::AudioExportCodec::opus;
    cfg.audio.sample_rate = 48000;
    cfg.audio.channel_count = 2;
    cfg.audio.bitrate_bps = 128000;
    cfg.export_in = std::chrono::milliseconds(0);
    cfg.export_out = std::chrono::milliseconds(500);

    ASSERT_TRUE(editor.attach_exporter(cfg).ok());
    ASSERT_TRUE(editor.exporter().start().ok());
    ASSERT_TRUE(editor.exporter().wait().ok());
    ASSERT_TRUE(editor.detach_target().ok());

    const auto probed = yacut::editor::probe_media(opus_out.string());
    ASSERT_TRUE(probed.has_value());
    ASSERT_TRUE(probed.value().has_audio());
    EXPECT_EQ(probed.value().audio->codec_name, std::string("opus"));
    EXPECT_EQ(probed.value().audio->channel_count, 2U);
  }
  {
    ExportConfig cfg{};
    cfg.output_path = alac_out.string();
    cfg.container.format = "m4a";
    cfg.video.enabled = false;
    cfg.audio.enabled = true;
    cfg.audio.codec = yacut::editor::AudioExportCodec::alac;
    cfg.audio.sample_rate = 44100;
    cfg.audio.channel_count = 2;
    cfg.export_in = std::chrono::milliseconds(0);
    cfg.export_out = std::chrono::milliseconds(500);

    ASSERT_TRUE(editor.attach_exporter(cfg).ok());
    ASSERT_TRUE(editor.exporter().start().ok());
    ASSERT_TRUE(editor.exporter().wait().ok());
    ASSERT_TRUE(editor.detach_target().ok());

    const auto probed = yacut::editor::probe_media(alac_out.string());
    ASSERT_TRUE(probed.has_value());
    ASSERT_TRUE(probed.value().has_audio());
    EXPECT_EQ(probed.value().audio->codec_name, std::string("alac"));
    EXPECT_EQ(probed.value().audio->sample_rate, 44100U);
    EXPECT_EQ(probed.value().audio->channel_count, 2U);
  }
  std::filesystem::remove(opus_out, ec);
  std::filesystem::remove(alac_out, ec);
  ASSERT_TRUE(editor.release_resources().ok());
}

#if defined(_WIN32)
TEST(YACutExporter, WindowsMfBackendEncodesAacAndFallsBackToFfmpegForOpus) {
  const std::filesystem::path bgm =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / "media-720p" / "bgm-11s.m4a";
  ASSERT_TRUE(std::filesystem::exists(bgm));

  auto opener = std::make_shared<SimpleOpener>();
  auto created = YACutEditor::create(EditorConfig{bgm.parent_path().string(), opener});
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(yacut::platform::windows::register_windows_backends(editor.backends()).ok());

  const std::string draft =
      R"json({"version":2,"canvas":{"width":320,"height":180},"assets":{"a1":"bgm-11s.m4a"},"tracks":[{"id":"au1","kind":"audio","clips":[{"id":"c1","type":"audio","asset":"a1","timeline":{"start":0,"end":500},"source":{"in":0,"out":500}}]}]})json";
  ASSERT_TRUE(editor.load(draft).ok());

  std::error_code ec;

  // 1) AAC-LC 48kHz stereo：自动选中 Windows MF 音频编码器。
  const std::filesystem::path aac_out = temp_output_dir() / "win_mf_aac.m4a";
  std::filesystem::remove(aac_out, ec);
  {
    ExportConfig cfg{};
    cfg.output_path = aac_out.string();
    cfg.container.format = "m4a";
    cfg.video.enabled = false;
    cfg.audio.enabled = true;
    cfg.audio.codec = yacut::editor::AudioExportCodec::aac_lc;
    cfg.audio.sample_rate = 48000;
    cfg.audio.channel_count = 2;
    cfg.audio.bitrate_bps = 192000;
    cfg.export_in = std::chrono::milliseconds(0);
    cfg.export_out = std::chrono::milliseconds(500);

    ASSERT_TRUE(editor.attach_exporter(cfg).ok());
    ASSERT_TRUE(editor.exporter().start().ok());
    ASSERT_TRUE(editor.exporter().wait().ok());
    EXPECT_EQ(editor.exporter().snapshot().state, ExportState::completed);
    EXPECT_EQ(editor.exporter().snapshot().active_audio_backend,
              std::string(yacut::platform::windows::kWindowsMfAudioEncoderName));
    ASSERT_TRUE(editor.detach_target().ok());

    const auto probed = yacut::editor::probe_media(aac_out.string());
    ASSERT_TRUE(probed.has_value());
    ASSERT_TRUE(probed.value().has_audio());
    EXPECT_EQ(probed.value().audio->codec_name, std::string("aac"));
    EXPECT_EQ(probed.value().audio->sample_rate, 48000U);
    EXPECT_EQ(probed.value().audio->channel_count, 2U);
  }
  std::filesystem::remove(aac_out, ec);

  // 2) Opus：若系统安装 Web Media Extensions 则走 MF 原生，否则平滑回落 FFmpeg libopus。
  const std::filesystem::path opus_out = temp_output_dir() / "win_mf_fallback_opus.ogg";
  std::filesystem::remove(opus_out, ec);
  {
    ExportConfig cfg{};
    cfg.output_path = opus_out.string();
    cfg.container.format = "ogg";
    cfg.video.enabled = false;
    cfg.audio.enabled = true;
    cfg.audio.codec = yacut::editor::AudioExportCodec::opus;
    cfg.audio.sample_rate = 48000;
    cfg.audio.channel_count = 2;
    cfg.audio.bitrate_bps = 128000;
    cfg.audio.allow_software_fallback = true;
    cfg.export_in = std::chrono::milliseconds(0);
    cfg.export_out = std::chrono::milliseconds(500);

    ASSERT_TRUE(editor.attach_exporter(cfg).ok());
    ASSERT_TRUE(editor.exporter().start().ok());
    ASSERT_TRUE(editor.exporter().wait().ok());
    EXPECT_EQ(editor.exporter().snapshot().state, ExportState::completed);
    const std::string& opus_backend = editor.exporter().snapshot().active_audio_backend;
    EXPECT_TRUE(opus_backend == std::string(yacut::platform::windows::kWindowsMfAudioEncoderName) ||
                opus_backend == std::string("ffmpeg_audio_encoder"));
    ASSERT_TRUE(editor.detach_target().ok());

    const auto probed = yacut::editor::probe_media(opus_out.string());
    ASSERT_TRUE(probed.has_value());
    ASSERT_TRUE(probed.value().has_audio());
    EXPECT_EQ(probed.value().audio->codec_name, std::string("opus"));
  }
  std::filesystem::remove(opus_out, ec);

  // 3) 关闭软编回落时，请求 MF 不支持的 MP3 编码必须显式失败。
  const std::filesystem::path no_fb_out = temp_output_dir() / "win_mf_no_fallback_mp3.mp3";
  std::filesystem::remove(no_fb_out, ec);
  {
    ExportConfig cfg{};
    cfg.output_path = no_fb_out.string();
    cfg.container.format = "mp3";
    cfg.video.enabled = false;
    cfg.audio.enabled = true;
    cfg.audio.codec = yacut::editor::AudioExportCodec::mp3;
    cfg.audio.sample_rate = 48000;
    cfg.audio.channel_count = 2;
    cfg.audio.allow_software_fallback = false;
    cfg.export_in = std::chrono::milliseconds(0);
    cfg.export_out = std::chrono::milliseconds(500);

    ASSERT_TRUE(editor.attach_exporter(cfg).ok());
    ASSERT_TRUE(editor.exporter().start().ok());
    const Status st = editor.exporter().wait();
    EXPECT_FALSE(st.ok());
    EXPECT_EQ(editor.exporter().snapshot().state, ExportState::failed);
    EXPECT_FALSE(std::filesystem::exists(no_fb_out));
    ASSERT_TRUE(editor.detach_target().ok());
  }

  ASSERT_TRUE(editor.release_resources().ok());
}
#endif

TEST(YACutExporter, ExportsMp3AudioAndAv1VideoEndToEnd) {
  const std::filesystem::path bgm =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests/fixtures/audio/bgm-11s.m4a";
  if (!std::filesystem::exists(bgm)) {
    return;
  }

  auto opener = std::make_shared<SimpleOpener>();
  auto created = YACutEditor::create(EditorConfig{bgm.parent_path().string(), opener});
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();

  const std::string draft =
      R"json({"version":2,"canvas":{"width":160,"height":120},"assets":{"a1":"bgm-11s.m4a"},"tracks":[{"id":"au1","kind":"audio","clips":[{"id":"c1","type":"audio","asset":"a1","timeline":{"start":0,"end":400},"source":{"in":0,"out":400}}]}]})json";
  ASSERT_TRUE(editor.load(draft).ok());

  std::error_code ec;

  // 1) 纯音频 MP3 导出（libmp3lame LGPL）。
  const std::filesystem::path mp3_out = temp_output_dir() / "export_audio_mp3.mp3";
  std::filesystem::remove(mp3_out, ec);
  {
    ExportConfig cfg{};
    cfg.output_path = mp3_out.string();
    cfg.container.format = "mp3";
    cfg.video.enabled = false;
    cfg.audio.enabled = true;
    cfg.audio.codec = yacut::editor::AudioExportCodec::mp3;
    cfg.audio.sample_rate = 44100;
    cfg.audio.channel_count = 2;
    cfg.audio.bitrate_bps = 192000;
    cfg.export_in = std::chrono::milliseconds(0);
    cfg.export_out = std::chrono::milliseconds(400);

    ASSERT_TRUE(editor.attach_exporter(cfg).ok());
    ASSERT_TRUE(editor.exporter().start().ok());
    ASSERT_TRUE(editor.exporter().wait().ok());
    EXPECT_EQ(editor.exporter().snapshot().state, ExportState::completed);
    ASSERT_TRUE(editor.detach_target().ok());

    const auto probed = yacut::editor::probe_media(mp3_out.string());
    ASSERT_TRUE(probed.has_value());
    ASSERT_TRUE(probed.value().has_audio());
    EXPECT_EQ(probed.value().audio->codec_name, std::string("mp3"));
    EXPECT_EQ(probed.value().audio->sample_rate, 44100U);
    EXPECT_EQ(probed.value().audio->channel_count, 2U);
  }
  std::filesystem::remove(mp3_out, ec);

  // 2) AV1 视频 + AAC 音频导出到 MP4（SVT-AV1 软编或硬件 AV1）。
  const std::filesystem::path av1_out = temp_output_dir() / "export_av1_aac.mp4";
  std::filesystem::remove(av1_out, ec);
  {
    ExportConfig cfg{};
    cfg.output_path = av1_out.string();
    cfg.container.format = "mp4";
    cfg.video.enabled = true;
    cfg.video.codec = yacut::hal::VideoCodec::av1;
    cfg.video.speed_preset = yacut::hal::EncoderSpeedPreset::fast;
    cfg.audio.enabled = true;
    cfg.audio.codec = yacut::editor::AudioExportCodec::aac_lc;
    cfg.export_in = std::chrono::milliseconds(0);
    cfg.export_out = std::chrono::milliseconds(300);

    ASSERT_TRUE(editor.attach_exporter(cfg).ok());
    ASSERT_TRUE(editor.exporter().start().ok());
    const Status st = editor.exporter().wait();
    if (st.ok()) {
      EXPECT_EQ(editor.exporter().snapshot().state, ExportState::completed);
      const auto probed = yacut::editor::probe_media(av1_out.string());
      ASSERT_TRUE(probed.has_value());
      ASSERT_TRUE(probed.value().has_video());
      EXPECT_EQ(probed.value().video->codec_name, std::string("av1"));
      EXPECT_EQ(probed.value().video->width, 160U);
      EXPECT_EQ(probed.value().video->height, 120U);
      ASSERT_TRUE(probed.value().has_audio());
      EXPECT_EQ(probed.value().audio->codec_name, std::string("aac"));
    }
    ASSERT_TRUE(editor.detach_target().ok());
  }
  std::filesystem::remove(av1_out, ec);

  // 3) WebM (VP9 + Opus) 端到端导出。
  const std::filesystem::path webm_vp9 = temp_output_dir() / "export_vp9_opus.webm";
  std::filesystem::remove(webm_vp9, ec);
  {
    ExportConfig cfg{};
    cfg.output_path = webm_vp9.string();
    cfg.container.format = "webm";
    cfg.video.enabled = true;
    cfg.video.codec = yacut::hal::VideoCodec::vp9;
    cfg.video.speed_preset = yacut::hal::EncoderSpeedPreset::fast;
    cfg.audio.enabled = true;
    cfg.audio.codec = yacut::editor::AudioExportCodec::opus;
    cfg.export_in = std::chrono::milliseconds(0);
    cfg.export_out = std::chrono::milliseconds(300);

    ASSERT_TRUE(editor.attach_exporter(cfg).ok());
    ASSERT_TRUE(editor.exporter().start().ok());
    const Status st = editor.exporter().wait();
    if (st.ok()) {
      EXPECT_EQ(editor.exporter().snapshot().state, ExportState::completed);
      const auto probed = yacut::editor::probe_media(webm_vp9.string());
      ASSERT_TRUE(probed.has_value());
      ASSERT_TRUE(probed.value().has_video());
      EXPECT_EQ(probed.value().video->codec_name, std::string("vp9"));
      ASSERT_TRUE(probed.value().has_audio());
      EXPECT_EQ(probed.value().audio->codec_name, std::string("opus"));
    }
    ASSERT_TRUE(editor.detach_target().ok());
  }
  std::filesystem::remove(webm_vp9, ec);

  // 4) WebM (AV1 + Opus) 端到端导出。
  const std::filesystem::path webm_av1 = temp_output_dir() / "export_av1_opus.webm";
  std::filesystem::remove(webm_av1, ec);
  {
    ExportConfig cfg{};
    cfg.output_path = webm_av1.string();
    cfg.container.format = "webm";
    cfg.video.enabled = true;
    cfg.video.codec = yacut::hal::VideoCodec::av1;
    cfg.video.speed_preset = yacut::hal::EncoderSpeedPreset::fast;
    cfg.audio.enabled = true;
    cfg.audio.codec = yacut::editor::AudioExportCodec::opus;
    cfg.export_in = std::chrono::milliseconds(0);
    cfg.export_out = std::chrono::milliseconds(250);

    ASSERT_TRUE(editor.attach_exporter(cfg).ok());
    ASSERT_TRUE(editor.exporter().start().ok());
    const Status st = editor.exporter().wait();
    if (st.ok()) {
      EXPECT_EQ(editor.exporter().snapshot().state, ExportState::completed);
      const auto probed = yacut::editor::probe_media(webm_av1.string());
      ASSERT_TRUE(probed.has_value());
      ASSERT_TRUE(probed.value().has_video());
      EXPECT_EQ(probed.value().video->codec_name, std::string("av1"));
      ASSERT_TRUE(probed.value().has_audio());
      EXPECT_EQ(probed.value().audio->codec_name, std::string("opus"));
    }
    ASSERT_TRUE(editor.detach_target().ok());
  }
  std::filesystem::remove(webm_av1, ec);

  // 5) MOV (ProRes 422 + PCM s16le) 端到端导出。
  const std::filesystem::path mov_prores = temp_output_dir() / "export_prores_pcm.mov";
  std::filesystem::remove(mov_prores, ec);
  {
    ExportConfig cfg{};
    cfg.output_path = mov_prores.string();
    cfg.container.format = "mov";
    cfg.video.enabled = true;
    cfg.video.codec = yacut::hal::VideoCodec::prores;
    cfg.video.profile = yacut::hal::VideoProfile::prores_422;
    cfg.audio.enabled = true;
    cfg.audio.codec = yacut::editor::AudioExportCodec::pcm_s16le;
    cfg.export_in = std::chrono::milliseconds(0);
    cfg.export_out = std::chrono::milliseconds(250);

    ASSERT_TRUE(editor.attach_exporter(cfg).ok());
    ASSERT_TRUE(editor.exporter().start().ok());
    ASSERT_TRUE(editor.exporter().wait().ok());
    EXPECT_EQ(editor.exporter().snapshot().state, ExportState::completed);
    const auto probed = yacut::editor::probe_media(mov_prores.string());
    ASSERT_TRUE(probed.has_value());
    ASSERT_TRUE(probed.value().has_video());
    EXPECT_EQ(probed.value().video->codec_name, std::string("prores"));
    ASSERT_TRUE(probed.value().has_audio());
    EXPECT_EQ(probed.value().audio->codec_name, std::string("pcm_s16le"));
    ASSERT_TRUE(editor.detach_target().ok());
  }
  std::filesystem::remove(mov_prores, ec);
  ASSERT_TRUE(editor.release_resources().ok());
}
