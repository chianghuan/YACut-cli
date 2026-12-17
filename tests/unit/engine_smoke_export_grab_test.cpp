// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// 导出 / 抽帧 / 解码会话竞争 / 底层并发原语全契约冒烟与压力测试：
// 1. ExporterCancelStormAtVariedPointsThenCleanComplete
// 2. ExporterMultiScenarioMatrixAndErrorPathRaiiCleanup
// 3. ExporterImmediateDestroyAfterStartAndCancel
// 4. GrabberRandomAccessBoundariesContactSheetAndReload
// 5. ClipSessionManagerHighContentionEvictAbortAndAcquire
// 6. RealClipDecodeSessionConcurrentCloseAndAbortStress
// 7. CorePrimitivesMultithreadedLifecycleTorture

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <random>
#include <span>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "support/engine_stress_harness.hpp"
#include "support/test_framework.hpp"
#include "yacut/core/coroutine/frame_allocator.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/executor/thread_pool_executor.hpp"
#include "yacut/core/executor/timer_executor.hpp"
#include "yacut/core/runtime/spsc_audio_ring.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/exporter.hpp"
#include "yacut/editor/grabber.hpp"
#include "yacut/editor/player.hpp"
#include "yacut/pipeline/clip_session_manager.hpp"

namespace {

using namespace std::chrono_literals;
using yacut::core::CoroutineFramePool;
using yacut::core::ErrorCode;
using yacut::core::FillMode;
using yacut::core::FramePoolScope;
using yacut::core::SpscAudioRingBuffer;
using yacut::core::Status;
using yacut::core::ThreadPoolExecutor;
using yacut::core::TimerExecutor;
using yacut::editor::ContactSheetOptions;
using yacut::editor::EditorTarget;
using yacut::editor::ExportConfig;
using yacut::editor::ExportSnapshot;
using yacut::editor::ExportState;
using yacut::editor::GrabOptions;
using yacut::editor::GrabSaveOptions;
using yacut::editor::GrabSize;
using yacut::editor::PrepareOptions;
using yacut::editor::YACutEditor;
using yacut::editor::resolve_grab_size;
using yacut::hal::EncoderSpeedPreset;
using yacut::hal::ImageEncodeFormat;
using yacut::hal::VideoQualityPreset;
using yacut::pipeline::ClipPrewarmTarget;
using yacut::pipeline::ClipSessionManager;
using yacut::pipeline::ClipSessionManagerConfig;
using yacut::pipeline::ClipSessionStats;
using yacut::pipeline::ClipSessionState;
using yacut::pipeline::IClipDecodeSession;
using yacut::test::stress::DraftBundle;
using yacut::test::stress::ObservingSurface;
using yacut::test::stress::StressAssetOpener;
using yacut::test::stress::StressSession;
using yacut::test::stress::TempDirGuard;
using yacut::test::stress::make_audio_only_draft;
using yacut::test::stress::make_editor;
using yacut::test::stress::make_rich_multiclip_draft;
using yacut::test::stress::make_short_av_draft;

struct DumperClearGuard {
  explicit DumperClearGuard(StressSession& session) noexcept : session_(session) {}
  ~DumperClearGuard() { session_.clear_dumpers(); }

  DumperClearGuard(const DumperClearGuard&) = delete;
  DumperClearGuard& operator=(const DumperClearGuard&) = delete;

 private:
  StressSession& session_;
};

std::size_t count_part_files(const std::filesystem::path& dir) {
  std::error_code ec;
  if (!std::filesystem::exists(dir, ec)) {
    return 0U;
  }
  std::size_t found = 0U;
  for (const auto& entry : std::filesystem::recursive_directory_iterator(dir, ec)) {
    if (ec) {
      break;
    }
    const std::string name = entry.path().filename().string();
    if (name.find(".part") != std::string::npos) {
      ++found;
    }
  }
  return found;
}

bool file_exists_non_empty(const std::filesystem::path& path) {
  std::error_code ec;
  if (!std::filesystem::exists(path, ec) || ec) {
    return false;
  }
  const auto sz = std::filesystem::file_size(path, ec);
  return !ec && sz > 0U;
}

ExportConfig make_fast_mp4_config(const std::filesystem::path& out_path) {
  ExportConfig cfg;
  cfg.output_path = out_path.string();
  cfg.container.format = "mp4";
  cfg.video.enabled = true;
  cfg.video.speed_preset = EncoderSpeedPreset::fast;
  cfg.video.rate_control.quality_preset = VideoQualityPreset::low;
  cfg.audio.enabled = true;
  return cfg;
}

std::string summarize_export_snapshot(const ExportSnapshot& snap) {
  std::ostringstream os;
  os << "state=" << static_cast<int>(snap.state) << " frames=" << snap.committed_frames << "/"
     << snap.total_frames << " progress=" << snap.progress << " bytes=" << snap.bytes_written
     << " err=" << static_cast<int>(snap.error.error());
  return os.str();
}

// 线程安全假解码会话：严格验证 ClipSessionManager 绝不在 ActiveGuard 持有期间并发调用 close()。
class ContentionFakeSession final : public IClipDecodeSession {
 public:
  ContentionFakeSession(yacut::core::ClipId clip_id, std::atomic<std::size_t>& overlap_violations,
                        std::atomic<std::size_t>& closed_total,
                        std::atomic<std::size_t>& inspect_total) noexcept
      : clip_id_(clip_id),
        overlap_violations_(overlap_violations),
        closed_total_(closed_total),
        inspect_total_(inspect_total) {}

  Status open_container() override {
    std::lock_guard<std::mutex> lock(state_mutex_);
    opened_ = true;
    return {};
  }

  Status configure_decoder() override {
    std::lock_guard<std::mutex> lock(state_mutex_);
    configured_ = true;
    return {};
  }

  void on_handoff_to_clip(yacut::core::ClipId new_clip_id) noexcept override {
    std::lock_guard<std::mutex> lock(state_mutex_);
    clip_id_ = new_clip_id;
  }

  void close() noexcept override {
    if (active_calls_.load(std::memory_order_seq_cst) > 0) {
      overlap_violations_.fetch_add(1U, std::memory_order_relaxed);
    }
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      closed_.store(true, std::memory_order_release);
      opened_ = false;
      configured_ = false;
    }
    closed_total_.fetch_add(1U, std::memory_order_relaxed);
  }

  // 仅在持有 ClipSessionManager::ActiveGuard 期间调用，模拟真实活跃解码区段。
  void simulate_active_decode() noexcept {
    active_calls_.fetch_add(1, std::memory_order_seq_cst);
    if (closed_.load(std::memory_order_acquire)) {
      overlap_violations_.fetch_add(1U, std::memory_order_relaxed);
    }
    std::this_thread::yield();
    if (closed_.load(std::memory_order_acquire)) {
      overlap_violations_.fetch_add(1U, std::memory_order_relaxed);
    }
    active_calls_.fetch_sub(1, std::memory_order_seq_cst);
  }

  // 由 for_each_session 锁外调用，模拟控制面 abort_in_flight / 状态巡检与并发 close() 竞争。
  void inspect_or_abort() noexcept {
    std::lock_guard<std::mutex> lock(state_mutex_);
    (void)clip_id_;
    (void)opened_;
    (void)configured_;
    inspect_total_.fetch_add(1U, std::memory_order_relaxed);
  }

 private:
  std::mutex state_mutex_;
  yacut::core::ClipId clip_id_ = 0;
  bool opened_ = false;
  bool configured_ = false;
  std::atomic<int> active_calls_{0};
  std::atomic<bool> closed_{false};
  std::atomic<std::size_t>& overlap_violations_;
  std::atomic<std::size_t>& closed_total_;
  std::atomic<std::size_t>& inspect_total_;
};

}  // namespace

// ============================================================================
// 1. 不同时间点高频取消导出风暴 + 零 .part 残留 + 最终完整导出成功
// ============================================================================
TEST(EngineSmokeExportGrab, ExporterCancelStormAtVariedPointsThenCleanComplete) {
  StressSession session("EngineSmokeExportGrab.ExporterCancelStormAtVariedPointsThenCleanComplete",
                        30s, 101);

  const DraftBundle draft = make_short_av_draft(1500);
  ASSERT_TRUE(draft.valid());

  TempDirGuard tmp("export_cancel_storm");
  auto opener = std::make_shared<StressAssetOpener>();
  std::atomic<std::size_t> cancel_cb_count{0U};
  std::atomic<std::size_t> final_callbacks{0U};
  auto created = make_editor(draft.resource_root, opener, /*prefer_gpu=*/false);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<YACutEditor> editor = std::move(created.value());
  DumperClearGuard dumper_guard(session);

  session.add_dumper("exporter", [&editor]() {
    return summarize_export_snapshot(editor->exporter().snapshot());
  });

  session.step("load.short_av_draft");
  ASSERT_TRUE(editor->load(draft.json).ok());

  const std::array<int, 6> delays_ms{0, 5, 15, 30, 50, 80};
  for (std::size_t idx = 0; idx < delays_ms.size(); ++idx) {
    session.step("cancel_round_" + std::to_string(idx) + "_delay_" +
                 std::to_string(delays_ms[idx]) + "ms");
    const std::filesystem::path out_file =
        tmp.path() / ("cancel_round_" + std::to_string(idx) + ".mp4");
    ExportConfig cfg = make_fast_mp4_config(out_file);

    ASSERT_TRUE(editor->attach_exporter(cfg).ok());
    EXPECT_EQ(editor->current_target(), EditorTarget::exporter);

    const Status started = editor->exporter().start(
        [&cancel_cb_count](const ExportSnapshot& /*snap*/) {
          cancel_cb_count.fetch_add(1U, std::memory_order_relaxed);
        });
    ASSERT_TRUE(started.ok());

    if (delays_ms[idx] > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds{delays_ms[idx]});
    }

    const Status cancel_st = editor->exporter().cancel();
    const Status wait_st = editor->exporter().wait();
    const ExportSnapshot snap = editor->exporter().snapshot();

    EXPECT_TRUE(cancel_st.ok() || cancel_st.error() == ErrorCode::cancelled);
    EXPECT_TRUE(wait_st.ok() || wait_st.error() == ErrorCode::cancelled);
    EXPECT_TRUE(snap.state == ExportState::cancelled || snap.state == ExportState::completed);
    EXPECT_FALSE(editor->exporter().running());
    EXPECT_EQ(count_part_files(tmp.path()), 0U);

    ASSERT_TRUE(editor->detach_target().ok());
    EXPECT_EQ(editor->current_target(), EditorTarget::none);
  }

  session.step("final_uninterrupted_export");
  const std::filesystem::path final_file = tmp.path() / "final_complete.mp4";
  ExportConfig final_cfg = make_fast_mp4_config(final_file);
  ASSERT_TRUE(editor->attach_exporter(final_cfg).ok());

  ASSERT_TRUE(editor->exporter()
                  .start([&final_callbacks](const ExportSnapshot& /*snap*/) {
                    final_callbacks.fetch_add(1U, std::memory_order_relaxed);
                  })
                  .ok());

  const Status final_wait = editor->exporter().wait();
  const ExportSnapshot final_snap = editor->exporter().snapshot();
  EXPECT_TRUE(final_wait.ok());
  EXPECT_EQ(final_snap.state, ExportState::completed);
  EXPECT_TRUE(final_snap.progress >= 0.999);
  EXPECT_TRUE(final_snap.committed_frames > 0U);
  EXPECT_TRUE(final_callbacks.load(std::memory_order_relaxed) > 0U);
  EXPECT_TRUE(file_exists_non_empty(final_file));
  EXPECT_EQ(count_part_files(tmp.path()), 0U);

  editor->exporter().set_progress_callback({});
  ASSERT_TRUE(editor->detach_target().ok());
  session.clear_dumpers();
}

// ============================================================================
// 2. 多场景导出矩阵（纯视频 / 纯音频 m4a / 复合多片段）+ 失败路径 RAII Sink 清理与复用恢复
// ============================================================================
TEST(EngineSmokeExportGrab, ExporterMultiScenarioMatrixAndErrorPathRaiiCleanup) {
  StressSession session("EngineSmokeExportGrab.ExporterMultiScenarioMatrixAndErrorPathRaiiCleanup",
                        30s, 102);

  const DraftBundle short_draft = make_short_av_draft(1200);
  const DraftBundle audio_draft = make_audio_only_draft(1200);
  const DraftBundle rich_draft = make_rich_multiclip_draft();
  ASSERT_TRUE(short_draft.valid());
  ASSERT_TRUE(audio_draft.valid());
  ASSERT_TRUE(rich_draft.valid());

  TempDirGuard tmp("export_matrix");
  auto opener = std::make_shared<StressAssetOpener>();
  auto created = make_editor(short_draft.resource_root, opener, /*prefer_gpu=*/false);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<YACutEditor> editor = std::move(created.value());
  DumperClearGuard dumper_guard(session);

  session.add_dumper("exporter", [&editor]() {
    return summarize_export_snapshot(editor->exporter().snapshot());
  });

  // (a) 纯视频导出：自定义偶数分辨率 240x136 + 子区间 [100ms, 700ms]
  session.step("scenario_a.video_only_export");
  ASSERT_TRUE(editor->load(short_draft.json).ok());
  const std::filesystem::path video_only_path = tmp.path() / "video_only.mp4";
  ExportConfig video_only_cfg = make_fast_mp4_config(video_only_path);
  video_only_cfg.audio.enabled = false;
  video_only_cfg.video.width = 240U;
  video_only_cfg.video.height = 136U;
  video_only_cfg.export_in = 100ms;
  video_only_cfg.export_out = 700ms;

  ASSERT_TRUE(editor->attach_exporter(video_only_cfg).ok());
  ASSERT_TRUE(editor->exporter().start().ok());
  EXPECT_TRUE(editor->exporter().wait().ok());
  {
    const ExportSnapshot snap = editor->exporter().snapshot();
    EXPECT_EQ(snap.state, ExportState::completed);
    EXPECT_TRUE(snap.committed_frames > 0U);
    EXPECT_TRUE(snap.progress >= 0.999);
  }
  EXPECT_TRUE(file_exists_non_empty(video_only_path));
  ASSERT_TRUE(editor->detach_target().ok());

  // (b) 纯音频导出：audio-only 草稿 + m4a 容器
  session.step("scenario_b.audio_only_m4a");
  ASSERT_TRUE(editor->load(audio_draft.json).ok());
  const std::filesystem::path audio_only_path = tmp.path() / "audio_only.m4a";
  ExportConfig audio_only_cfg;
  audio_only_cfg.output_path = audio_only_path.string();
  audio_only_cfg.container.format = "m4a";
  audio_only_cfg.video.enabled = false;
  audio_only_cfg.audio.enabled = true;

  ASSERT_TRUE(editor->attach_exporter(audio_only_cfg).ok());
  ASSERT_TRUE(editor->exporter().start().ok());
  EXPECT_TRUE(editor->exporter().wait().ok());
  {
    const ExportSnapshot snap = editor->exporter().snapshot();
    EXPECT_EQ(snap.state, ExportState::completed);
    EXPECT_TRUE(snap.progress >= 0.999);
  }
  EXPECT_TRUE(file_exists_non_empty(audio_only_path));
  ASSERT_TRUE(editor->detach_target().ok());

  // (c) 复合多片段 + 交叠 + 倒放 + BGM + 图片贴图导出 [1000ms, 2200ms]
  session.step("scenario_c.rich_multiclip_export");
  ASSERT_TRUE(editor->load(rich_draft.json).ok());
  const std::filesystem::path rich_path = tmp.path() / "rich_multiclip.mp4";
  ExportConfig rich_cfg = make_fast_mp4_config(rich_path);
  rich_cfg.export_in = 1000ms;
  rich_cfg.export_out = 2200ms;

  ASSERT_TRUE(editor->attach_exporter(rich_cfg).ok());
  ASSERT_TRUE(editor->exporter().start().ok());
  EXPECT_TRUE(editor->exporter().wait().ok());
  {
    const ExportSnapshot snap = editor->exporter().snapshot();
    EXPECT_EQ(snap.state, ExportState::completed);
    EXPECT_TRUE(snap.committed_frames > 0U);
    EXPECT_TRUE(snap.progress >= 0.999);
  }
  EXPECT_TRUE(file_exists_non_empty(rich_path));
  ASSERT_TRUE(editor->detach_target().ok());

  // (d) 故障注入：用常规文件阻断父目录创建，确保跨平台必败且不污染宿主盘符；
  //     随后在同一 editor 复用热 shared_pipeline_ 再次合法导出，验证无悬空 Sink 指针。
  session.step("scenario_d.error_injection_and_raii_recovery");
  const std::filesystem::path blocker_file = tmp.path() / "not_a_directory_blocker";
  {
    std::ofstream out(blocker_file, std::ios::binary);
    out << "blocker";
  }
  ASSERT_TRUE(file_exists_non_empty(blocker_file));

  const std::filesystem::path invalid_out = blocker_file / "nonexistent_dir_xyz" / "out.mp4";
  ExportConfig bad_cfg = make_fast_mp4_config(invalid_out);
  bad_cfg.export_in = 1000ms;
  bad_cfg.export_out = 1600ms;

  const Status bad_attach = editor->attach_exporter(bad_cfg);
  ASSERT_TRUE(bad_attach.ok());
  const Status bad_start = editor->exporter().start();
  if (bad_start.ok()) {
    const Status bad_wait = editor->exporter().wait();
    EXPECT_FALSE(bad_wait.ok());
    const ExportSnapshot bad_snap = editor->exporter().snapshot();
    EXPECT_EQ(bad_snap.state, ExportState::failed);
  } else {
    EXPECT_FALSE(bad_start.ok());
  }
  ASSERT_TRUE(editor->detach_target().ok());

  session.step("scenario_d.recovery_valid_export_same_editor");
  const std::filesystem::path recovery_path = tmp.path() / "recovery_after_error.mp4";
  ExportConfig recovery_cfg = make_fast_mp4_config(recovery_path);
  recovery_cfg.export_in = 1000ms;
  recovery_cfg.export_out = 1600ms;

  ASSERT_TRUE(editor->attach_exporter(recovery_cfg).ok());
  ASSERT_TRUE(editor->exporter().start().ok());
  EXPECT_TRUE(editor->exporter().wait().ok());
  {
    const ExportSnapshot rec_snap = editor->exporter().snapshot();
    EXPECT_EQ(rec_snap.state, ExportState::completed);
    EXPECT_TRUE(rec_snap.committed_frames > 0U);
    EXPECT_TRUE(rec_snap.progress >= 0.999);
  }
  EXPECT_TRUE(file_exists_non_empty(recovery_path));
  EXPECT_EQ(count_part_files(tmp.path()), 0U);
  ASSERT_TRUE(editor->detach_target().ok());

  session.clear_dumpers();
}

// ============================================================================
// 3. 导出启动/取消后立即析构 YACutEditor 的极端收尾安全验证（5 轮）
// ============================================================================
TEST(EngineSmokeExportGrab, ExporterImmediateDestroyAfterStartAndCancel) {
  StressSession session("EngineSmokeExportGrab.ExporterImmediateDestroyAfterStartAndCancel", 30s,
                        103);

  const DraftBundle draft = make_short_av_draft(1500);
  ASSERT_TRUE(draft.valid());

  TempDirGuard tmp("export_immediate_destroy");
  auto opener = std::make_shared<StressAssetOpener>();

  for (int round = 0; round < 5; ++round) {
    // (a) attach_exporter -> start -> cancel -> wait -> 立即析构 YACutEditor（不调 detach_target）
    session.step("round_" + std::to_string(round) + "_a_cancel_wait_then_destroy");
    {
      auto created = make_editor(draft.resource_root, opener, /*prefer_gpu=*/false);
      ASSERT_TRUE(created.has_value());
      std::unique_ptr<YACutEditor> editor = std::move(created.value());
      ASSERT_TRUE(editor->load(draft.json).ok());

      const std::filesystem::path out_a =
          tmp.path() / ("destroy_a_" + std::to_string(round) + ".mp4");
      ASSERT_TRUE(editor->attach_exporter(make_fast_mp4_config(out_a)).ok());
      ASSERT_TRUE(editor->exporter().start().ok());
      if (round > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds{round * 4});
      }
      const Status c_st = editor->exporter().cancel();
      const Status w_st = editor->exporter().wait();
      EXPECT_TRUE(c_st.ok() || c_st.error() == ErrorCode::cancelled);
      EXPECT_TRUE(w_st.ok() || w_st.error() == ErrorCode::cancelled);
      editor.reset();
    }

    // (b) attach_exporter -> start -> 直接析构 YACutEditor（不调 cancel/wait/detach_target，
    //     依赖 ~YACutEditor() -> release_resources() 自动安全取消并排空工作线程）
    session.step("round_" + std::to_string(round) + "_b_running_direct_destroy");
    {
      auto created = make_editor(draft.resource_root, opener, /*prefer_gpu=*/false);
      ASSERT_TRUE(created.has_value());
      std::unique_ptr<YACutEditor> editor = std::move(created.value());
      ASSERT_TRUE(editor->load(draft.json).ok());

      const std::filesystem::path out_b =
          tmp.path() / ("destroy_b_" + std::to_string(round) + ".mp4");
      ASSERT_TRUE(editor->attach_exporter(make_fast_mp4_config(out_b)).ok());
      ASSERT_TRUE(editor->exporter().start().ok());
      if (round > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds{round * 5});
      }
      editor.reset();
    }

    EXPECT_EQ(count_part_files(tmp.path()), 0U);
  }

  session.clear_dumpers();
}

// ============================================================================
// 4. Grabber 随机抽帧、边界时刻、多尺寸适配、PNG/JPEG/批量/网格拼图与挂态重载草稿
// ============================================================================
TEST(EngineSmokeExportGrab, GrabberRandomAccessBoundariesContactSheetAndReload) {
  StressSession session("EngineSmokeExportGrab.GrabberRandomAccessBoundariesContactSheetAndReload",
                        30s, 104);

  const DraftBundle rich = make_rich_multiclip_draft();
  const DraftBundle short_draft = make_short_av_draft(1200);
  ASSERT_TRUE(rich.valid());
  ASSERT_TRUE(short_draft.valid());

  TempDirGuard tmp("grabber_smoke");
  auto opener = std::make_shared<StressAssetOpener>();
  auto created = make_editor(rich.resource_root, opener, /*prefer_gpu=*/false);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<YACutEditor> editor = std::move(created.value());

  std::size_t successful_grabs = 0U;
  DumperClearGuard dumper_guard(session);
  session.add_dumper("grabber", [&editor, &successful_grabs]() {
    std::ostringstream os;
    os << "active=" << (editor->grabber().active() ? 1 : 0) << " canvas=" << editor->canvas_width()
       << "x" << editor->canvas_height() << " grabs_ok=" << successful_grabs;
    return os.str();
  });

  session.step("load.rich_draft_and_attach_grabber");
  ASSERT_TRUE(editor->load(rich.json).ok());
  ASSERT_TRUE(editor->attach_grabber().ok());
  EXPECT_TRUE(editor->grabber().active());

  const std::array<std::int64_t, 25> probe_ms{
      0,    1600, 3800, 5000, -100, 9000, 250,  750,  1200, 1400, 1800, 2100, 2600,
      3000, 3200, 3500, 4100, 4500, 4900, 500,  1500, 2800, 3900, 100,  4750,
  };

  struct SizeSpec {
    std::uint32_t w;
    std::uint32_t h;
    FillMode mode;
  };
  const std::array<SizeSpec, 5> size_specs{{
      {0U, 0U, FillMode::aspect_fit},
      {160U, 0U, FillMode::aspect_fit},
      {0U, 120U, FillMode::aspect_fit},
      {200U, 150U, FillMode::aspect_fit},
      {200U, 150U, FillMode::aspect_fill},
  }};

  session.step("grab.25_probes_with_boundaries_and_sizes");
  for (std::size_t idx = 0; idx < probe_ms.size(); ++idx) {
    const std::chrono::nanoseconds ts = std::chrono::milliseconds{probe_ms[idx]};
    const SizeSpec& spec = size_specs[idx % size_specs.size()];
    GrabOptions opts;
    opts.width = spec.w;
    opts.height = spec.h;
    opts.fill_mode = spec.mode;
    opts.keyframe_only = (idx % 2U == 1U);

    auto frame = editor->grabber().grab(ts, opts);
    if (probe_ms[idx] < 0) {
      EXPECT_FALSE(frame.has_value());
      EXPECT_EQ(frame.error(), ErrorCode::invalid_argument);
      continue;
    }

    ASSERT_TRUE(frame.has_value());
    const GrabSize expected_size = resolve_grab_size(
        opts.width, opts.height, editor->canvas_width(), editor->canvas_height(), opts.align_even);
    EXPECT_EQ(frame.value().width, expected_size.width);
    EXPECT_EQ(frame.value().height, expected_size.height);
    EXPECT_EQ(frame.value().stride, frame.value().width * 4U);
    EXPECT_EQ(frame.value().pixels.size(),
              static_cast<std::size_t>(frame.value().stride) * frame.value().height);
    ++successful_grabs;
  }
  EXPECT_EQ(successful_grabs, 24U);

  session.step("grab.save_png_and_jpeg");
  const std::filesystem::path png_path = tmp.path() / "grab_overlap.png";
  GrabSaveOptions png_opts;
  png_opts.format = ImageEncodeFormat::png;
  png_opts.grab.width = 240U;
  png_opts.grab.height = 0U;
  ASSERT_TRUE(editor->grabber().save(1600ms, png_path.string(), png_opts).ok());
  EXPECT_TRUE(file_exists_non_empty(png_path));

  const std::filesystem::path jpg_path = tmp.path() / "grab_reverse.jpg";
  GrabSaveOptions jpg_opts;
  jpg_opts.format = ImageEncodeFormat::jpeg;
  jpg_opts.jpeg_quality = 85;
  jpg_opts.grab.width = 200U;
  jpg_opts.grab.height = 150U;
  jpg_opts.grab.fill_mode = FillMode::aspect_fill;
  ASSERT_TRUE(editor->grabber().save(3800ms, jpg_path.string(), jpg_opts).ok());
  EXPECT_TRUE(file_exists_non_empty(jpg_path));

  session.step("grab.save_batch_4_timestamps");
  const std::filesystem::path batch_dir = tmp.path() / "batch";
  const std::vector<std::chrono::nanoseconds> batch_ts{0ms, 1600ms, 3800ms, 4800ms};
  GrabSaveOptions batch_opts;
  batch_opts.format = ImageEncodeFormat::jpeg;
  batch_opts.grab.width = 160U;
  auto batch_files = editor->grabber().save_batch(batch_ts, batch_dir.string(), "shot_", batch_opts);
  ASSERT_TRUE(batch_files.has_value());
  EXPECT_EQ(batch_files.value().size(), 4U);
  for (const std::string& file_str : batch_files.value()) {
    EXPECT_TRUE(file_exists_non_empty(std::filesystem::path(file_str)));
  }

  session.step("grab.save_contact_sheet_2x2");
  const std::filesystem::path sheet_path = tmp.path() / "contact_sheet_2x2.jpg";
  ContactSheetOptions sheet_opts;
  sheet_opts.columns = 2U;
  sheet_opts.rows = 2U;
  sheet_opts.cell_width = 160U;
  sheet_opts.cell_height = 0U;
  sheet_opts.padding = 4U;
  sheet_opts.draw_timecode = true;
  sheet_opts.format = ImageEncodeFormat::jpeg;
  sheet_opts.jpeg_quality = 85;
  ASSERT_TRUE(editor->grabber().save_contact_sheet(sheet_path.string(), sheet_opts).ok());
  EXPECT_TRUE(file_exists_non_empty(sheet_path));

  session.step("reload_draft_while_grabber_attached");
  ASSERT_TRUE(editor->load(short_draft.json).ok());
  EXPECT_TRUE(editor->grabber().active());
  EXPECT_EQ(editor->canvas_width(), 320U);
  EXPECT_EQ(editor->canvas_height(), 180U);

  auto reloaded_0 = editor->grabber().grab(0ms);
  ASSERT_TRUE(reloaded_0.has_value());
  EXPECT_EQ(reloaded_0.value().width, 320U);
  EXPECT_EQ(reloaded_0.value().height, 180U);

  auto reloaded_mid = editor->grabber().grab(600ms);
  ASSERT_TRUE(reloaded_mid.has_value());
  EXPECT_EQ(reloaded_mid.value().width, 320U);
  EXPECT_EQ(reloaded_mid.value().height, 180U);

  EXPECT_EQ(count_part_files(tmp.path()), 0U);
  ASSERT_TRUE(editor->detach_target().ok());
  EXPECT_FALSE(editor->grabber().active());

  session.clear_dumpers();
}

// ============================================================================
// 5. ClipSessionManager 4 线程高竞争：acquire_active / sync_window / gc / retain / for_each
// ============================================================================
TEST(EngineSmokeExportGrab, ClipSessionManagerHighContentionEvictAbortAndAcquire) {
  StressSession session("EngineSmokeExportGrab.ClipSessionManagerHighContentionEvictAbortAndAcquire",
                        30s, 105);

  std::atomic<std::size_t> overlap_violations{0U};
  std::atomic<std::size_t> closed_total{0U};
  std::atomic<std::size_t> inspect_total{0U};
  std::atomic<std::size_t> acquire_total{0U};
  std::atomic<std::size_t> sync_total{0U};

  ClipSessionManagerConfig cfg;
  cfg.soft_max_decoders = 3U;
  cfg.max_idle_cooldown_sessions = 2U;
  cfg.cooldown_ttl = 15ms;
  cfg.overlap_commit_window = 200ms;

  ClipSessionManager manager(
      cfg, [&overlap_violations, &closed_total, &inspect_total](
               yacut::core::ClipId clip_id,
               yacut::core::SourceId /*source_id*/) -> std::unique_ptr<IClipDecodeSession> {
        return std::make_unique<ContentionFakeSession>(clip_id, overlap_violations, closed_total,
                                                       inspect_total);
      });
  DumperClearGuard dumper_guard(session);

  session.add_dumper("clip_session_manager", [&]() {
    const ClipSessionStats st = manager.stats();
    std::ostringstream os;
    os << "active=" << st.active_decoders << " warm_l1=" << st.warm_l1_decoders
       << " cooldown=" << st.cooldown_decoders << " warm_l0=" << st.warm_l0_containers
       << " evictions=" << st.evictions << " handoffs=" << st.same_source_handoffs
       << " acquires=" << acquire_total.load(std::memory_order_relaxed)
       << " syncs=" << sync_total.load(std::memory_order_relaxed)
       << " inspects=" << inspect_total.load(std::memory_order_relaxed)
       << " closed=" << closed_total.load(std::memory_order_relaxed)
       << " violations=" << overlap_violations.load(std::memory_order_relaxed);
    return os.str();
  });

  std::atomic<bool> stop_flag{false};
  const std::uint64_t base_seed = session.seed();

  session.step("spawn.4_contention_threads_600ms");

  auto acquirer_fn = [&](std::uint64_t lane_salt) {
    std::mt19937_64 rng(base_seed ^ (lane_salt * 0x517CC1B727220A95ULL));
    std::uniform_int_distribution<std::uint64_t> clip_dist(1U, 8U);
    while (!stop_flag.load(std::memory_order_acquire)) {
      const yacut::core::ClipId clip_id = clip_dist(rng);
      const yacut::core::SourceId source_id = ((clip_id - 1U) % 4U) + 1U;
      auto guard_res = manager.acquire_active(clip_id, source_id);
      if (guard_res.has_value() && guard_res.value().valid()) {
        auto* fake = static_cast<ContentionFakeSession*>(guard_res.value().get());
        fake->simulate_active_decode();
        acquire_total.fetch_add(1U, std::memory_order_relaxed);
      }
    }
  };

  std::thread t1(acquirer_fn, 1ULL);
  std::thread t2(acquirer_fn, 2ULL);

  std::thread t3([&]() {
    std::mt19937_64 rng(base_seed ^ 0xA0761D6478BD642FULL);
    std::size_t iter = 0U;
    while (!stop_flag.load(std::memory_order_acquire)) {
      const std::int64_t playhead_ms = static_cast<std::int64_t>((iter * 130U) % 4000U);
      const std::chrono::nanoseconds playhead = std::chrono::milliseconds{playhead_ms};
      std::vector<ClipPrewarmTarget> targets;
      targets.reserve(4U);
      const std::uint64_t start_clip = (iter % 8U) + 1U;
      for (std::uint64_t offset = 0U; offset < 4U; ++offset) {
        const yacut::core::ClipId cid = ((start_clip + offset - 1U) % 8U) + 1U;
        ClipPrewarmTarget target;
        target.clip_id = cid;
        target.source_id = ((cid - 1U) % 4U) + 1U;
        target.boundary = playhead + std::chrono::milliseconds{static_cast<std::int64_t>(offset * 150U)};
        target.is_overlap_transition = (offset == 0U && (iter % 3U == 0U));
        target.clip_start = target.boundary;
        target.clip_end = target.boundary + 500ms;
        targets.push_back(target);
      }
      const std::vector<yacut::core::ClipId> pinned{start_clip};
      manager.sync_window(ClipSessionManager::WallClock::now(), playhead, 1, targets,
                          /*keyframe_scrub_mode=*/(iter % 5U == 0U), pinned);
      if (iter % 4U == 0U) {
        static_cast<void>(manager.gc_expired());
      }
      if (iter % 11U == 0U) {
        const std::uint64_t keep_parity = rng() & 1ULL;
        manager.retain_matching_sessions(
            [keep_parity](yacut::core::ClipId cid, yacut::core::SourceId /*sid*/) {
              return (cid & 1ULL) == keep_parity;
            });
      }
      sync_total.fetch_add(1U, std::memory_order_relaxed);
      ++iter;
      std::this_thread::yield();
    }
  });

  std::thread t4([&]() {
    while (!stop_flag.load(std::memory_order_acquire)) {
      manager.for_each_session(
          [](yacut::core::ClipId /*cid*/, yacut::core::SourceId /*sid*/,
             ClipSessionState /*state*/, const std::shared_ptr<IClipDecodeSession>& sess) {
            if (sess) {
              static_cast<ContentionFakeSession*>(sess.get())->inspect_or_abort();
            }
          });
      const ClipSessionStats st = manager.stats();
      (void)st.total_open_decoders();
      std::this_thread::yield();
    }
  });

  std::this_thread::sleep_for(600ms);
  stop_flag.store(true, std::memory_order_release);

  session.step("join.4_contention_threads");
  t1.join();
  t2.join();
  t3.join();
  t4.join();

  EXPECT_EQ(overlap_violations.load(std::memory_order_acquire), 0U);
  EXPECT_TRUE(acquire_total.load(std::memory_order_relaxed) > 0U);
  EXPECT_TRUE(sync_total.load(std::memory_order_relaxed) > 0U);
  EXPECT_TRUE(inspect_total.load(std::memory_order_relaxed) > 0U);

  session.step("clear_idle_and_verify_empty");
  manager.clear_idle();
  const ClipSessionStats final_stats = manager.stats();
  EXPECT_EQ(final_stats.active_decoders, 0U);
  EXPECT_EQ(final_stats.warm_l1_decoders, 0U);
  EXPECT_EQ(final_stats.cooldown_decoders, 0U);
  EXPECT_EQ(final_stats.warm_l0_containers, 0U);
  EXPECT_EQ(overlap_violations.load(std::memory_order_acquire), 0U);

  session.clear_dumpers();
}

// ============================================================================
// 6. 真实 FFmpeg RealClipDecodeSession 高压并发 close() vs abort_in_flight() 碰撞压测（L-06）
// ============================================================================
TEST(EngineSmokeExportGrab, RealClipDecodeSessionConcurrentCloseAndAbortStress) {
  StressSession session("EngineSmokeExportGrab.RealClipDecodeSessionConcurrentCloseAndAbortStress",
                        30s, 106);

  const DraftBundle rich = make_rich_multiclip_draft();
  ASSERT_TRUE(rich.valid());

  auto opener = std::make_shared<StressAssetOpener>();
  // soft_limit = 1：强制每次跨片段切换与预热都触发旧会话驱逐 close()
  auto created = make_editor(rich.resource_root, opener, /*prefer_gpu=*/false, 2000ms, 2000ms,
                             /*decode_session_soft_limit=*/1U);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<YACutEditor> editor = std::move(created.value());

  ObservingSurface::Options surf_opts;
  surf_opts.width = 480U;
  surf_opts.height = 270U;
  auto surface = std::make_shared<ObservingSurface>(surf_opts);

  std::size_t current_cycle = 0U;
  DumperClearGuard dumper_guard(session);
  session.add_dumper("surface", [&surface]() { return surface->summary(); });
  session.add_dumper("cycle", [&current_cycle]() {
    return "cycle=" + std::to_string(current_cycle);
  });

  session.step("load.rich_and_attach_surface");
  ASSERT_TRUE(editor->load(rich.json).ok());
  ASSERT_TRUE(editor->attach_surface(surface).ok());

  std::mt19937_64 rng(session.seed());
  // 覆盖 clip-a(0..1800), overlap(1400..1800), clip-b(1400..3200), reverse clip-c(3200..5000)
  std::uniform_int_distribution<std::int64_t> pos_dist(0, 4850);

  for (std::size_t cycle = 0; cycle < 30U; ++cycle) {
    current_cycle = cycle;
    const std::chrono::nanoseconds prewarm_pos = std::chrono::milliseconds{pos_dist(rng)};
    const std::chrono::nanoseconds seek_pos = std::chrono::milliseconds{pos_dist(rng)};
    session.step("cycle_" + std::to_string(cycle) + "_prewarm=" +
                 std::to_string(prewarm_pos.count() / 1'000'000LL) + "ms_seek=" +
                 std::to_string(seek_pos.count() / 1'000'000LL) + "ms");

    ASSERT_TRUE(editor->player().prepare(PrepareOptions{prewarm_pos, /*wait_ready=*/false}).ok());
    ASSERT_TRUE(editor->player().play().ok());
    std::this_thread::sleep_for(std::chrono::milliseconds{5 + static_cast<int>(cycle % 4U) * 3});

    // 异步投递新一轮 prewarm（sync_window -> close()），立即并发执行 seek/stop（abort_in_flight()）
    ASSERT_TRUE(editor->player().prepare(PrepareOptions{seek_pos, /*wait_ready=*/false}).ok());
    ASSERT_TRUE(editor->player().seek(seek_pos).ok());
    ASSERT_TRUE(editor->player().stop().ok());

    if (cycle % 3U == 2U) {
      ASSERT_TRUE(editor->load(rich.json).ok());
    }
  }

  session.step("final_seek_and_detach");
  ASSERT_TRUE(editor->player().seek(1600ms).ok());
  EXPECT_TRUE(surface->presented() > 0U);
  ASSERT_TRUE(editor->detach_surface().ok());

  session.clear_dumpers();
}

// ============================================================================
// 7. 底层并发原语生命周期压测（CoroutineFramePool / TimerExecutor / SpscAudioRingBuffer）
// ============================================================================
TEST(EngineSmokeExportGrab, CorePrimitivesMultithreadedLifecycleTorture) {
  StressSession session("EngineSmokeExportGrab.CorePrimitivesMultithreadedLifecycleTorture", 30s,
                        107);

  std::atomic<std::size_t> pool_allocs{0U};
  std::atomic<std::size_t> pool_handoffs{0U};
  std::atomic<std::size_t> timer_cycles_done{0U};
  std::atomic<std::size_t> timer_fired{0U};
  std::atomic<std::size_t> ring_reads{0U};
  std::atomic<std::size_t> ring_writes{0U};
  std::atomic<std::size_t> ring_resets{0U};
  std::atomic<std::size_t> ring_bad_samples{0U};
  std::atomic<bool> ring_roundtrip_ok{false};
  DumperClearGuard dumper_guard(session);

  session.add_dumper("primitives", [&]() {
    std::ostringstream os;
    os << "pool_allocs=" << pool_allocs.load(std::memory_order_relaxed)
       << " pool_handoffs=" << pool_handoffs.load(std::memory_order_relaxed)
       << " timer_cycles=" << timer_cycles_done.load(std::memory_order_relaxed)
       << " timer_fired=" << timer_fired.load(std::memory_order_relaxed)
       << " ring_r=" << ring_reads.load(std::memory_order_relaxed)
       << " ring_w=" << ring_writes.load(std::memory_order_relaxed)
       << " ring_rst=" << ring_resets.load(std::memory_order_relaxed)
       << " ring_bad=" << ring_bad_samples.load(std::memory_order_relaxed);
    return os.str();
  });

  const std::size_t live_frames_before = yacut::core::detail::live_coroutine_frames();
  const std::uint64_t seed = session.seed();

  session.step("launch.3_primitive_torture_suites_concurrently");

  // --- Sub-suite A: CoroutineFramePool 跨线程分配 + 块活过池销毁后安全归还 ---
  std::thread pool_suite([&]() {
    std::mutex queue_mutex;
    std::condition_variable queue_cv;
    std::deque<void*> handoff_queue;
    bool consumer_done = false;

    std::thread consumer([&]() {
      std::vector<void*> batch;
      batch.reserve(64U);
      for (;;) {
        {
          std::unique_lock<std::mutex> lock(queue_mutex);
          queue_cv.wait(lock, [&]() { return consumer_done || !handoff_queue.empty(); });
          while (!handoff_queue.empty() && batch.size() < 64U) {
            batch.push_back(handoff_queue.front());
            handoff_queue.pop_front();
          }
          if (batch.empty() && consumer_done) {
            break;
          }
        }
        // 刻意晚于 pool 析构归还，覆盖 FramePoolState 侵入式引用计数保活路径
        for (void* ptr : batch) {
          yacut::core::detail::deallocate_coroutine_frame(ptr);
        }
        batch.clear();
        std::this_thread::yield();
      }
    });

    const std::array<std::size_t, 6> sizes{120U, 300U, 700U, 1500U, 3500U, 5000U};
    for (int epoch = 0; epoch < 10; ++epoch) {
      auto pool = std::make_shared<CoroutineFramePool>(32U);
      std::array<std::thread, 4> allocators;
      for (std::size_t tidx = 0; tidx < allocators.size(); ++tidx) {
        allocators[tidx] = std::thread([&, pool, epoch, tidx]() {
          FramePoolScope scope(*pool);
          std::mt19937_64 rng(seed ^ (static_cast<std::uint64_t>(epoch) * 131ULL + tidx * 17ULL));
          std::vector<void*> local_keep;
          local_keep.reserve(16U);
          for (int k = 0; k < 80; ++k) {
            const std::size_t sz = sizes[rng() % sizes.size()];
            void* frame = yacut::core::detail::allocate_coroutine_frame(sz);
            pool_allocs.fetch_add(1U, std::memory_order_relaxed);
            if ((k & 1) == 0) {
              // 同线程快速回收复用
              local_keep.push_back(frame);
              if (local_keep.size() >= 8U) {
                for (void* p : local_keep) {
                  yacut::core::detail::deallocate_coroutine_frame(p);
                }
                local_keep.clear();
              }
            } else {
              // 移交给长寿消费线程，在 pool 销毁后异步释放
              {
                std::lock_guard<std::mutex> lock(queue_mutex);
                handoff_queue.push_back(frame);
              }
              queue_cv.notify_one();
              pool_handoffs.fetch_add(1U, std::memory_order_relaxed);
            }
          }
          for (void* p : local_keep) {
            yacut::core::detail::deallocate_coroutine_frame(p);
          }
        });
      }
      for (std::thread& th : allocators) {
        th.join();
      }
      // 在 consumer 仍在释放本轮块的同时销毁 CoroutineFramePool
      pool.reset();
    }

    {
      std::lock_guard<std::mutex> lock(queue_mutex);
      consumer_done = true;
    }
    queue_cv.notify_all();
    consumer.join();
  });

  // --- Sub-suite B: TimerExecutor 并发调度/取消 + 20 轮快速建毁 + 跨析构 Handle 取消 ---
  std::thread timer_suite([&]() {
    ThreadPoolExecutor base(2U, "t7_timer_base");
    for (int cycle = 0; cycle < 20; ++cycle) {
      std::mutex handles_mutex;
      std::vector<TimerExecutor::Handle> surviving_handles;
      surviving_handles.reserve(64U);

      {
        TimerExecutor timer(base, "t7_timer");
        std::array<std::thread, 2> workers;
        for (int w = 0; w < 2; ++w) {
          workers[static_cast<std::size_t>(w)] = std::thread([&, cycle, w]() {
            std::mt19937_64 rng(seed ^ (static_cast<std::uint64_t>(cycle) * 97ULL +
                                        static_cast<std::uint64_t>(w) * 31ULL));
            std::vector<TimerExecutor::Handle> local_handles;
            local_handles.reserve(32U);
            for (int k = 0; k < 35; ++k) {
              const auto delay = std::chrono::milliseconds{static_cast<int>(rng() % 12U)};
              if (k % 7 == 0) {
                // 回调捕获另一个 Handle，测试关停排空时锁外丢弃回调不发生 ABBA 自死锁
                auto nested = std::make_shared<TimerExecutor::Handle>(
                    timer.schedule_after(50ms, [&timer_fired]() {
                      timer_fired.fetch_add(1U, std::memory_order_relaxed);
                    }));
                TimerExecutor::Handle h = timer.schedule_after(
                    delay, [nested, &timer_fired]() mutable {
                      timer_fired.fetch_add(1U, std::memory_order_relaxed);
                      nested->cancel();
                    });
                std::lock_guard<std::mutex> lock(handles_mutex);
                surviving_handles.push_back(std::move(h));
              } else {
                TimerExecutor::Handle h = timer.schedule_after(delay, [&timer_fired]() {
                  timer_fired.fetch_add(1U, std::memory_order_relaxed);
                });
                if ((k & 1) == 0) {
                  local_handles.push_back(std::move(h));
                  if (local_handles.size() >= 6U) {
                    local_handles.front().cancel();
                    local_handles.erase(local_handles.begin());
                  }
                } else {
                  std::lock_guard<std::mutex> lock(handles_mutex);
                  surviving_handles.push_back(std::move(h));
                }
              }
              // 从共享池随机取消部分句柄，制造跨线程 cancel vs 到期触发竞争
              if (k % 3 == 0) {
                TimerExecutor::Handle stolen;
                {
                  std::lock_guard<std::mutex> lock(handles_mutex);
                  if (!surviving_handles.empty()) {
                    stolen = std::move(surviving_handles.back());
                    surviving_handles.pop_back();
                  }
                }
                stolen.cancel();
              }
            }
          });
        }
        for (std::thread& th : workers) {
          th.join();
        }
        // 此处离开作用域销毁 TimerExecutor，同时 surviving_handles 仍持有未取消句柄
      }

      // TimerExecutor 已销毁后并发取消/析构残留句柄（验证 Handle 持有 shared_ptr<mutex> 安全）
      std::thread late_canceller([&]() {
        for (std::size_t idx = 0; idx < surviving_handles.size(); idx += 2U) {
          surviving_handles[idx].cancel();
        }
      });
      for (std::size_t idx = 1U; idx < surviving_handles.size(); idx += 2U) {
        surviving_handles[idx].cancel();
      }
      late_canceller.join();
      surviving_handles.clear();
      timer_cycles_done.fetch_add(1U, std::memory_order_relaxed);
    }
    base.stop();
  });

  // --- Sub-suite C: SpscAudioRingBuffer 生产 + 实时消费 + 并发 reset() 风暴 ---
  std::thread ring_suite([&]() {
    SpscAudioRingBuffer ring(1024U, 2U);
    ring.set_epoch(1U);
    std::atomic<bool> stop_ring{false};

    std::thread producer([&]() {
      std::array<float, 128U * 2U> block{};
      std::uint64_t seq = 0U;
      while (!stop_ring.load(std::memory_order_acquire)) {
        const float val = ((seq & 1ULL) == 0ULL) ? 0.25F : 0.5F;
        block.fill(val);
        const std::uint64_t ep = ring.epoch();
        const std::size_t written = ring.write(std::span<const float>(block), ep);
        if (written > 0U) {
          ring_writes.fetch_add(1U, std::memory_order_relaxed);
          ++seq;
        } else {
          std::this_thread::yield();
        }
      }
    });

    std::thread consumer([&]() {
      std::array<float, 96U * 2U> out{};
      while (!stop_ring.load(std::memory_order_acquire)) {
        static_cast<void>(ring.read_or_silence(std::span<float>(out)));
        ring_reads.fetch_add(1U, std::memory_order_relaxed);
        for (float sample : out) {
          if (!std::isfinite(sample) ||
              (sample != 0.0F && sample != 0.25F && sample != 0.5F)) {
            ring_bad_samples.fetch_add(1U, std::memory_order_relaxed);
          }
        }
        std::this_thread::yield();
      }
    });

    std::thread resetter([&]() {
      std::uint64_t next_epoch = 2U;
      while (!stop_ring.load(std::memory_order_acquire)) {
        if ((next_epoch & 1ULL) == 0ULL) {
          ring.reset(next_epoch);
          ring_resets.fetch_add(1U, std::memory_order_relaxed);
        } else {
          ring.set_epoch(next_epoch);
        }
        ++next_epoch;
        std::this_thread::sleep_for(2ms);
      }
    });

    std::this_thread::sleep_for(500ms);
    stop_ring.store(true, std::memory_order_release);
    producer.join();
    consumer.join();
    resetter.join();

    // 风暴结束后验证 reset 清零与端到端读写完整无损（在主线程断言，避免跨线程调用测试框架）
    ring.reset(9999U);
    bool ok = (ring.readable_frames() == 0U && ring.writable_frames() == 1024U &&
               ring.played_frames() == 0U);

    std::array<float, 64U * 2U> verify_in{};
    verify_in.fill(0.75F);
    ok = ok && (ring.write(std::span<const float>(verify_in), 9999U) == 64U);
    std::array<float, 64U * 2U> verify_out{};
    ok = ok && (ring.read_or_silence(std::span<float>(verify_out)) == 64U);
    for (float sample : verify_out) {
      if (sample != 0.75F) {
        ok = false;
      }
    }
    ring_roundtrip_ok.store(ok, std::memory_order_release);
  });

  session.step("join.3_primitive_torture_suites");
  pool_suite.join();
  timer_suite.join();
  ring_suite.join();

  EXPECT_EQ(yacut::core::detail::live_coroutine_frames(), live_frames_before);
  EXPECT_TRUE(pool_allocs.load(std::memory_order_relaxed) > 0U);
  EXPECT_TRUE(pool_handoffs.load(std::memory_order_relaxed) > 0U);
  EXPECT_EQ(timer_cycles_done.load(std::memory_order_relaxed), 20U);
  EXPECT_TRUE(ring_reads.load(std::memory_order_relaxed) > 0U);
  EXPECT_TRUE(ring_writes.load(std::memory_order_relaxed) > 0U);
  EXPECT_TRUE(ring_resets.load(std::memory_order_relaxed) > 0U);
  EXPECT_EQ(ring_bad_samples.load(std::memory_order_relaxed), 0U);
  EXPECT_TRUE(ring_roundtrip_ok.load(std::memory_order_acquire));

  session.clear_dumpers();
}
