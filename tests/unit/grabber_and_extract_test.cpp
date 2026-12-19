// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/runtime/epoch_source.hpp"
#include "yacut/core/runtime/frame_output.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/editor_runtime.hpp"
#include "yacut/editor/exporter.hpp"
#include "yacut/editor/grabber.hpp"
#include "yacut/editor/media_extract.hpp"
#include "yacut/editor/media_grabber.hpp"
#include "yacut/editor/media_probe.hpp"
#include "yacut/hal/surface.hpp"
#include "yacut/editor/video_pipeline.hpp"
#include "yacut/ffmpeg/soft_image_decoder.hpp"
#include "yacut/ffmpeg/soft_image_encoder.hpp"
#include "yacut/platform/common/cpu_renderer.hpp"
#if defined(_WIN32)
#include "yacut/platform/windows/windows_backends.hpp"
#endif
#include "support/test_framework.hpp"

namespace {

using yacut::core::ErrorCode;
using yacut::core::Expected;
using yacut::core::AssetId;
using yacut::core::Status;
using yacut::draft::AssetOpener;
using yacut::editor::AudioExportCodec;
using yacut::editor::AudioExtractFormat;
using yacut::editor::ContactSheetOptions;
using yacut::editor::EditorConfig;
using yacut::editor::EditorTarget;
using yacut::editor::ExportConfig;
using yacut::editor::ExportState;
using yacut::editor::ExtractAudioOptions;
using yacut::core::FillMode;
using yacut::editor::GrabOptions;
using yacut::editor::GrabSaveOptions;
using yacut::editor::GrabSize;
using yacut::editor::GrabTolerance;
using yacut::editor::KeyframeFilterOptions;
using yacut::editor::MediaContactSheetOptions;
using yacut::editor::MediaGrabOptions;
using yacut::editor::MediaGrabSaveOptions;
using yacut::editor::MediaGrabber;
using yacut::editor::MediaKeyframeInfo;
using yacut::editor::YACutEditor;
using yacut::editor::MediaKind;
using yacut::editor::MediaProbe;
using yacut::editor::PlayerConfig;
using yacut::hal::SurfaceInfo;
using yacut::hal::VideoSurface;
using yacut::editor::extract_audio;
using yacut::editor::probe_media;
using yacut::editor::resolve_grab_size;
using yacut::ffmpeg::FFmpegSoftImageDecoder;
using yacut::ffmpeg::FFmpegSoftImageEncoder;
using yacut::hal::ImageEncodeFormat;
using yacut::hal::ImageEncodeOptions;
using yacut::hal::ImageInput;
using yacut::hal::PixelFormat;
using yacut::platform::common::DesktopCpuRenderer;

struct TempDir {
  std::filesystem::path path;
  explicit TempDir(const char* name) {
    path = std::filesystem::temp_directory_path() /
           (std::string("yacut_grab_test_") + name + "_" +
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

std::string read_text(const std::filesystem::path& p) {
  std::ifstream in(p, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

class FileAssetOpener final : public AssetOpener {
 public:
  Status open(std::string_view /*asset_id*/, std::string_view resolved_path) override {
    if (!std::filesystem::exists(std::filesystem::path(resolved_path))) {
      return ErrorCode::container_open_failed;
    }
    return {};
  }
};

class SimpleSurface final : public VideoSurface {
 public:
  SimpleSurface(std::uint32_t w, std::uint32_t h) : width_(w), height_(h) {}

  Status present(const yacut::core::VideoToken&, const yacut::core::FrameRef&) override {
    ++presented_;
    return {};
  }
  SurfaceInfo info() const override { return SurfaceInfo{width_, height_}; }

  std::uint64_t presented() const noexcept { return presented_; }

 private:
  std::uint32_t width_;
  std::uint32_t height_;
  std::uint64_t presented_ = 0;
};

}  // namespace

TEST(MediaProbe, ProbesVideoAudioAndImageMetadata) {
  const Expected<MediaProbe> video = probe_media(data_path("media-720p/BigBuckBunny-720p-av.mp4").string());
  ASSERT_TRUE(video.has_value());
  EXPECT_EQ(video.value().kind, MediaKind::video);
  EXPECT_TRUE(video.value().has_video());
  EXPECT_TRUE(video.value().has_audio());
  EXPECT_EQ(video.value().width, 1280U);
  EXPECT_EQ(video.value().height, 720U);
  EXPECT_TRUE(video.value().duration > std::chrono::seconds(5));
  EXPECT_TRUE(video.value().file_size_bytes > 0U);
  EXPECT_TRUE(video.value().video->fps.valid());
  EXPECT_TRUE(video.value().audio->sample_rate > 0U);
  EXPECT_TRUE(video.value().audio->channel_count > 0U);

  const Expected<MediaProbe> audio = probe_media(data_path("media-720p/bgm-11s.m4a").string());
  ASSERT_TRUE(audio.has_value());
  EXPECT_EQ(audio.value().kind, MediaKind::audio);
  EXPECT_FALSE(audio.value().has_video());
  EXPECT_TRUE(audio.value().has_audio());
  EXPECT_EQ(audio.value().width, 0U);
  EXPECT_EQ(audio.value().height, 0U);
  EXPECT_TRUE(audio.value().duration > std::chrono::seconds(5));
  EXPECT_TRUE(audio.value().audio->sample_rate > 0U);

  const Expected<MediaProbe> image = probe_media(data_path("media-720p/badge-overlay.png").string());
  ASSERT_TRUE(image.has_value());
  EXPECT_EQ(image.value().kind, MediaKind::image);
  EXPECT_TRUE(image.value().has_video());
  EXPECT_FALSE(image.value().has_audio());
  EXPECT_EQ(image.value().width, 360U);
  EXPECT_EQ(image.value().height, 110U);
  EXPECT_TRUE(image.value().video->has_alpha);
}

TEST(SoftImageEncoder, EncodesPngJpegBmpAndYuv420p) {
  TempDir dir("img_enc");
  // 4x4 BGRA 测试图（含半透明像素）
  std::vector<std::uint8_t> bgra(4U * 4U * 4U);
  for (std::size_t i = 0; i < 16U; ++i) {
    bgra[i * 4 + 0] = 30;
    bgra[i * 4 + 1] = 150;
    bgra[i * 4 + 2] = 220;
    bgra[i * 4 + 3] = (i == 0) ? 128 : 255;
  }

  ImageInput input;
  input.data = bgra.data();
  input.width = 4;
  input.height = 4;
  input.stride = 16;
  input.format = PixelFormat::bgra8;

  FFmpegSoftImageEncoder encoder;
  FFmpegSoftImageDecoder decoder;

  // PNG（校验透明通道无损往返）
  const std::filesystem::path png_path = dir.path / "out.png";
  ImageEncodeOptions png_opts;
  png_opts.format = ImageEncodeFormat::png;
  ASSERT_TRUE(encoder.encode_to_file(input, png_path.string(), png_opts).ok());
  const auto dec_png = decoder.decode_file(png_path.string());
  ASSERT_TRUE(dec_png.has_value());
  EXPECT_EQ(dec_png.value().width, 4U);
  EXPECT_EQ(dec_png.value().height, 4U);
  EXPECT_EQ(dec_png.value().frame.as<std::uint8_t>()[3], 128U);

  // BMP
  const std::filesystem::path bmp_path = dir.path / "out.bmp";
  ImageEncodeOptions bmp_opts;
  bmp_opts.format = ImageEncodeFormat::bmp;
  ASSERT_TRUE(encoder.encode_to_file(input, bmp_path.string(), bmp_opts).ok());
  const auto dec_bmp = decoder.decode_file(bmp_path.string());
  ASSERT_TRUE(dec_bmp.has_value());
  EXPECT_EQ(dec_bmp.value().width, 4U);
  EXPECT_EQ(dec_bmp.value().height, 4U);

  // JPEG
  const std::filesystem::path jpg_path = dir.path / "out.jpg";
  ImageEncodeOptions jpg_opts;
  jpg_opts.format = ImageEncodeFormat::jpeg;
  jpg_opts.jpeg_quality = 92;
  ASSERT_TRUE(encoder.encode_to_file(input, jpg_path.string(), jpg_opts).ok());
  const auto dec_jpg = decoder.decode_file(jpg_path.string());
  ASSERT_TRUE(dec_jpg.has_value());
  EXPECT_EQ(dec_jpg.value().width, 4U);
  EXPECT_EQ(dec_jpg.value().height, 4U);

  // YUV420P 原始字节流（4*4*3/2 = 24 字节）
  const std::filesystem::path yuv_path = dir.path / "out.yuv";
  ImageEncodeOptions yuv_opts;
  yuv_opts.format = ImageEncodeFormat::yuv420p;
  ASSERT_TRUE(encoder.encode_to_file(input, yuv_path.string(), yuv_opts).ok());
  EXPECT_EQ(std::filesystem::file_size(yuv_path), std::uintmax_t{24});
}

TEST(Grabber, ResolvesRequestedDimensionsWithAspectFitAndEvenAlignment) {
  // 0x0 -> 沿用 canvas
  const GrabSize s0 = resolve_grab_size(0, 0, 1280, 720, false);
  EXPECT_EQ(s0.width, 1280U);
  EXPECT_EQ(s0.height, 720U);

  // 宽指定、高为 0 -> 按 canvas 比例推导高
  const GrabSize s1 = resolve_grab_size(640, 0, 1280, 720, false);
  EXPECT_EQ(s1.width, 640U);
  EXPECT_EQ(s1.height, 360U);

  // 宽为 0、高指定 -> 按 canvas 比例推导宽
  const GrabSize s2 = resolve_grab_size(0, 360, 1280, 720, false);
  EXPECT_EQ(s2.width, 640U);
  EXPECT_EQ(s2.height, 360U);

  // 双边指定 -> 原样保留（渲染时按 FillMode::aspect_fit 留黑边适配）
  const GrabSize s3 = resolve_grab_size(300, 300, 1280, 720, false);
  EXPECT_EQ(s3.width, 300U);
  EXPECT_EQ(s3.height, 300U);

  // YUV 偶数对齐
  const GrabSize s4 = resolve_grab_size(321, 0, 1280, 720, true);
  EXPECT_EQ(s4.width % 2U, 0U);
  EXPECT_EQ(s4.height % 2U, 0U);
}

TEST(Grabber, CapturesMultiTrackDraftInPngBmpYuvAndContactSheet) {
  TempDir dir("grab_draft");
  const std::filesystem::path draft_file = data_path("drafts/12-preview-image-overlay-720p.json");
  ASSERT_TRUE(std::filesystem::exists(draft_file));

  auto opener = std::make_shared<FileAssetOpener>();
  Expected<std::unique_ptr<YACutEditor>> created =
      YACutEditor::create(EditorConfig{draft_file.parent_path().string(), opener});
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(read_text(draft_file)).ok());
  ASSERT_TRUE(editor.attach_grabber().ok());
  EXPECT_EQ(editor.current_target(), EditorTarget::grabber);
  EXPECT_TRUE(editor.grabber().active());

  // 1) 0x0 默认沿用 canvas 输出 PNG，并验证画面非全黑（确保 active_tracks 已正确驱动渲染）
  const auto raw_frame = editor.grabber().grab(std::chrono::milliseconds(1000));
  ASSERT_TRUE(raw_frame.has_value());
  EXPECT_EQ(raw_frame.value().width, 1280U);
  EXPECT_EQ(raw_frame.value().height, 720U);
  std::uint64_t non_black_pixels = 0;
  for (std::size_t i = 0; i < raw_frame.value().pixels.size(); i += 4U) {
    if (raw_frame.value().pixels[i] > 10U || raw_frame.value().pixels[i + 1] > 10U ||
        raw_frame.value().pixels[i + 2] > 10U) {
      ++non_black_pixels;
    }
  }
  EXPECT_TRUE(non_black_pixels > 10000U);

  const std::filesystem::path png_out = dir.path / "full.png";
  ASSERT_TRUE(editor.grabber().save(std::chrono::milliseconds(1000), png_out.string()).ok());
  const auto p_png = probe_media(png_out.string());
  ASSERT_TRUE(p_png.has_value());
  EXPECT_EQ(p_png.value().width, 1280U);
  EXPECT_EQ(p_png.value().height, 720U);

  // 2) 宽为 0、高为 360 -> 自动 aspect fit 推出 640x360 BMP
  const std::filesystem::path bmp_out = dir.path / "half.bmp";
  GrabSaveOptions bmp_opts;
  bmp_opts.grab.width = 0;
  bmp_opts.grab.height = 360;
  bmp_opts.format = ImageEncodeFormat::bmp;
  ASSERT_TRUE(editor.grabber().save(std::chrono::milliseconds(2000), bmp_out.string(), bmp_opts).ok());
  const auto p_bmp = probe_media(bmp_out.string());
  ASSERT_TRUE(p_bmp.has_value());
  EXPECT_EQ(p_bmp.value().width, 640U);
  EXPECT_EQ(p_bmp.value().height, 360U);

  // 3) 宽为 320、高为 0 -> 自动推出 320x180 YUV420P（精确 86400 字节）
  const std::filesystem::path yuv_out = dir.path / "thumb.yuv";
  GrabSaveOptions yuv_opts;
  yuv_opts.grab.width = 320;
  yuv_opts.grab.height = 0;
  yuv_opts.format = ImageEncodeFormat::yuv420p;
  ASSERT_TRUE(editor.grabber().save(std::chrono::milliseconds(2500), yuv_out.string(), yuv_opts).ok());
  EXPECT_EQ(std::filesystem::file_size(yuv_out), std::uintmax_t{320U * 180U * 3U / 2U});

  // 4) 2x2 Contact Sheet 网格拼图（含时间码）
  const std::filesystem::path sheet_out = dir.path / "sheet.jpg";
  ContactSheetOptions sheet_opts;
  sheet_opts.columns = 2;
  sheet_opts.rows = 2;
  sheet_opts.cell_width = 320;
  sheet_opts.cell_height = 0;  // 推出 320x180
  sheet_opts.padding = 4;
  sheet_opts.draw_timecode = true;
  sheet_opts.format = ImageEncodeFormat::jpeg;
  ASSERT_TRUE(editor.grabber().save_contact_sheet(sheet_out.string(), sheet_opts).ok());
  const auto p_sheet = probe_media(sheet_out.string());
  ASSERT_TRUE(p_sheet.has_value());
  EXPECT_EQ(p_sheet.value().width, 2U * 320U + 3U * 4U);
  EXPECT_EQ(p_sheet.value().height, 2U * 180U + 3U * 4U);
}

TEST(Grabber, RetargetPlayerToGrabberAndBackRestoresPlayheadBookmark) {
  const std::filesystem::path draft_file = data_path("drafts/12-preview-image-overlay-720p.json");
  ASSERT_TRUE(std::filesystem::exists(draft_file));

  auto surface = std::make_shared<SimpleSurface>(1280, 720);
  auto opener = std::make_shared<FileAssetOpener>();
  Expected<std::unique_ptr<YACutEditor>> created =
      YACutEditor::create(EditorConfig{draft_file.parent_path().string(), opener});
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(read_text(draft_file)).ok());

  ASSERT_TRUE(editor.attach_surface(surface, nullptr, PlayerConfig{}).ok());
  ASSERT_TRUE(editor.player().seek(std::chrono::milliseconds(1500)).ok());
  EXPECT_EQ(editor.player().snapshot().playhead, std::chrono::milliseconds(1500));

  // 原位切换到 grabber 抽两帧（移动底层 Reader 游标到 4000ms）。
  ASSERT_TRUE(editor.retarget_to_grabber().ok());
  EXPECT_EQ(editor.current_target(), EditorTarget::grabber);
  const auto frame = editor.grabber().grab(std::chrono::milliseconds(4000), GrabOptions{320, 0});
  ASSERT_TRUE(frame.has_value());
  EXPECT_EQ(frame.value().width, 320U);
  EXPECT_EQ(frame.value().height, 180U);

  // 原位切回 player：自动恢复离开前记录的 1500ms 播放头。
  ASSERT_TRUE(editor.retarget_to_player(surface, nullptr, PlayerConfig{}).ok());
  EXPECT_EQ(editor.current_target(), EditorTarget::player);
  EXPECT_EQ(editor.player().snapshot().playhead, std::chrono::milliseconds(1500));

  // 再验证 0ms 书签切走后切回也能正确复位到 0ms。
  ASSERT_TRUE(editor.player().seek(std::chrono::milliseconds(0)).ok());
  ASSERT_TRUE(editor.retarget_to_grabber().ok());
  ASSERT_TRUE(editor.grabber().grab(std::chrono::milliseconds(3000), GrabOptions{160, 0}).has_value());
  ASSERT_TRUE(editor.retarget_to_player(surface, nullptr, PlayerConfig{}).ok());
  EXPECT_EQ(editor.player().snapshot().playhead, std::chrono::milliseconds(0));
}

TEST(MediaExtract, ExtractsSingleAssetAudioWavM4aAndTimelineWavExport) {
  TempDir dir("extract_av");
  const std::string src_av = data_path("media-720p/BigBuckBunny-720p-av.mp4").string();

  // 1) 单素材抽音为 16kHz 单声道 WAV（ASR 友好格式，裁剪 [1s, 3s]）
  const std::filesystem::path wav_out = dir.path / "asr_16k.wav";
  ExtractAudioOptions wav_opts;
  wav_opts.format = AudioExtractFormat::wav_pcm_s16le;
  wav_opts.sample_rate = 16000;
  wav_opts.channel_count = 1;
  wav_opts.start = std::chrono::seconds(1);
  wav_opts.end = std::chrono::seconds(3);
  ASSERT_TRUE(extract_audio(src_av, wav_out.string(), wav_opts).ok());
  const auto p_wav = probe_media(wav_out.string());
  ASSERT_TRUE(p_wav.has_value());
  EXPECT_EQ(p_wav.value().kind, MediaKind::audio);
  ASSERT_TRUE(p_wav.value().has_audio());
  EXPECT_EQ(p_wav.value().audio->sample_rate, 16000U);
  EXPECT_EQ(p_wav.value().audio->channel_count, 1U);
  EXPECT_TRUE(p_wav.value().duration >= std::chrono::milliseconds(1500));

  // 2) 单素材抽音为 M4A (AAC)
  const std::filesystem::path m4a_out = dir.path / "audio.m4a";
  ExtractAudioOptions m4a_opts;
  m4a_opts.format = AudioExtractFormat::m4a_aac;
  m4a_opts.sample_rate = 48000;
  m4a_opts.channel_count = 2;
  m4a_opts.start = std::chrono::seconds(0);
  m4a_opts.end = std::chrono::seconds(2);
  ASSERT_TRUE(extract_audio(src_av, m4a_out.string(), m4a_opts).ok());
  const auto p_m4a = probe_media(m4a_out.string());
  ASSERT_TRUE(p_m4a.has_value());
  EXPECT_EQ(p_m4a.value().kind, MediaKind::audio);
  ASSERT_TRUE(p_m4a.value().has_audio());
  EXPECT_EQ(p_m4a.value().audio->codec_name, std::string("aac"));

  // 3) 单素材单帧抽帧与网格拼图（改走轻量独立 MediaGrabber）
  MediaGrabber grabber(src_av);
  ASSERT_TRUE(grabber.valid());
  const std::filesystem::path frame_out = dir.path / "single.png";
  MediaGrabSaveOptions f_opts;
  f_opts.grab.width = 320;
  f_opts.grab.height = 0;
  f_opts.format = ImageEncodeFormat::png;
  ASSERT_TRUE(grabber.save(std::chrono::seconds(1), frame_out.string(), f_opts).ok());
  const auto p_frame = probe_media(frame_out.string());
  ASSERT_TRUE(p_frame.has_value());
  EXPECT_EQ(p_frame.value().width, 320U);
  EXPECT_EQ(p_frame.value().height, 180U);

  const std::filesystem::path sheet_out = dir.path / "asset_sheet.jpg";
  MediaContactSheetOptions cs_opts;
  cs_opts.columns = 2;
  cs_opts.rows = 1;
  cs_opts.cell_width = 240;
  ASSERT_TRUE(grabber.save_contact_sheet(sheet_out.string(), cs_opts).ok());
  EXPECT_TRUE(std::filesystem::exists(sheet_out));
  EXPECT_TRUE(std::filesystem::file_size(sheet_out) > 0U);

  // 4) 时间线纯音频 WAV 导出（YACutExporter video.enabled=false, format="wav", 16kHz mono）
  const std::filesystem::path draft_file = data_path("drafts/12-preview-image-overlay-720p.json");
  auto opener = std::make_shared<FileAssetOpener>();
  Expected<std::unique_ptr<YACutEditor>> created =
      YACutEditor::create(EditorConfig{draft_file.parent_path().string(), opener});
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(read_text(draft_file)).ok());

  const std::filesystem::path timeline_wav = dir.path / "timeline_mix.wav";
  ExportConfig cfg{};
  cfg.output_path = timeline_wav.string();
  cfg.container.format = "wav";
  cfg.video.enabled = false;
  cfg.audio.enabled = true;
  cfg.audio.codec = AudioExportCodec::pcm_s16le;
  cfg.audio.sample_rate = 16000;
  cfg.audio.channel_count = 1;
  cfg.export_in = std::chrono::seconds(0);
  cfg.export_out = std::chrono::seconds(2);
  ASSERT_TRUE(editor.attach_exporter(cfg).ok());
  ASSERT_TRUE(editor.exporter().start().ok());
  ASSERT_TRUE(editor.exporter().wait().ok());
  EXPECT_EQ(editor.exporter().snapshot().state, ExportState::completed);
  EXPECT_EQ(editor.exporter().snapshot().progress, 1.0);
  const auto p_tl_wav = probe_media(timeline_wav.string());
  ASSERT_TRUE(p_tl_wav.has_value());
  EXPECT_EQ(p_tl_wav.value().kind, MediaKind::audio);
  EXPECT_EQ(p_tl_wav.value().audio->sample_rate, 16000U);
  EXPECT_EQ(p_tl_wav.value().audio->channel_count, 1U);
}

TEST(MediaExtract, KeyframeOnlyModesExtractAllKeyframesAndNearestKeyframeFast) {
  TempDir dir("keyframe_only");
  // Sintel-720p.mp4 共有 6 个关键帧（0.00, 2.42, 3.67, 4.92, 6.96, 8.25s）。
  const std::string sintel = data_path("media-720p/Sintel-720p.mp4").string();
  MediaGrabber grabber(sintel);
  ASSERT_TRUE(grabber.valid());

  // 1) 全关键帧扫描导出（跳过全部 P/B 帧）
  KeyframeFilterOptions kf_filter;
  kf_filter.min_interval = std::chrono::milliseconds(500);
  kf_filter.max_frames = 32;
  MediaGrabSaveOptions kf_save;
  kf_save.grab.width = 320;
  kf_save.grab.height = 0;
  kf_save.format = ImageEncodeFormat::jpeg;
  const Expected<std::vector<MediaKeyframeInfo>> all_kf =
      grabber.save_keyframes((dir.path / "all_kf").string(), "kf_", kf_filter, kf_save);
  ASSERT_TRUE(all_kf.has_value());
  EXPECT_EQ(all_kf.value().size(), std::size_t{6});
  for (std::size_t i = 0; i < all_kf.value().size(); ++i) {
    EXPECT_TRUE(std::filesystem::exists(all_kf.value()[i].path));
    EXPECT_EQ(all_kf.value()[i].width, 320U);
    EXPECT_EQ(all_kf.value()[i].height, 180U);
    if (i > 0) {
      EXPECT_TRUE(all_kf.value()[i].pts > all_kf.value()[i - 1].pts);
    }
  }

  // 2) 验证 min_interval 与 max_frames 防爆上限生效
  KeyframeFilterOptions capped_filter = kf_filter;
  capped_filter.min_interval = std::chrono::seconds(3);
  capped_filter.max_frames = 2;
  const Expected<std::vector<MediaKeyframeInfo>> capped_kf =
      grabber.save_keyframes((dir.path / "capped_kf").string(), "kf_", capped_filter, kf_save);
  ASSERT_TRUE(capped_kf.has_value());
  EXPECT_EQ(capped_kf.value().size(), std::size_t{2});
  EXPECT_TRUE(capped_kf.value()[1].pts - capped_kf.value()[0].pts >= std::chrono::seconds(3));

  // 3) nearest_keyframe 单帧与网格拼图模式
  const std::filesystem::path near_png = dir.path / "nearest.png";
  MediaGrabSaveOptions near_opts;
  near_opts.grab.width = 0;
  near_opts.grab.height = 240;
  near_opts.grab.tolerance = GrabTolerance::nearest_keyframe();
  near_opts.format = ImageEncodeFormat::png;
  ASSERT_TRUE(grabber.save(std::chrono::seconds(4), near_png.string(), near_opts).ok());
  const auto p_near = probe_media(near_png.string());
  ASSERT_TRUE(p_near.has_value());
  EXPECT_EQ(p_near.value().height, 240U);

  const std::filesystem::path near_sheet = dir.path / "nearest_sheet.jpg";
  MediaContactSheetOptions cs_opts;
  cs_opts.columns = 3;
  cs_opts.rows = 2;
  cs_opts.cell_width = 240;
  cs_opts.draw_timecode = true;
  cs_opts.tolerance = GrabTolerance::nearest_keyframe();
  ASSERT_TRUE(grabber.save_contact_sheet(near_sheet.string(), cs_opts).ok());
  const auto p_sheet = probe_media(near_sheet.string());
  ASSERT_TRUE(p_sheet.has_value());
  EXPECT_TRUE(p_sheet.value().width > 700U);
}

TEST(VideoPipeline, SameGopForwardSeekSkipsReaderSeekAndDecoderFlush) {
  const std::filesystem::path bbb = data_path("media-720p/BigBuckBunny-720p.mp4");
  ASSERT_TRUE(std::filesystem::exists(bbb));

  yacut::editor::EditorContent content;
  content.canvas_width = 1280;
  content.canvas_height = 720;
  content.duration = std::chrono::seconds(10);
  content.assets[1] = yacut::editor::AssetEntry{bbb.string()};
  content.track_kinds[1] = yacut::editor::TrackKind::video;
  yacut::core::Clip clip;
  clip.id = 1;
  clip.track = 1;
  clip.asset_id = 1;
  clip.timeline_start = std::chrono::nanoseconds::zero();
  clip.source_in = std::chrono::nanoseconds::zero();
  clip.source_out = std::chrono::seconds(10);
  clip.speed = 1.0;
  ASSERT_TRUE(content.timeline.add_clip(clip).ok());

  yacut::editor::EditorRuntime runtime(yacut::core::RationalFps{24, 1});
  DesktopCpuRenderer renderer;
  yacut::editor::VideoPipeline video(runtime, renderer);

  struct NullCommitter final : public yacut::core::IFrameCommitter {
    yacut::core::FrameRef last;
    Status commit(const yacut::core::VideoToken& /*token*/,
                  const yacut::core::FrameRef& frame) override {
      last = frame;
      return {};
    }
  } committer;

  ASSERT_TRUE(video.compile(content).ok());
  ASSERT_TRUE(video.attach_export_sink(committer).ok());

  yacut::core::EpochSource epochs;
  yacut::core::TokenId token_id = 1;

  auto seek_and_decode = [&](std::chrono::nanoseconds pts) {
    const std::uint64_t epoch = epochs.advance();
    video.quiesce(epoch, pts);
    ASSERT_TRUE(video.position_sources(epoch, pts).ok());
    ASSERT_TRUE(video.reset_local(epoch, pts).ok());
    video.resume(epoch);

    const yacut::core::TokenId id = token_id++;
    ASSERT_TRUE(video.export_sink() != nullptr);
    video.export_sink()->resume(id, std::chrono::nanoseconds::zero(), false);

    committer.last.reset();
    yacut::core::VideoToken token;
    token.context.id = id;
    token.context.epoch = epoch;
    token.context.speed = 1.0;
    token.context.output_kind = yacut::core::OutputKind::export_;
    token.context.cancel = epochs.view();
    token.timeline_ts = pts;

    const yacut::core::VideoResult res =
        yacut::core::sync_wait(video.execute(token));
    ASSERT_EQ(res.status, yacut::core::ExecStatus::ok);
    ASSERT_TRUE(committer.last.valid());
  };

  // BigBuckBunny-720p.mp4 关键帧位于 0.000s / 4.167s / 8.333s。
  // 1) 首帧 1.0s：执行初始定位。
  seek_and_decode(std::chrono::milliseconds(1000));
  const std::uint64_t seeks_after_1s = video.total_reader_seeks();
  const std::uint64_t flushes_after_1s = video.total_decoder_flushes();

  // 2) 同 GOP 内正向 seek 1.0s -> 2.5s -> 3.8s（跨度 2.8s > 2s，仍在第 1 个 GOP 内）：
  //    零额外 reader seek、零 decoder flush！
  seek_and_decode(std::chrono::milliseconds(2500));
  EXPECT_EQ(video.total_reader_seeks(), seeks_after_1s);
  EXPECT_EQ(video.total_decoder_flushes(), flushes_after_1s);

  seek_and_decode(std::chrono::milliseconds(3800));
  EXPECT_EQ(video.total_reader_seeks(), seeks_after_1s);
  EXPECT_EQ(video.total_decoder_flushes(), flushes_after_1s);

  // 3) 跨 GOP 正向 seek 3.8s -> 5.0s（仅差 1.2s 但跨越 4.167s 关键帧）：
  //    立即硬 seek 直跳 4.167s 关键帧并 flush 1 次。
  seek_and_decode(std::chrono::milliseconds(5000));
  EXPECT_EQ(video.total_reader_seeks(), seeks_after_1s + 1U);
  EXPECT_EQ(video.total_decoder_flushes(), flushes_after_1s + 1U);

  // 4) 反向 seek 5.0s -> 1.5s：必须硬 seek + flush 1 次。
  seek_and_decode(std::chrono::milliseconds(1500));
  EXPECT_EQ(video.total_reader_seeks(), seeks_after_1s + 2U);
  EXPECT_EQ(video.total_decoder_flushes(), flushes_after_1s + 2U);

  video.shutdown();
}

TEST(VideoPipeline, SameEpochExportTokensAutoJumpAcrossGopsWithoutEpochSwitch) {
  const std::filesystem::path bbb = data_path("media-720p/BigBuckBunny-720p.mp4");
  ASSERT_TRUE(std::filesystem::exists(bbb));

  yacut::editor::EditorContent content;
  content.canvas_width = 1280;
  content.canvas_height = 720;
  content.duration = std::chrono::seconds(10);
  content.assets[1] = yacut::editor::AssetEntry{bbb.string()};
  content.track_kinds[1] = yacut::editor::TrackKind::video;
  yacut::core::Clip clip;
  clip.id = 1;
  clip.track = 1;
  clip.asset_id = 1;
  clip.timeline_start = std::chrono::nanoseconds::zero();
  clip.source_in = std::chrono::nanoseconds::zero();
  clip.source_out = std::chrono::seconds(10);
  clip.speed = 1.0;
  ASSERT_TRUE(content.timeline.add_clip(clip).ok());

  yacut::editor::EditorRuntime runtime(yacut::core::RationalFps{24, 1});
  DesktopCpuRenderer renderer;
  yacut::editor::VideoPipeline video(runtime, renderer);

  struct RecordingCommitter final : public yacut::core::IFrameCommitter {
    std::vector<std::chrono::nanoseconds> committed_ts;
    Status commit(const yacut::core::VideoToken& token,
                  const yacut::core::FrameRef& frame) override {
      if (!frame.valid()) {
        return ErrorCode::decode_failed;
      }
      committed_ts.push_back(token.timeline_ts);
      return {};
    }
  } committer;

  ASSERT_TRUE(video.compile(content).ok());
  ASSERT_TRUE(video.attach_export_sink(committer).ok());

  // 全程仅 1 个 epoch、仅起点做 1 次屏障定位；后续不切换 epoch、连续发出跨 GOP Token。
  yacut::core::EpochSource epochs;
  const std::uint64_t epoch = epochs.advance();
  const auto first_pts = std::chrono::milliseconds(500);
  video.quiesce(epoch, first_pts);
  ASSERT_TRUE(video.position_sources(epoch, first_pts, /*force_reposition=*/true).ok());
  ASSERT_TRUE(video.reset_local(epoch, first_pts).ok());
  video.resume(epoch);
  ASSERT_TRUE(video.export_sink() != nullptr);
  video.export_sink()->resume(/*next_token_id=*/1, std::chrono::nanoseconds::zero(), false);

  auto send_same_epoch = [&](yacut::core::TokenId id, std::chrono::nanoseconds pts) {
    yacut::core::VideoToken token;
    token.context.id = id;
    token.context.epoch = epoch;
    token.context.speed = 1.0;
    token.context.output_kind = yacut::core::OutputKind::export_;
    token.context.cancel = epochs.view();
    token.timeline_ts = pts;
    const yacut::core::VideoResult res = yacut::core::sync_wait(video.execute(token));
    ASSERT_EQ(res.status, yacut::core::ExecStatus::ok);
  };

  // BigBuckBunny-720p.mp4 关键帧在 0.000s / 4.167s / 8.333s。
  send_same_epoch(1, std::chrono::milliseconds(500));
  const std::uint64_t seeks_after_first = video.total_reader_seeks();
  const std::uint64_t flushes_after_first = video.total_decoder_flushes();

  // 同 GOP 前向推进（500ms -> 1500ms）：零额外 seek、零额外 flush。
  send_same_epoch(2, std::chrono::milliseconds(1500));
  EXPECT_EQ(video.total_reader_seeks(), seeks_after_first);
  EXPECT_EQ(video.total_decoder_flushes(), flushes_after_first);

  // 同 epoch 跨 GOP（1500ms -> 5500ms，越过 4.167s 关键帧）：ClipDecoder 自动跳关键帧 Seek。
  send_same_epoch(3, std::chrono::milliseconds(5500));
  EXPECT_EQ(video.total_reader_seeks(), seeks_after_first + 1U);
  EXPECT_EQ(video.total_decoder_flushes(), flushes_after_first + 1U);

  // 同 epoch 再次跨 GOP（5500ms -> 9200ms，越过 8.333s 关键帧）：再次自动跳关键帧 Seek。
  send_same_epoch(4, std::chrono::milliseconds(9200));
  EXPECT_EQ(video.total_reader_seeks(), seeks_after_first + 2U);
  EXPECT_EQ(video.total_decoder_flushes(), flushes_after_first + 2U);

  ASSERT_EQ(committer.committed_ts.size(), std::size_t{4});
  EXPECT_EQ(committer.committed_ts[0], std::chrono::milliseconds(500));
  EXPECT_EQ(committer.committed_ts[3], std::chrono::milliseconds(9200));

  video.shutdown();
}

TEST(YACutGrabber, PipelinedBatchHandlesUnsortedDuplicateAndKeyframeModes) {
  const std::filesystem::path bbb = data_path("media-720p/BigBuckBunny-720p.mp4");
  ASSERT_TRUE(std::filesystem::exists(bbb));
  const TempDir dir("yacut_grab_pipelined_batch");

  auto opener = std::make_shared<FileAssetOpener>();
  EditorConfig ed_cfg;
  ed_cfg.resource_root = data_path("media-720p").string();
  ed_cfg.asset_opener = opener;
  auto created = YACutEditor::create(ed_cfg);
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();

  const std::string draft =
      R"({"version":2,"canvas":{"width":640,"height":360},"assets":{"a1":"BigBuckBunny-720p.mp4"},"tracks":[{"id":"v1","kind":"video","clips":[{"id":"c1","asset":"a1","start_ms":0,"source_in_ms":0,"source_out_ms":10000}]}]})";
  ASSERT_TRUE(editor.load(draft).ok());
  ASSERT_TRUE(editor.attach_grabber().ok());

  // 1) 乱序 + 重复时间戳 + 跨多 GOP 批量抓取（精确模式）：
  //    内部去重排序后同 epoch 多槽连发，输出顺序保持调用方索引，重复时间戳产出一致。
  const std::vector<std::chrono::nanoseconds> ts = {
      std::chrono::milliseconds(8500), std::chrono::milliseconds(500),
      std::chrono::milliseconds(4500), std::chrono::milliseconds(500),
      std::chrono::milliseconds(1500), std::chrono::milliseconds(8500),
  };
  GrabSaveOptions opts;
  opts.grab.width = 160;
  opts.grab.height = 90;
  opts.format = ImageEncodeFormat::png;

  const Expected<std::vector<std::string>> paths =
      editor.grabber().save_batch(ts, (dir.path / "exact").string(), "f_", opts);
  ASSERT_TRUE(paths.has_value());
  ASSERT_EQ(paths.value().size(), ts.size());
  for (std::size_t i = 0; i < ts.size(); ++i) {
    ASSERT_TRUE(std::filesystem::exists(paths.value()[i]));
    EXPECT_TRUE(std::filesystem::file_size(paths.value()[i]) > 0U);
  }
  EXPECT_EQ(std::filesystem::file_size(paths.value()[1]),
            std::filesystem::file_size(paths.value()[3]));
  EXPECT_EQ(std::filesystem::file_size(paths.value()[0]),
            std::filesystem::file_size(paths.value()[5]));

  // 2) keyframe_only 批量同 epoch 流水模式。
  GrabSaveOptions kf_opts = opts;
  kf_opts.grab.keyframe_only = true;
  const std::vector<std::chrono::nanoseconds> kf_ts = {
      std::chrono::milliseconds(9000), std::chrono::milliseconds(1000),
      std::chrono::milliseconds(5000),
  };
  const Expected<std::vector<std::string>> kf_paths =
      editor.grabber().save_batch(kf_ts, (dir.path / "kf").string(), "k_", kf_opts);
  ASSERT_TRUE(kf_paths.has_value());
  ASSERT_EQ(kf_paths.value().size(), kf_ts.size());
  for (const auto& p : kf_paths.value()) {
    ASSERT_TRUE(std::filesystem::exists(p));
    EXPECT_TRUE(std::filesystem::file_size(p) > 0U);
  }

  // 3) 网格拼图含重复与乱序时间戳。
  const std::filesystem::path sheet = dir.path / "dup_sheet.png";
  ContactSheetOptions cs;
  cs.columns = 2;
  cs.rows = 2;
  cs.cell_width = 160;
  cs.format = ImageEncodeFormat::png;
  cs.timestamps = {
      std::chrono::milliseconds(5000), std::chrono::milliseconds(500),
      std::chrono::milliseconds(500), std::chrono::milliseconds(9000),
  };
  ASSERT_TRUE(editor.grabber().save_contact_sheet(sheet.string(), cs).ok());
  const auto probed = probe_media(sheet.string());
  ASSERT_TRUE(probed.has_value());
  EXPECT_EQ(probed.value().width, 2U * 160U + 3U * cs.padding);

  // 4) 越界容错：负值钳位到 0、超 duration 钳位到尾帧，返回数量与顺序严格与请求一致。
  const std::vector<std::chrono::nanoseconds> dirty_ts = {
      std::chrono::milliseconds(-200),  std::chrono::milliseconds(8500),
      std::chrono::milliseconds(0),     std::chrono::milliseconds(10000),
      std::chrono::milliseconds(500),   std::chrono::milliseconds(25000),
  };
  const Expected<std::vector<std::string>> dirty_paths =
      editor.grabber().save_batch(dirty_ts, (dir.path / "dirty").string(), "d_", opts);
  ASSERT_TRUE(dirty_paths.has_value());
  ASSERT_EQ(dirty_paths.value().size(), dirty_ts.size());
  for (std::size_t i = 0; i < dirty_ts.size(); ++i) {
    ASSERT_TRUE(std::filesystem::exists(dirty_paths.value()[i]));
    EXPECT_TRUE(std::filesystem::file_size(dirty_paths.value()[i]) > 0U);
  }
  // -200ms 与 0ms 钳位去重为同一帧；10000ms 与 25000ms 钳位去重为同一尾帧。
  EXPECT_EQ(std::filesystem::file_size(dirty_paths.value()[0]),
            std::filesystem::file_size(dirty_paths.value()[2]));
  EXPECT_EQ(std::filesystem::file_size(dirty_paths.value()[3]),
            std::filesystem::file_size(dirty_paths.value()[5]));

  ASSERT_TRUE(editor.release_resources().ok());
}

TEST(YACutGrabber, GrabBatchAsyncDeliversAllRequestsDedupedAndCallsFinishAfterItems) {
  const std::filesystem::path bbb = data_path("media-720p/BigBuckBunny-720p.mp4");
  ASSERT_TRUE(std::filesystem::exists(bbb));

  auto opener = std::make_shared<FileAssetOpener>();
  EditorConfig ed_cfg;
  ed_cfg.resource_root = data_path("media-720p").string();
  ed_cfg.asset_opener = opener;
  auto created = YACutEditor::create(ed_cfg);
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();

  const std::string draft =
      R"({"version":2,"canvas":{"width":640,"height":360},"assets":{"a1":"BigBuckBunny-720p.mp4"},"tracks":[{"id":"v1","kind":"video","clips":[{"id":"c1","asset":"a1","start_ms":0,"source_in_ms":0,"source_out_ms":10000}]}]})";
  ASSERT_TRUE(editor.load(draft).ok());
  ASSERT_TRUE(editor.attach_grabber().ok());

  // 6 个请求：含负值(-100ms)、乱序、重复(500ms×2)、越界(15000ms) -> 实际去重仅 4 个唯一时刻。
  const std::vector<std::chrono::nanoseconds> req_ts = {
      std::chrono::milliseconds(-100),  std::chrono::milliseconds(8500),
      std::chrono::milliseconds(0),     std::chrono::milliseconds(15000),
      std::chrono::milliseconds(500),   std::chrono::milliseconds(500),
  };

  std::mutex cb_mtx;
  std::vector<std::optional<yacut::editor::GrabBatchItem>> results(req_ts.size());
  std::size_t item_callbacks = 0;
  std::size_t finish_callbacks = 0;
  bool item_after_finish = false;
  yacut::editor::GrabBatchSummary final_summary{};

  GrabOptions gopts;
  gopts.width = 160;
  gopts.height = 90;

  ASSERT_TRUE(editor.grabber()
                  .grab_batch_async(
                      req_ts,
                      [&](yacut::editor::GrabBatchItem item) {
                        std::lock_guard<std::mutex> lock(cb_mtx);
                        if (finish_callbacks > 0) {
                          item_after_finish = true;
                        }
                        ++item_callbacks;
                        if (item.request_index < results.size()) {
                          results[item.request_index] = std::move(item);
                        }
                      },
                      [&](const yacut::editor::GrabBatchSummary& summary) {
                        std::lock_guard<std::mutex> lock(cb_mtx);
                        ++finish_callbacks;
                        final_summary = summary;
                      },
                      gopts)
                  .ok());

  ASSERT_TRUE(editor.grabber().wait_batch().ok());
  EXPECT_FALSE(editor.grabber().batch_running());
  EXPECT_FALSE(item_after_finish);
  EXPECT_EQ(finish_callbacks, std::size_t{1});
  EXPECT_EQ(item_callbacks, req_ts.size());
  EXPECT_TRUE(final_summary.status.ok());
  EXPECT_EQ(final_summary.requested_count, req_ts.size());
  EXPECT_EQ(final_summary.completed_count, req_ts.size());
  EXPECT_EQ(final_summary.unique_decoded_count, std::size_t{4});

  for (std::size_t i = 0; i < req_ts.size(); ++i) {
    ASSERT_TRUE(results[i].has_value());
    EXPECT_EQ(results[i]->request_index, i);
    EXPECT_EQ(results[i]->requested_pts, req_ts[i]);
    ASSERT_TRUE(results[i]->frame.has_value());
    EXPECT_EQ(results[i]->frame.value().width, 160U);
    EXPECT_EQ(results[i]->frame.value().height, 90U);
    EXPECT_EQ(results[i]->frame.value().pixels.size(), std::size_t{160U * 90U * 4U});
  }
  // 去重项像素完全一致：-100ms 与 0ms 相同，两个 500ms 相同。
  EXPECT_TRUE(results[0]->frame.value().pixels == results[2]->frame.value().pixels);
  EXPECT_TRUE(results[4]->frame.value().pixels == results[5]->frame.value().pixels);

  // 取消与恢复验证：发起一批长列表，立即 cancel_batch，仍保证恰好回调一次 finish，随后单帧 grab 正常。
  std::vector<std::chrono::nanoseconds> long_ts;
  for (int i = 0; i < 20; ++i) {
    long_ts.push_back(std::chrono::milliseconds(i * 500));
  }
  std::size_t cancel_finish_count = 0;
  yacut::editor::GrabBatchSummary cancel_summary{};
  ASSERT_TRUE(editor.grabber()
                  .grab_batch_async(
                      long_ts,
                      [](yacut::editor::GrabBatchItem) {},
                      [&](const yacut::editor::GrabBatchSummary& s) {
                        std::lock_guard<std::mutex> lock(cb_mtx);
                        ++cancel_finish_count;
                        cancel_summary = s;
                      },
                      gopts)
                  .ok());
  ASSERT_TRUE(editor.grabber().cancel_batch().ok());
  ASSERT_TRUE(editor.grabber().wait_batch().ok());
  EXPECT_EQ(cancel_finish_count, std::size_t{1});
  EXPECT_TRUE(cancel_summary.status.ok() ||
              cancel_summary.status.error() == ErrorCode::cancelled);
  EXPECT_FALSE(editor.grabber().batch_running());

  // 取消后可继续正常同步抓帧。
  auto after_cancel = editor.grabber().grab(std::chrono::milliseconds(1000), gopts);
  ASSERT_TRUE(after_cancel.has_value());
  EXPECT_EQ(after_cancel.value().width, 160U);

  ASSERT_TRUE(editor.release_resources().ok());
}

TEST(YACutGrabber, WaitBatchAndRestartFromFinishReturnInvalidArgumentWithoutDeadlock) {
  auto opener = std::make_shared<FileAssetOpener>();
  EditorConfig ed_cfg;
  ed_cfg.resource_root = data_path("media-720p").string();
  ed_cfg.asset_opener = opener;
  auto created = YACutEditor::create(ed_cfg);
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();

  const std::string draft =
      R"({"version":2,"canvas":{"width":640,"height":360},"assets":{"a1":"BigBuckBunny-720p.mp4"},"tracks":[{"id":"v1","kind":"video","clips":[{"id":"c1","asset":"a1","start_ms":0,"source_in_ms":0,"source_out_ms":10000}]}]})";
  ASSERT_TRUE(editor.load(draft).ok());
  ASSERT_TRUE(editor.attach_grabber().ok());

  GrabOptions gopts;
  gopts.width = 160;
  gopts.height = 90;

  std::atomic<bool> finish_called{false};
  std::atomic<int> wait_error{static_cast<int>(ErrorCode::none)};
  std::atomic<int> restart_error{static_cast<int>(ErrorCode::none)};

  ASSERT_TRUE(editor.grabber()
                  .grab_batch_async(
                      {std::chrono::milliseconds(0)},
                      [](yacut::editor::GrabBatchItem) {},
                      [&](const yacut::editor::GrabBatchSummary&) {
                        // 在 on_finish 内等待自身必须返回错误，而不是 join 当前线程。
                        wait_error.store(static_cast<int>(editor.grabber().wait_batch().error()),
                                         std::memory_order_release);
                        // 在 on_finish 内再次启动批次同样应被拒绝。
                        restart_error.store(
                            static_cast<int>(editor.grabber()
                                                 .grab_batch_async(
                                                     {std::chrono::milliseconds(0)},
                                                     [](yacut::editor::GrabBatchItem) {},
                                                     [](const yacut::editor::GrabBatchSummary&) {},
                                                     gopts)
                                                 .error()),
                            std::memory_order_release);
                        finish_called.store(true, std::memory_order_release);
                      },
                      gopts)
                  .ok());

  ASSERT_TRUE(editor.grabber().wait_batch().ok());
  EXPECT_TRUE(finish_called.load(std::memory_order_acquire));
  EXPECT_EQ(wait_error.load(std::memory_order_acquire),
            static_cast<int>(ErrorCode::invalid_argument));
  EXPECT_EQ(restart_error.load(std::memory_order_acquire),
            static_cast<int>(ErrorCode::invalid_argument));
  EXPECT_FALSE(editor.grabber().batch_running());

  ASSERT_TRUE(editor.release_resources().ok());
}

TEST(MediaExtract, ExtractsMultiChannel51WavExtensibleAndUsesBackendRegistry) {
  TempDir dir("extract_51_backends");
  const std::string src_av = data_path("media-720p/BigBuckBunny-720p-av.mp4").string();

  yacut::core::BackendRegistry backends;
#if defined(_WIN32)
  ASSERT_TRUE(yacut::platform::windows::register_windows_backends(backends).ok());
#endif

  // 1) 提取 5.1 WAVEFORMATEXTENSIBLE WAV，校验 probe_media 保留 ChannelLayout::surround_5_1()。
  const std::filesystem::path wav_51 = dir.path / "extract_51.wav";
  ExtractAudioOptions wav_opts;
  wav_opts.format = AudioExtractFormat::wav_pcm_s16le;
  wav_opts.sample_rate = 48000;
  wav_opts.channel_count = 6;
  wav_opts.channel_layout = yacut::core::ChannelLayout::surround_5_1();
  wav_opts.backends = &backends;
  wav_opts.start = std::chrono::milliseconds(0);
  wav_opts.end = std::chrono::milliseconds(800);
  ASSERT_TRUE(extract_audio(src_av, wav_51.string(), wav_opts).ok());

  const auto p_wav = probe_media(wav_51.string());
  ASSERT_TRUE(p_wav.has_value());
  ASSERT_TRUE(p_wav.value().has_audio());
  EXPECT_EQ(p_wav.value().audio->sample_rate, 48000U);
  EXPECT_EQ(p_wav.value().audio->channel_count, 6U);
  EXPECT_EQ(p_wav.value().audio->channel_layout, yacut::core::ChannelLayout::surround_5_1());

  // 2) 使用平台注册表提取 M4A (AAC) 并校验探针结果与声道布局。
  const std::filesystem::path m4a_out = dir.path / "extract_mf.m4a";
  ExtractAudioOptions m4a_opts;
  m4a_opts.format = AudioExtractFormat::m4a_aac;
  m4a_opts.sample_rate = 48000;
  m4a_opts.channel_count = 2;
  m4a_opts.channel_layout = yacut::core::ChannelLayout::stereo();
  m4a_opts.backends = &backends;
  m4a_opts.start = std::chrono::milliseconds(0);
  m4a_opts.end = std::chrono::milliseconds(800);
  ASSERT_TRUE(extract_audio(src_av, m4a_out.string(), m4a_opts).ok());

  const auto p_m4a = probe_media(m4a_out.string());
  ASSERT_TRUE(p_m4a.has_value());
  ASSERT_TRUE(p_m4a.value().has_audio());
  EXPECT_EQ(p_m4a.value().audio->codec_name, std::string("aac"));
  EXPECT_EQ(p_m4a.value().audio->channel_count, 2U);
  EXPECT_EQ(p_m4a.value().audio->channel_layout, yacut::core::ChannelLayout::stereo());
}
