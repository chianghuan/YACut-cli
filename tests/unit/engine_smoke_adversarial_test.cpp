// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "yacut/config.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/present_geometry.hpp"
#include "yacut/core/runtime/rational_fps.hpp"
#include "yacut/core/runtime/effect_params.hpp"
#include "yacut/core/runtime/transport.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/exporter.hpp"
#include "yacut/editor/grabber.hpp"
#include "yacut/editor/media_extract.hpp"
#include "yacut/editor/media_grabber.hpp"
#include "yacut/editor/player.hpp"
#if defined(_WIN32) && YACUT_HAS_WIN32_DESKTOP_WINDOW
#include "yacut/platform/windows/win32_surface.hpp"
#endif
#include "support/engine_stress_harness.hpp"
#include "support/test_framework.hpp"

namespace {

using namespace std::chrono_literals;
using yacut::core::EffectParams;
using yacut::core::ErrorCode;
using yacut::core::FillMode;
using yacut::core::LayerTransform;
using yacut::core::RationalFps;
using yacut::core::Status;
using yacut::core::TransportState;
using yacut::editor::AudioExtractFormat;
using yacut::editor::ContactSheetOptions;
using yacut::editor::EditorTarget;
using yacut::editor::ExportConfig;
using yacut::editor::ExportSnapshot;
using yacut::editor::ExportState;
using yacut::editor::ExtractAudioOptions;
using yacut::editor::GrabberConfig;
using yacut::editor::GrabOptions;
using yacut::editor::GrabSaveOptions;
using yacut::editor::GrabTolerance;
using yacut::editor::KeyframeFilterOptions;
using yacut::editor::MediaContactSheetOptions;
using yacut::editor::MediaGrabSaveOptions;
using yacut::editor::MediaGrabber;
using yacut::editor::PlayerConfig;
using yacut::editor::PrepareOptions;
using yacut::editor::ResolutionPreset;
using yacut::editor::ScrubAccuracy;
using yacut::editor::ScrubOptions;
using yacut::editor::YACutEditor;
using yacut::hal::EncoderSpeedPreset;
using yacut::hal::ImageEncodeFormat;
using yacut::hal::VideoQualityPreset;
using yacut::test::stress::DraftBundle;
using yacut::test::stress::ObservingMetricsSink;
using yacut::test::stress::ObservingSurface;
using yacut::test::stress::StressAssetOpener;
using yacut::test::stress::StressSession;
using yacut::test::stress::TempDirGuard;
using yacut::test::stress::ThreadedFakeAudioOutput;
using yacut::test::stress::find_tests_data_dir;
using yacut::test::stress::make_editor;
using yacut::test::stress::make_rich_multiclip_draft;
using yacut::test::stress::make_short_av_draft;

constexpr std::string_view kEmptyZeroDurationDraft = R"json({
  "version": 1,
  "canvas": {"width": 640, "height": 360},
  "tracks": []
})json";

bool file_non_empty(const std::filesystem::path& p) {
  std::error_code ec;
  return std::filesystem::exists(p, ec) && !ec && std::filesystem::file_size(p, ec) > 0U && !ec;
}

ExportConfig fast_export_cfg(const std::filesystem::path& out_path,
                             std::chrono::nanoseconds export_in = 0ms,
                             std::chrono::nanoseconds export_out = 500ms) {
  ExportConfig cfg;
  cfg.output_path = out_path.string();
  cfg.container.format = "mp4";
  cfg.video.enabled = true;
  cfg.video.speed_preset = EncoderSpeedPreset::fast;
  cfg.video.rate_control.quality_preset = VideoQualityPreset::low;
  cfg.audio.enabled = true;
  cfg.export_in = export_in;
  cfg.export_out = export_out;
  return cfg;
}

}  // namespace

// ============================================================================
// 1. 播放期 + 后台 clone 导出期高频发布 EffectParams 快照（测试版本发布零竞态）
// ============================================================================
TEST(EngineSmokeAdversarial, EffectParamsLiveMutationDuringPlaybackAndExport) {
  StressSession session("EngineSmokeAdversarial.EffectParamsLiveMutationDuringPlaybackAndExport",
                        30s, 501);
  const DraftBundle rich = make_rich_multiclip_draft();
  ASSERT_TRUE(rich.valid());
  TempDirGuard tmp("adv_effect_params");

  auto opener = std::make_shared<StressAssetOpener>();
  auto created = make_editor(rich.resource_root, opener, /*prefer_gpu=*/false);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<YACutEditor> editor = std::move(created.value());
  ASSERT_TRUE(editor->load(rich.json).ok());

  auto cloned_res = editor->clone();
  ASSERT_TRUE(cloned_res.has_value());
  std::unique_ptr<YACutEditor> export_clone = std::move(cloned_res.value());

  auto surface = std::make_shared<ObservingSurface>();
  auto audio = std::make_shared<ThreadedFakeAudioOutput>();
  std::weak_ptr<ObservingSurface> weak_surf = surface;
  session.add_dumper("surface", [weak_surf]() {
    if (auto s = weak_surf.lock()) {
      return s->summary();
    }
    return std::string("<expired>");
  });

  session.step("attach_player_and_start_clone_export");
  ASSERT_TRUE(editor->attach_surface(surface, audio).ok());
  ASSERT_TRUE(editor->player().play().ok());

  const std::filesystem::path out_mp4 = tmp.path() / "effect_params.mp4";
  std::atomic<bool> export_ok{false};
  std::thread export_thread([&]() {
    auto cfg = fast_export_cfg(out_mp4, 0ms, 900ms);
    if (!export_clone->attach_exporter(cfg).ok()) {
      return;
    }
    if (!export_clone->exporter().start().ok()) {
      return;
    }
    const Status wait_st = export_clone->exporter().wait();
    if (wait_st.ok() && export_clone->exporter().snapshot().state == ExportState::completed) {
      export_ok.store(true, std::memory_order_release);
    }
  });

  session.step("publish_60_effect_params_versions_while_playing_and_seeking");
  for (int i = 0; i < 60; ++i) {
    if (i % 7 == 0) {
      editor->effect_params().publish(nullptr);
    } else {
      auto params = std::make_shared<EffectParams>();
      const double scale = 0.5 + 0.02 * static_cast<double>(i % 25);
      params->set(1, 1, LayerTransform{scale, scale, static_cast<double>(i % 40), 0.0});
      params->set(1, 2, LayerTransform{1.0, 1.0, -static_cast<double>(i % 30), 10.0});
      editor->effect_params().publish(std::move(params));
    }
    if (i == 20) {
      ASSERT_TRUE(editor->player().seek(1500ms).ok());
    } else if (i == 40) {
      ASSERT_TRUE(editor->player().seek(3500ms).ok());
    }
    std::this_thread::sleep_for(4ms);
  }

  export_thread.join();
  EXPECT_TRUE(export_ok.load(std::memory_order_acquire));
  EXPECT_TRUE(file_non_empty(out_mp4));
  EXPECT_TRUE(surface->presented() > 0U);
  EXPECT_EQ(audio->bad_samples(), 0U);

  session.step("shutdown_editors");
  ASSERT_TRUE(editor->release_resources().ok());
  export_clone.reset();
  editor.reset();
  session.clear_dumpers();
}

// ============================================================================
// 2. 播尾循环回卷（duration - 40ms）、精确 EOS 复播与空草稿（duration == 0）边界
// ============================================================================
TEST(EngineSmokeAdversarial, PlayerLoopBoundarySeekNearEndAndEmptyDraft) {
  StressSession session("EngineSmokeAdversarial.PlayerLoopBoundarySeekNearEndAndEmptyDraft",
                        30s, 502);
  const DraftBundle short_av = make_short_av_draft(1000);
  ASSERT_TRUE(short_av.valid());
  TempDirGuard tmp("adv_empty_boundary");

  auto opener = std::make_shared<StressAssetOpener>();
  auto created = make_editor(short_av.resource_root, opener, /*prefer_gpu=*/false);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<YACutEditor> editor = std::move(created.value());
  ASSERT_TRUE(editor->load(short_av.json).ok());

  auto surface = std::make_shared<ObservingSurface>();
  auto audio = std::make_shared<ThreadedFakeAudioOutput>();
  ASSERT_TRUE(editor->attach_surface(surface, audio).ok());

  session.step("loop_wrap_around_from_duration_minus_40ms");
  ASSERT_TRUE(editor->player().set_loop(true).ok());
  ASSERT_TRUE(editor->player().seek(960ms).ok());
  const std::size_t before_loop = surface->presented();
  ASSERT_TRUE(editor->player().play().ok());
  ASSERT_TRUE(surface->wait_for_frames(before_loop + 6U, 3000ms));
  EXPECT_EQ(editor->player().snapshot().state, TransportState::playing);
  ASSERT_TRUE(editor->player().pause().ok());

  session.step("seek_exact_duration_and_replay_loop_off");
  ASSERT_TRUE(editor->player().set_loop(false).ok());
  ASSERT_TRUE(editor->player().seek(1000ms).ok());
  ASSERT_TRUE(editor->player().play().ok());
  std::this_thread::sleep_for(120ms);
  ASSERT_TRUE(editor->player().stop().ok());

  session.step("load_empty_zero_duration_draft_and_verify_safe_rejection");
  ASSERT_TRUE(editor->load(kEmptyZeroDurationDraft).ok());
  EXPECT_EQ(editor->duration(), 0ns);
  EXPECT_FALSE(editor->player().play().ok());
  EXPECT_FALSE(editor->player().seek(100ms).ok());
  EXPECT_FALSE(editor->player().begin_scrub().ok());
  EXPECT_FALSE(editor->player().scrub_to(0ms).ok());

  session.step("retarget_empty_draft_to_grabber_and_exporter");
  ASSERT_TRUE(editor->retarget_to_grabber().ok());
  auto grabbed = editor->grabber().grab(0ms);
  // 空时间线允许返回黑帧或明确错误，绝不得崩溃/挂死。
  (void)grabbed;

  const std::filesystem::path empty_out = tmp.path() / "empty.mp4";
  const Status exp_ret = editor->retarget_to_exporter(fast_export_cfg(empty_out, 0ms, 0ms));
  if (exp_ret.ok()) {
    const Status st = editor->exporter().start();
    if (st.ok()) {
      (void)editor->exporter().wait();
    }
  }

  session.step("reload_valid_draft_after_empty_and_resume_playback");
  ASSERT_TRUE(editor->detach_target().ok());
  ASSERT_TRUE(editor->load(short_av.json).ok());
  ASSERT_TRUE(editor->attach_surface(surface, audio).ok());
  const std::size_t before_recover = surface->presented();
  ASSERT_TRUE(editor->player().play().ok());
  ASSERT_TRUE(surface->wait_for_frames(before_recover + 3U, 3000ms));
  ASSERT_TRUE(editor->player().stop().ok());
  EXPECT_EQ(audio->bad_samples(), 0U);

  ASSERT_TRUE(editor->release_resources().ok());
  session.clear_dumpers();
}

// ============================================================================
// 3. 多 FPS（24/30/60/29.97）与 FillMode 轮换 + 跨线程高频轮询 exporter.snapshot()
// ============================================================================
TEST(EngineSmokeAdversarial, RetargetFpsAndFillModeCarouselWithCrossThreadSnapshotPolling) {
  StressSession session(
      "EngineSmokeAdversarial.RetargetFpsAndFillModeCarouselWithCrossThreadSnapshotPolling",
      35s, 503);
  const DraftBundle short_av = make_short_av_draft(1200);
  ASSERT_TRUE(short_av.valid());
  TempDirGuard tmp("adv_fps_fill");

  auto opener = std::make_shared<StressAssetOpener>();
  auto created = make_editor(short_av.resource_root, opener, /*prefer_gpu=*/false);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<YACutEditor> editor = std::move(created.value());
  ASSERT_TRUE(editor->load(short_av.json).ok());

  auto surface = std::make_shared<ObservingSurface>();
  const std::array<RationalFps, 4> fps_list{
      RationalFps{24, 1}, RationalFps{30, 1}, RationalFps{60, 1}, RationalFps{30000, 1001}};
  const std::array<FillMode, 3> fill_modes{
      FillMode::aspect_fit, FillMode::aspect_fill, FillMode::stretch};

  for (std::size_t i = 0; i < fps_list.size(); ++i) {
    session.step("round_" + std::to_string(i) + "_player_fps_" +
                 std::to_string(fps_list[i].num));
    PlayerConfig pcfg;
    pcfg.fps = fps_list[i];
    pcfg.fill_mode = fill_modes[i % fill_modes.size()];
    ASSERT_TRUE(editor->retarget_to_player(surface, nullptr, pcfg).ok());
    ASSERT_TRUE(editor->player().seek(std::chrono::milliseconds{0}).ok());
    const std::size_t before = surface->presented();
    ASSERT_TRUE(editor->player().play().ok());
    ASSERT_TRUE(surface->wait_for_frames(before + 3U, 3000ms));
    ASSERT_TRUE(editor->player().pause().ok());

    session.step("round_" + std::to_string(i) + "_exporter_with_cross_thread_snapshot_poll");
    const std::filesystem::path out_mp4 = tmp.path() / ("fps_" + std::to_string(i) + ".mp4");
    auto ecfg = fast_export_cfg(out_mp4, 0ms, 500ms);
    ecfg.video.fps = fps_list[i];
    ecfg.video.fill_mode = fill_modes[(i + 1U) % fill_modes.size()];
    if (i == 1U) {
      ecfg.video.width = 192;
      ecfg.video.height = 108;
    }
    ASSERT_TRUE(editor->retarget_to_exporter(ecfg).ok());
    ASSERT_TRUE(editor->exporter().start().ok());

    std::atomic<bool> stop_poll{false};
    std::atomic<std::size_t> poll_count{0U};
    std::atomic<bool> bad_progress{false};
    std::thread poller([&]() {
      while (!stop_poll.load(std::memory_order_acquire)) {
        const ExportSnapshot snap = editor->exporter().snapshot();
        if (snap.progress < -0.001 || snap.progress > 1.001) {
          bad_progress.store(true, std::memory_order_relaxed);
        }
        poll_count.fetch_add(1U, std::memory_order_relaxed);
        std::this_thread::yield();
      }
    });
    struct PollerGuard {
      std::atomic<bool>& stop;
      std::thread& t;
      ~PollerGuard() {
        stop.store(true, std::memory_order_release);
        if (t.joinable()) {
          t.join();
        }
      }
    } poller_guard{stop_poll, poller};

    if (i == 2U) {
      std::this_thread::sleep_for(15ms);
      const Status cancel_st = editor->exporter().cancel();
      EXPECT_TRUE(cancel_st.ok() || cancel_st.error() == ErrorCode::cancelled);
      (void)editor->exporter().wait();
    } else {
      ASSERT_TRUE(editor->exporter().wait().ok());
      EXPECT_EQ(editor->exporter().snapshot().state, ExportState::completed);
      EXPECT_TRUE(file_non_empty(out_mp4));
    }

    stop_poll.store(true, std::memory_order_release);
    poller.join();
    EXPECT_FALSE(bad_progress.load(std::memory_order_relaxed));
    EXPECT_TRUE(poll_count.load(std::memory_order_relaxed) > 0U);

    session.step("round_" + std::to_string(i) + "_grabber");
    ASSERT_TRUE(editor->retarget_to_grabber().ok());
    GrabOptions gopts;
    gopts.fill_mode = fill_modes[(i + 2U) % fill_modes.size()];
    auto grabbed = editor->grabber().grab(250ms, gopts);
    ASSERT_TRUE(grabbed.has_value());
    EXPECT_FALSE(grabbed.value().pixels.empty());
  }

  ASSERT_TRUE(editor->release_resources().ok());
  session.clear_dumpers();
}

// ============================================================================
// 4. MediaExtract（音频/关键帧/拼图/单帧）与活跃 Editor 播放+导出同源并发读写
// ============================================================================
TEST(EngineSmokeAdversarial, MediaExtractConcurrentWithActiveEditorPlaybackAndExport) {
  StressSession session(
      "EngineSmokeAdversarial.MediaExtractConcurrentWithActiveEditorPlaybackAndExport", 35s, 504);
  const std::filesystem::path data_dir = find_tests_data_dir();
  ASSERT_FALSE(data_dir.empty());
  const std::filesystem::path clip_c = data_dir / "media/clip-c.mp4";
  ASSERT_TRUE(std::filesystem::exists(clip_c));

  const DraftBundle short_av = make_short_av_draft(1500);
  ASSERT_TRUE(short_av.valid());
  TempDirGuard tmp("adv_extract_concurrent");

  auto opener = std::make_shared<StressAssetOpener>();
  auto created = make_editor(short_av.resource_root, opener, /*prefer_gpu=*/false);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<YACutEditor> editor = std::move(created.value());
  ASSERT_TRUE(editor->load(short_av.json).ok());

  auto surface = std::make_shared<ObservingSurface>();
  auto audio = std::make_shared<ThreadedFakeAudioOutput>();
  ASSERT_TRUE(editor->attach_surface(surface, audio).ok());
  ASSERT_TRUE(editor->player().set_loop(true).ok());
  ASSERT_TRUE(editor->player().play().ok());

  session.step("spawn_3_concurrent_media_extract_threads");
  std::atomic<int> failures{0};

  std::thread t_audio([&]() {
    ExtractAudioOptions wav_opts;
    wav_opts.format = AudioExtractFormat::wav_pcm_s16le;
    wav_opts.sample_rate = 16000;
    wav_opts.channel_count = 1;
    wav_opts.start = 0ms;
    wav_opts.end = 1000ms;
    const std::filesystem::path wav_out = tmp.path() / "out.wav";
    const Status st_wav = yacut::editor::extract_audio(clip_c.string(), wav_out.string(), wav_opts);
    if (!st_wav.ok() || !file_non_empty(wav_out)) {
      session.step("FAIL extract_audio(wav) err=" + std::to_string(static_cast<int>(st_wav.error())));
      failures.fetch_add(1, std::memory_order_relaxed);
    }

    ExtractAudioOptions m4a_opts;
    m4a_opts.format = AudioExtractFormat::m4a_aac;
    m4a_opts.sample_rate = 48000;
    m4a_opts.channel_count = 2;
    m4a_opts.start = 200ms;
    m4a_opts.end = 1200ms;
    const std::filesystem::path m4a_out = tmp.path() / "out.m4a";
    const Status st_m4a = yacut::editor::extract_audio(clip_c.string(), m4a_out.string(), m4a_opts);
    if (!st_m4a.ok() || !file_non_empty(m4a_out)) {
      session.step("FAIL extract_audio(m4a) err=" + std::to_string(static_cast<int>(st_m4a.error())));
      failures.fetch_add(1, std::memory_order_relaxed);
    }
  });

  std::thread t_frames([&]() {
    MediaGrabber grabber(clip_c.string());
    if (!grabber.valid()) {
      session.step("FAIL MediaGrabber::open(t_frames) err=" +
                   std::to_string(static_cast<int>(grabber.status().error())));
      failures.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    MediaGrabSaveOptions save_opts;
    save_opts.format = ImageEncodeFormat::png;
    const std::filesystem::path f_exact = tmp.path() / "exact.png";
    const std::filesystem::path f_kf = tmp.path() / "kf.png";
    const Status st_exact = grabber.save(400ms, f_exact.string(), save_opts);
    if (!st_exact.ok() || !file_non_empty(f_exact)) {
      session.step("FAIL MediaGrabber::save(exact) err=" +
                   std::to_string(static_cast<int>(st_exact.error())));
      failures.fetch_add(1, std::memory_order_relaxed);
    }
    MediaGrabSaveOptions kf_save_opts = save_opts;
    kf_save_opts.grab.tolerance = GrabTolerance::nearest_keyframe();
    const Status st_kf = grabber.save(900ms, f_kf.string(), kf_save_opts);
    if (!st_kf.ok() || !file_non_empty(f_kf)) {
      session.step("FAIL MediaGrabber::save(kf) err=" +
                   std::to_string(static_cast<int>(st_kf.error())));
      failures.fetch_add(1, std::memory_order_relaxed);
    }
    KeyframeFilterOptions kf_filter;
    kf_filter.max_frames = 4;
    kf_filter.min_interval = 200ms;
    MediaGrabSaveOptions kf_img_opts;
    kf_img_opts.format = ImageEncodeFormat::jpeg;
    auto kfs = grabber.save_keyframes((tmp.path() / "kfs").string(), "kf_", kf_filter, kf_img_opts);
    if (!kfs.has_value() || kfs.value().empty()) {
      session.step("FAIL MediaGrabber::save_keyframes err=" +
                   std::to_string(kfs.has_value() ? 0 : static_cast<int>(kfs.error())));
      failures.fetch_add(1, std::memory_order_relaxed);
    }
  });

  std::thread t_sheet([&]() {
    MediaGrabber grabber(clip_c.string());
    if (!grabber.valid()) {
      session.step("FAIL MediaGrabber::open(t_sheet) err=" +
                   std::to_string(static_cast<int>(grabber.status().error())));
      failures.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    MediaContactSheetOptions sheet_opts;
    sheet_opts.columns = 2;
    sheet_opts.rows = 2;
    sheet_opts.cell_width = 120;
    sheet_opts.format = ImageEncodeFormat::jpeg;
    sheet_opts.tolerance = GrabTolerance::nearest_keyframe();
    const std::filesystem::path sheet_out = tmp.path() / "sheet.jpg";
    const Status st_sheet = grabber.save_contact_sheet(sheet_out.string(), sheet_opts);
    if (!st_sheet.ok() || !file_non_empty(sheet_out)) {
      session.step("FAIL MediaGrabber::save_contact_sheet err=" +
                   std::to_string(static_cast<int>(st_sheet.error())));
      failures.fetch_add(1, std::memory_order_relaxed);
    }
  });

  // 同时主线程反复 seek / pause / play 保持 Editor 高活跃。
  for (int i = 0; i < 6; ++i) {
    ASSERT_TRUE(editor->player().seek(std::chrono::milliseconds{i * 200}).ok());
    std::this_thread::sleep_for(35ms);
  }

  t_audio.join();
  t_frames.join();
  t_sheet.join();

  EXPECT_EQ(failures.load(std::memory_order_relaxed), 0);
  EXPECT_TRUE(surface->wait_for_frames(1U, 3000ms));
  EXPECT_TRUE(surface->presented() > 0U);
  EXPECT_EQ(audio->bad_samples(), 0U);

  ASSERT_TRUE(editor->release_resources().ok());
  session.clear_dumpers();
}

// ============================================================================
// 5. Win32 窗口在 Vulkan 活跃播放中途突然关闭（WM_CLOSE）+ 宿主继续停机/拆解不死锁不 UAF
// ============================================================================
TEST(EngineSmokeAdversarial, Win32WindowAbruptCloseMidVulkanPlayback) {
  StressSession session("EngineSmokeAdversarial.Win32WindowAbruptCloseMidVulkanPlayback", 30s,
                        505);
#if defined(_WIN32) && YACUT_HAS_WIN32_DESKTOP_WINDOW
  using yacut::platform::windows::DesktopSurfaceConfig;
  using yacut::platform::windows::DesktopVideoSurface;

  const DraftBundle short_av = make_short_av_draft(1500);
  ASSERT_TRUE(short_av.valid());

  for (int cycle = 0; cycle < 3; ++cycle) {
    session.step("cycle_" + std::to_string(cycle) + "_create_ui_window");
    std::mutex ready_mtx;
    std::condition_variable ready_cv;
    bool ui_ready = false;
    bool create_ok = false;
    std::shared_ptr<DesktopVideoSurface> ui_surface;
    std::atomic<int> loop_rc{-1};

    std::thread ui_thread([&]() {
      DesktopSurfaceConfig cfg;
      cfg.width = 192;
      cfg.height = 128;
      cfg.title = L"YACut Abrupt Close Test";
      cfg.prefer_vulkan = true;
      cfg.initially_visible = false;
      auto surf = std::make_shared<DesktopVideoSurface>(std::move(cfg));
      const bool ok = surf->create().ok();
      {
        std::lock_guard<std::mutex> lock(ready_mtx);
        create_ok = ok;
        if (ok) {
          ui_surface = surf;
        }
        ui_ready = true;
      }
      ready_cv.notify_all();
      if (!ok) {
        return;
      }
      // 保留裸引用只为调用 run_message_loop，主所有权转交宿主线程。
      DesktopVideoSurface* raw_surf = surf.get();
      surf.reset();
      loop_rc.store(raw_surf->run_message_loop(), std::memory_order_release);
    });

    std::shared_ptr<DesktopVideoSurface> host_surface;
    {
      std::unique_lock<std::mutex> lock(ready_mtx);
      ASSERT_TRUE(ready_cv.wait_for(lock, 5s, [&]() { return ui_ready; }));
      ASSERT_TRUE(create_ok);
      host_surface = std::move(ui_surface);
    }

    auto opener = std::make_shared<StressAssetOpener>();
    auto created = make_editor(short_av.resource_root, opener, /*prefer_gpu=*/true);
    ASSERT_TRUE(created.has_value());
    std::unique_ptr<YACutEditor> editor = std::move(created.value());
    ASSERT_TRUE(editor->load(short_av.json).ok());

    auto audio = std::make_shared<ThreadedFakeAudioOutput>();
    ASSERT_TRUE(editor->attach_surface(host_surface, audio).ok());
    ASSERT_TRUE(editor->player().set_loop(true).ok());
    ASSERT_TRUE(editor->player().play().ok());

    // 等至少 1 帧上屏后切换 fill_mode，随即在活跃播放中直接关闭窗口！
    const auto wait_deadline = std::chrono::steady_clock::now() + 2s;
    while (host_surface->presented() == 0U && std::chrono::steady_clock::now() < wait_deadline) {
      std::this_thread::sleep_for(10ms);
    }
    host_surface->set_fill_mode(FillMode::aspect_fill);
    EXPECT_EQ(host_surface->fill_mode(), FillMode::aspect_fill);

    session.step("cycle_" + std::to_string(cycle) + "_abrupt_window_close_mid_playback");
    host_surface->close();

    // 窗口已关闭后宿主仍执行 seek / stop / detach，验证绝不死锁或崩溃。
    std::this_thread::sleep_for(60ms);
    (void)editor->player().seek(400ms);
    (void)editor->player().stop();
    ASSERT_TRUE(editor->detach_surface().ok());
    EXPECT_EQ(audio->bad_samples(), 0U);

    editor.reset();
    ui_thread.join();
    EXPECT_EQ(loop_rc.load(std::memory_order_acquire), 0);
    host_surface.reset();
  }
#else
  session.step("skip_non_win32_desktop_window");
#endif
  session.clear_dumpers();
}

// ============================================================================
// 6. 重型混合对抗随机压测：3 线程外部互斥锁控制面 + EffectParams + Retarget + Export Cancel + Clone
// ============================================================================
TEST(EngineSmokeAdversarial, MixedMultiThreadControlPlaneRetargetAndCloneFuzz) {
  StressSession session("EngineSmokeAdversarial.MixedMultiThreadControlPlaneRetargetAndCloneFuzz",
                        45s, 506);
  const DraftBundle rich = make_rich_multiclip_draft();
  const DraftBundle short_av = make_short_av_draft(1200);
  ASSERT_TRUE(rich.valid());
  ASSERT_TRUE(short_av.valid());
  TempDirGuard tmp("adv_mixed_fuzz");

  auto opener = std::make_shared<StressAssetOpener>();
  auto created = make_editor(rich.resource_root, opener, /*prefer_gpu=*/false, 2000ms, 2000ms, 3);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<YACutEditor> editor = std::move(created.value());
  auto sink = std::make_shared<ObservingMetricsSink>();
  editor->set_metrics(std::make_shared<yacut::core::Metrics>(sink));
  ASSERT_TRUE(editor->load(rich.json).ok());

  auto surface = std::make_shared<ObservingSurface>();
  auto audio = std::make_shared<ThreadedFakeAudioOutput>();
  ASSERT_TRUE(editor->attach_surface(surface, audio).ok());

  std::mutex editor_mtx;
  std::atomic<int> unexpected_errors{0};
  std::atomic<int> export_seq{0};
  const std::uint64_t seed = session.seed();

  auto worker = [&](int worker_id) {
    std::mt19937_64 rng(seed ^ (static_cast<std::uint64_t>(worker_id + 1) * 0xBF58476D1CE4E5B9ULL));
    for (int step = 0; step < 24; ++step) {
      const int op = static_cast<int>(rng() % 11ULL);
      std::unique_ptr<YACutEditor> detached_clone;
      {
        std::lock_guard<std::mutex> lock(editor_mtx);
        const EditorTarget tgt = editor->current_target();
        session.step("w" + std::to_string(worker_id) + ".s" + std::to_string(step) + " op=" +
                     std::to_string(op) + " tgt=" + std::to_string(static_cast<int>(tgt)));

        if (op == 0 && tgt == EditorTarget::player) {
          (void)editor->player().play();
        } else if (op == 1 && tgt == EditorTarget::player) {
          (void)editor->player().pause();
        } else if (op == 2 && tgt == EditorTarget::player) {
          const auto ts = std::chrono::milliseconds{static_cast<std::int64_t>(rng() % 5200ULL)};
          (void)editor->player().seek(ts);
        } else if (op == 3 && tgt == EditorTarget::player) {
          (void)editor->player().begin_scrub();
          for (int k = 0; k < 4; ++k) {
            const auto ts = std::chrono::milliseconds{static_cast<std::int64_t>(rng() % 4800ULL)};
            (void)editor->player().scrub_to(ts, ScrubOptions{ScrubAccuracy::auto_velocity});
          }
          (void)editor->player().end_scrub();
        } else if (op == 4 && tgt == EditorTarget::player) {
          (void)editor->player().prepare(PrepareOptions{
              std::chrono::milliseconds{static_cast<std::int64_t>(rng() % 4000ULL)}, false});
        } else if (op == 5) {
          auto params = std::make_shared<EffectParams>();
          params->set(1, 1, LayerTransform{0.8 + 0.05 * static_cast<double>(step % 6), 1.0, 0, 0});
          editor->effect_params().publish(std::move(params));
        } else if (op == 6) {
          if (editor->retarget_to_grabber().ok()) {
            const auto ts = std::chrono::milliseconds{static_cast<std::int64_t>(rng() % 1200ULL)};
            auto g = editor->grabber().grab(ts);
            if (!g.has_value()) {
              unexpected_errors.fetch_add(1, std::memory_order_relaxed);
            }
          }
        } else if (op == 7) {
          const int id = export_seq.fetch_add(1, std::memory_order_relaxed);
          const auto out = tmp.path() / ("fuzz_" + std::to_string(id) + ".mp4");
          if (editor->retarget_to_exporter(fast_export_cfg(out, 0ms, 400ms)).ok()) {
            if (editor->exporter().start().ok()) {
              (void)editor->exporter().cancel();
              (void)editor->exporter().wait();
            }
          }
        } else if (op == 8) {
          if (!editor->retarget_to_player(surface, audio).ok()) {
            unexpected_errors.fetch_add(1, std::memory_order_relaxed);
          }
        } else if (op == 9) {
          auto cl = editor->clone();
          if (cl.has_value()) {
            detached_clone = std::move(cl.value());
          } else {
            unexpected_errors.fetch_add(1, std::memory_order_relaxed);
          }
        } else {
          // 切到暂停态重载草稿
          if (tgt == EditorTarget::player) {
            (void)editor->player().stop();
          }
          const std::string& next_json = (step % 2 == 0) ? short_av.json : rich.json;
          if (!editor->load(next_json).ok()) {
            unexpected_errors.fetch_add(1, std::memory_order_relaxed);
          }
        }
      }
      // 锁外独立驱使 clone 抽帧再销毁，放大多线程交叉压力。
      if (detached_clone != nullptr) {
        if (detached_clone->attach_grabber().ok()) {
          (void)detached_clone->grabber().grab(200ms);
        }
        detached_clone.reset();
      }
      std::this_thread::sleep_for(std::chrono::milliseconds{rng() % 6ULL});
    }
  };

  std::thread w0(worker, 0);
  std::thread w1(worker, 1);
  std::thread w2(worker, 2);
  w0.join();
  w1.join();
  w2.join();

  EXPECT_EQ(unexpected_errors.load(std::memory_order_relaxed), 0);
  EXPECT_EQ(audio->bad_samples(), 0U);
  EXPECT_TRUE(sink->samples() > 0U);

  ASSERT_TRUE(editor->release_resources().ok());
  editor.reset();
  session.clear_dumpers();
}
