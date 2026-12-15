// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// 引擎线程契约与随机状态机压测套件：
// 1. CrossThreadSequentialHandoffWithBarrier：Principle 1 跨线程串行移交所有权（T1 -> T2 -> T3）；
// 2. ExternalMutexSerializedMultiThreadControlPlane：Principle 1 外部互斥锁保护多线程控制面 + 无反调回调；
// 3. DedicatedBackgroundThreadFullLifecycle：全程在独立后台线程创建/驱动/销毁（零主线程亲和假设）；
// 4. CallbackLifetimeAndNoFireAfterShutdown：detach_surface / release_resources 返回后零回调泄露；
// 5. Win32UiThreadVsHostThreadAndOffUiDestruction：Principle 2 (L-04) Win32 UI 线程 vs 宿主线程 + 第三线程跨线程析构；
// 6. Win32WindowAttachDetachVulkanPresentStress：Win32 窗口 + Vulkan SwapChain / CPU 兜底反复挂载/切态压测；
// 7. DeterministicSeededRandomStateMachineFuzz：确定性种子驱动 120 步随机合法操作状态机模糊测试。

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "support/engine_stress_harness.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/present_geometry.hpp"
#include "yacut/core/runtime/transport.hpp"
#include "yacut/core/trace/metrics.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/exporter.hpp"
#include "yacut/editor/grabber.hpp"
#include "yacut/editor/player.hpp"

#if defined(_WIN32) && defined(YACUT_HAS_WIN32_DESKTOP_WINDOW)
#include "yacut/platform/windows/win32_surface.hpp"
#include "yacut/platform/windows/win32_window.hpp"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace {

using namespace std::chrono_literals;

using yacut::core::FillMode;
using yacut::core::Metrics;
using yacut::core::Status;
using yacut::core::TransportSnapshot;
using yacut::core::TransportState;
using yacut::editor::EditorTarget;
using yacut::editor::ExportConfig;
using yacut::editor::ExportState;
using yacut::editor::GrabOptions;
using yacut::editor::PlayerProgress;
using yacut::editor::PrepareOptions;
using yacut::editor::ScrubAccuracy;
using yacut::editor::ScrubOptions;
using yacut::editor::YACutEditor;
using yacut::test::stress::DraftBundle;
using yacut::test::stress::make_editor;
using yacut::test::stress::make_rich_multiclip_draft;
using yacut::test::stress::make_short_av_draft;
using yacut::test::stress::ObservingMetricsSink;
using yacut::test::stress::ObservingSurface;
using yacut::test::stress::StressAssetOpener;
using yacut::test::stress::StressSession;
using yacut::test::stress::TempDirGuard;
using yacut::test::stress::ThreadedFakeAudioOutput;

std::string status_text(Status st) {
  return std::string(yacut::core::error_message(st.error()));
}

void register_weak_dumpers(StressSession& session,
                           const std::shared_ptr<ObservingSurface>& surface,
                           const std::shared_ptr<ThreadedFakeAudioOutput>& audio) {
  if (surface) {
    std::weak_ptr<ObservingSurface> weak_surface = surface;
    session.add_dumper("surface", [weak_surface]() -> std::string {
      if (auto s = weak_surface.lock()) {
        return s->summary();
      }
      return "<expired>";
    });
  }
  if (audio) {
    std::weak_ptr<ThreadedFakeAudioOutput> weak_audio = audio;
    session.add_dumper("audio", [weak_audio]() -> std::string {
      if (auto a = weak_audio.lock()) {
        return a->summary();
      }
      return "<expired>";
    });
  }
}

ExportConfig make_fast_mp4_export_config(const std::filesystem::path& output_path,
                                         std::chrono::milliseconds duration) {
  ExportConfig cfg;
  cfg.output_path = output_path.string();
  cfg.container.format = "mp4";
  cfg.video.enabled = true;
  cfg.video.width = 320;
  cfg.video.height = 180;
  cfg.video.fps = yacut::core::RationalFps{30, 1};
  cfg.video.speed_preset = yacut::hal::EncoderSpeedPreset::fast;
  cfg.video.allow_software_fallback = true;
  cfg.audio.enabled = true;
  cfg.export_in = 0ms;
  cfg.export_out = duration;
  return cfg;
}

}  // namespace

TEST(EngineSmokeThreading, CrossThreadSequentialHandoffWithBarrier) {
  StressSession session("EngineSmokeThreading.CrossThreadSequentialHandoffWithBarrier",
                        std::chrono::seconds{30}, 401);
  TempDirGuard tmp("threading_handoff");
  const DraftBundle draft = make_rich_multiclip_draft();
  ASSERT_TRUE(draft.valid());

  struct HandoffPayload {
    std::unique_ptr<YACutEditor> editor;
    std::shared_ptr<ObservingSurface> surface;
    std::shared_ptr<ThreadedFakeAudioOutput> audio;
    std::shared_ptr<ObservingMetricsSink> metrics_sink;
    std::shared_ptr<StressAssetOpener> opener;
  };

  struct ThreadReport {
    bool ok = false;
    std::string detail;
    std::thread::id tid{};
  };

  std::mutex handoff_mtx;
  std::condition_variable handoff_cv;
  HandoffPayload shared_payload;
  int stage = 0;  // 0: T1 owns, 1: T2 owns, 2: T3 owns, -1: aborted

  ThreadReport r1;
  ThreadReport r2;
  ThreadReport r3;
  std::size_t final_presented = 0;
  std::size_t final_bad_samples = 0;
  std::size_t final_metrics_samples = 0;
  const std::filesystem::path mp4_path = tmp.path() / "handoff_500ms.mp4";

  auto abort_handoff = [&](int failed_stage, const std::string& msg, ThreadReport& report) {
    report.ok = false;
    report.detail = msg;
    session.step("handoff.abort stage=" + std::to_string(failed_stage) + " msg=" + msg);
    std::lock_guard<std::mutex> lock(handoff_mtx);
    stage = -1;
    handoff_cv.notify_all();
  };

  // Thread 1: create -> set_metrics -> load -> attach -> play -> wait frames -> seek(800ms) -> pause -> handoff
  std::thread t1([&]() {
    r1.tid = std::this_thread::get_id();
    session.step("t1.start");
    HandoffPayload local;
    local.opener = std::make_shared<StressAssetOpener>();
    local.metrics_sink = std::make_shared<ObservingMetricsSink>();
    local.surface = std::make_shared<ObservingSurface>();
    local.audio = std::make_shared<ThreadedFakeAudioOutput>();
    register_weak_dumpers(session, local.surface, local.audio);

    auto created = make_editor(draft.resource_root, local.opener, /*prefer_gpu=*/false);
    if (!created) {
      abort_handoff(1, "make_editor failed: " + status_text(created.error()), r1);
      return;
    }
    local.editor = std::move(created.value());
    local.editor->set_metrics(std::make_shared<Metrics>(local.metrics_sink));

    session.step("t1.load");
    if (const Status st = local.editor->load(draft.json); !st.ok()) {
      abort_handoff(1, "load failed: " + status_text(st), r1);
      return;
    }

    session.step("t1.attach_surface");
    if (const Status st = local.editor->attach_surface(local.surface, local.audio); !st.ok()) {
      abort_handoff(1, "attach_surface failed: " + status_text(st), r1);
      return;
    }

    session.step("t1.play");
    if (const Status st = local.editor->player().play(); !st.ok()) {
      abort_handoff(1, "play failed: " + status_text(st), r1);
      return;
    }

    session.step("t1.wait_for_frames");
    if (!local.surface->wait_for_frames(3, 3000ms)) {
      abort_handoff(1, "wait_for_frames(3) timed out", r1);
      return;
    }

    session.step("t1.seek_800ms");
    if (const Status st = local.editor->player().seek(800ms); !st.ok()) {
      abort_handoff(1, "seek(800ms) failed: " + status_text(st), r1);
      return;
    }

    session.step("t1.pause");
    if (const Status st = local.editor->player().pause(); !st.ok()) {
      abort_handoff(1, "pause failed: " + status_text(st), r1);
      return;
    }

    r1.ok = true;
    session.step("t1.handoff_to_t2");
    {
      std::lock_guard<std::mutex> lock(handoff_mtx);
      shared_payload = std::move(local);
      stage = 1;
    }
    handoff_cv.notify_all();
    // Thread 1 never touches the editor or surface/audio again.
  });

  // Thread 2: play -> seek(2000ms) -> scrub -> grab 2 frames -> export 500ms -> retarget_to_player -> play -> handoff
  std::thread t2([&]() {
    r2.tid = std::this_thread::get_id();
    HandoffPayload local;
    {
      std::unique_lock<std::mutex> lock(handoff_mtx);
      handoff_cv.wait(lock, [&]() { return stage == 1 || stage == -1; });
      if (stage != 1) {
        r2.detail = "upstream stage aborted";
        return;
      }
      local = std::move(shared_payload);
    }

    session.step("t2.play");
    const std::size_t frames_before = local.surface->presented();
    if (const Status st = local.editor->player().play(); !st.ok()) {
      abort_handoff(2, "play failed: " + status_text(st), r2);
      return;
    }
    if (!local.surface->wait_for_frames(frames_before + 2, 3000ms)) {
      abort_handoff(2, "wait_for_frames after t2 play timed out", r2);
      return;
    }

    session.step("t2.seek_2000ms");
    if (const Status st = local.editor->player().seek(2000ms); !st.ok()) {
      abort_handoff(2, "seek(2000ms) failed: " + status_text(st), r2);
      return;
    }

    session.step("t2.scrub_sequence");
    if (const Status st = local.editor->player().begin_scrub(); !st.ok()) {
      abort_handoff(2, "begin_scrub failed: " + status_text(st), r2);
      return;
    }
    if (const Status st = local.editor->player().scrub_to(2400ms); !st.ok()) {
      abort_handoff(2, "scrub_to(2400ms) failed: " + status_text(st), r2);
      return;
    }
    if (const Status st = local.editor->player().scrub_to(2800ms); !st.ok()) {
      abort_handoff(2, "scrub_to(2800ms) failed: " + status_text(st), r2);
      return;
    }
    if (const Status st = local.editor->player().end_scrub(3000ms); !st.ok()) {
      abort_handoff(2, "end_scrub(3000ms) failed: " + status_text(st), r2);
      return;
    }

    session.step("t2.retarget_to_grabber");
    if (const Status st = local.editor->retarget_to_grabber(); !st.ok()) {
      abort_handoff(2, "retarget_to_grabber failed: " + status_text(st), r2);
      return;
    }
    session.step("t2.grab_frame_1");
    auto g1 = local.editor->grabber().grab(600ms);
    if (!g1 || g1.value().pixels.empty()) {
      abort_handoff(2, "grab(600ms) failed", r2);
      return;
    }
    session.step("t2.grab_frame_2");
    auto g2 = local.editor->grabber().grab(3600ms);
    if (!g2 || g2.value().pixels.empty()) {
      abort_handoff(2, "grab(3600ms) failed", r2);
      return;
    }

    session.step("t2.retarget_to_exporter");
    const ExportConfig exp_cfg = make_fast_mp4_export_config(mp4_path, 500ms);
    if (const Status st = local.editor->retarget_to_exporter(exp_cfg); !st.ok()) {
      abort_handoff(2, "retarget_to_exporter failed: " + status_text(st), r2);
      return;
    }
    session.step("t2.exporter_start_wait");
    if (const Status st = local.editor->exporter().start(); !st.ok()) {
      abort_handoff(2, "exporter.start failed: " + status_text(st), r2);
      return;
    }
    if (const Status st = local.editor->exporter().wait(); !st.ok()) {
      abort_handoff(2, "exporter.wait failed: " + status_text(st), r2);
      return;
    }
    if (local.editor->exporter().snapshot().state != ExportState::completed) {
      abort_handoff(2, "exporter did not reach completed state", r2);
      return;
    }

    session.step("t2.retarget_to_player");
    if (const Status st = local.editor->retarget_to_player(local.surface, local.audio); !st.ok()) {
      abort_handoff(2, "retarget_to_player failed: " + status_text(st), r2);
      return;
    }
    const std::size_t frames_after_retarget = local.surface->presented();
    session.step("t2.play_after_retarget");
    if (const Status st = local.editor->player().play(); !st.ok()) {
      abort_handoff(2, "play after retarget failed: " + status_text(st), r2);
      return;
    }
    if (!local.surface->wait_for_frames(frames_after_retarget + 2, 3000ms)) {
      abort_handoff(2, "wait_for_frames after retarget timed out", r2);
      return;
    }

    r2.ok = true;
    session.step("t2.handoff_to_t3");
    {
      std::lock_guard<std::mutex> lock(handoff_mtx);
      shared_payload = std::move(local);
      stage = 2;
    }
    handoff_cv.notify_all();
    // Thread 2 never touches the editor or surface/audio again.
  });

  // Thread 3: release_resources -> destroy YACutEditor
  std::thread t3([&]() {
    r3.tid = std::this_thread::get_id();
    HandoffPayload local;
    {
      std::unique_lock<std::mutex> lock(handoff_mtx);
      handoff_cv.wait(lock, [&]() { return stage == 2 || stage == -1; });
      if (stage != 2) {
        r3.detail = "upstream stage aborted";
        return;
      }
      local = std::move(shared_payload);
    }

    session.step("t3.release_resources");
    const Status rel = local.editor->release_resources();
    final_presented = local.surface->presented();
    final_bad_samples = local.audio->bad_samples();
    final_metrics_samples = local.metrics_sink->samples();

    session.step("t3.destroy_editor");
    local.editor.reset();
    local.surface.reset();
    local.audio.reset();
    local.metrics_sink.reset();
    local.opener.reset();

    if (!rel.ok()) {
      r3.ok = false;
      r3.detail = "release_resources failed: " + status_text(rel);
      return;
    }
    r3.ok = true;
    session.step("t3.done");
  });

  t1.join();
  t2.join();
  t3.join();
  session.clear_dumpers();

  EXPECT_TRUE(r1.ok);
  EXPECT_TRUE(r2.ok);
  EXPECT_TRUE(r3.ok);
  if (!r1.ok) {
    session.step("r1.fail=" + r1.detail);
  }
  if (!r2.ok) {
    session.step("r2.fail=" + r2.detail);
  }
  if (!r3.ok) {
    session.step("r3.fail=" + r3.detail);
  }
  EXPECT_NE(r1.tid, r2.tid);
  EXPECT_NE(r2.tid, r3.tid);
  EXPECT_NE(r1.tid, r3.tid);
  EXPECT_TRUE(final_presented >= 5U);
  EXPECT_EQ(final_bad_samples, std::size_t{0});
  EXPECT_TRUE(final_metrics_samples > 0U);

  std::error_code ec;
  const bool exists = std::filesystem::exists(mp4_path, ec);
  EXPECT_TRUE(!ec && exists);
  const auto bytes = std::filesystem::file_size(mp4_path, ec);
  EXPECT_TRUE(!ec && bytes > 0U);
}

TEST(EngineSmokeThreading, ExternalMutexSerializedMultiThreadControlPlane) {
  StressSession session("EngineSmokeThreading.ExternalMutexSerializedMultiThreadControlPlane",
                        std::chrono::seconds{30}, 402);
  const DraftBundle draft = make_rich_multiclip_draft();
  ASSERT_TRUE(draft.valid());

  auto opener = std::make_shared<StressAssetOpener>();
  auto surface = std::make_shared<ObservingSurface>();
  auto audio = std::make_shared<ThreadedFakeAudioOutput>();
  register_weak_dumpers(session, surface, audio);

  auto created = make_editor(draft.resource_root, opener, /*prefer_gpu=*/false);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<YACutEditor> editor = std::move(created.value());

  session.step("setup.load_and_attach");
  ASSERT_TRUE(editor->load(draft.json).ok());
  ASSERT_TRUE(editor->attach_surface(surface, audio).ok());

  // Progress callback & surface present hook strictly NEVER acquire editor_mtx (no-reentrancy rule).
  std::atomic<std::size_t> progress_calls{0};
  std::atomic<std::int64_t> last_progress_ns{-1};
  std::atomic<std::size_t> present_hook_calls{0};

  editor->player().set_progress_callback([&](const PlayerProgress& p) {
    progress_calls.fetch_add(1, std::memory_order_relaxed);
    last_progress_ns.store(p.playhead.count(), std::memory_order_relaxed);
  });
  surface->set_on_present([&](std::size_t /*seq*/, std::chrono::nanoseconds /*pts*/) {
    present_hook_calls.fetch_add(1, std::memory_order_relaxed);
  });

  std::mutex editor_mtx;
  bool in_scrub = false;
  std::size_t completed_ops = 0;
  std::atomic<std::size_t> unexpected_errors{0};
  std::mutex err_log_mtx;
  std::vector<std::string> error_details;

  auto record_error = [&](const std::string& msg) {
    unexpected_errors.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> elock(err_log_mtx);
    error_details.push_back(msg);
  };

  constexpr std::size_t kWorkers = 4;
  constexpr std::size_t kOpsPerWorker = 25;
  std::vector<std::thread> workers;
  workers.reserve(kWorkers);

  for (std::size_t w = 0; w < kWorkers; ++w) {
    workers.emplace_back([&, w]() {
      std::mt19937_64 rng(session.seed() ^ ((w + 1U) * 0x9E3779B97F4A7C15ULL));
      std::uniform_int_distribution<int> op_dist(0, 9);
      std::uniform_int_distribution<std::int64_t> ms_dist(0, 4800);
      std::uniform_int_distribution<int> vol_dist(1, 10);

      for (std::size_t iter = 0; iter < kOpsPerWorker; ++iter) {
        std::lock_guard<std::mutex> lock(editor_mtx);
        const std::size_t global_op = completed_ops++;

        // Periodic full retarget_to_grabber -> grab -> retarget_to_player under editor_mtx.
        if (global_op > 0U && (global_op % 12U) == 0U) {
          if (in_scrub) {
            const Status es = editor->player().end_scrub();
            if (!es.ok()) {
              record_error("end_scrub before retarget: " + status_text(es));
            }
            in_scrub = false;
          }
          const std::chrono::milliseconds grab_pts{ms_dist(rng)};
          session.step("w" + std::to_string(w) + ".op" + std::to_string(global_op) +
                       " retarget_grab_retarget pts=" + std::to_string(grab_pts.count()) + "ms");
          const Status rg = editor->retarget_to_grabber();
          if (!rg.ok()) {
            record_error("retarget_to_grabber: " + status_text(rg));
          } else {
            auto grabbed = editor->grabber().grab(grab_pts, GrabOptions{160, 90, FillMode::aspect_fit, false, true});
            if (!grabbed || grabbed.value().pixels.empty()) {
              record_error("grabber.grab failed");
            }
            const Status rp = editor->retarget_to_player(surface, audio);
            if (!rp.ok()) {
              record_error("retarget_to_player: " + status_text(rp));
            }
          }
          continue;
        }

        const int choice = op_dist(rng);
        switch (choice) {
          case 0: {
            session.step("w" + std::to_string(w) + ".op" + std::to_string(global_op) + " play");
            const Status st = editor->player().play();
            in_scrub = false;
            if (!st.ok()) {
              record_error("play: " + status_text(st));
            }
            break;
          }
          case 1: {
            session.step("w" + std::to_string(w) + ".op" + std::to_string(global_op) + " pause");
            const Status st = editor->player().pause();
            in_scrub = false;
            if (!st.ok()) {
              record_error("pause: " + status_text(st));
            }
            break;
          }
          case 2: {
            const std::chrono::milliseconds pos{ms_dist(rng)};
            session.step("w" + std::to_string(w) + ".op" + std::to_string(global_op) +
                         " seek(" + std::to_string(pos.count()) + "ms)");
            const Status st = editor->player().seek(pos);
            in_scrub = false;
            if (!st.ok()) {
              record_error("seek: " + status_text(st));
            }
            break;
          }
          case 3: {
            const std::chrono::milliseconds pos{ms_dist(rng)};
            session.step("w" + std::to_string(w) + ".op" + std::to_string(global_op) +
                         " scrub_begin_move(" + std::to_string(pos.count()) + "ms)");
            if (!in_scrub) {
              const Status bs = editor->player().begin_scrub();
              if (!bs.ok()) {
                record_error("begin_scrub: " + status_text(bs));
                break;
              }
              in_scrub = true;
            }
            const Status sc = editor->player().scrub_to(pos);
            if (!sc.ok()) {
              record_error("scrub_to: " + status_text(sc));
            }
            break;
          }
          case 4: {
            const std::chrono::milliseconds pos{ms_dist(rng)};
            session.step("w" + std::to_string(w) + ".op" + std::to_string(global_op) +
                         " end_scrub(" + std::to_string(pos.count()) + "ms)");
            if (!in_scrub) {
              const Status bs = editor->player().begin_scrub();
              if (!bs.ok()) {
                record_error("begin_scrub before end: " + status_text(bs));
                break;
              }
              in_scrub = true;
            }
            const Status es = editor->player().end_scrub(pos);
            in_scrub = false;
            if (!es.ok()) {
              record_error("end_scrub: " + status_text(es));
            }
            break;
          }
          case 5: {
            const float vol = static_cast<float>(vol_dist(rng)) * 0.1F;
            session.step("w" + std::to_string(w) + ".op" + std::to_string(global_op) +
                         " set_volume(" + std::to_string(vol) + ")");
            const Status st = editor->player().set_volume(vol);
            if (!st.ok()) {
              record_error("set_volume: " + status_text(st));
            }
            break;
          }
          case 6: {
            const bool mute = (global_op & 1U) != 0U;
            session.step("w" + std::to_string(w) + ".op" + std::to_string(global_op) +
                         " set_mute(" + (mute ? "1" : "0") + ")");
            const Status st = editor->player().set_mute(mute);
            if (!st.ok()) {
              record_error("set_mute: " + status_text(st));
            }
            break;
          }
          case 7: {
            const bool loop = (global_op % 3U) == 0U;
            session.step("w" + std::to_string(w) + ".op" + std::to_string(global_op) +
                         " set_loop(" + (loop ? "1" : "0") + ")");
            const Status st = editor->player().set_loop(loop);
            if (!st.ok()) {
              record_error("set_loop: " + status_text(st));
            }
            break;
          }
          case 8: {
            const std::chrono::milliseconds pos{ms_dist(rng)};
            session.step("w" + std::to_string(w) + ".op" + std::to_string(global_op) +
                         " prepare(async," + std::to_string(pos.count()) + "ms)");
            const Status st = editor->player().prepare(
                PrepareOptions{std::chrono::nanoseconds{pos}, /*wait_ready=*/false});
            if (!st.ok()) {
              record_error("prepare: " + status_text(st));
            }
            break;
          }
          default: {
            const TransportSnapshot snap = editor->player().snapshot();
            session.step("w" + std::to_string(w) + ".op" + std::to_string(global_op) +
                         " snapshot playhead_ms=" +
                         std::to_string(snap.playhead.count() / 1'000'000LL));
            break;
          }
        }
      }
    });
  }

  for (auto& worker : workers) {
    worker.join();
  }

  session.step("teardown.release_resources");
  {
    std::lock_guard<std::mutex> lock(editor_mtx);
    if (in_scrub) {
      EXPECT_TRUE(editor->player().end_scrub().ok());
      in_scrub = false;
    }
    EXPECT_TRUE(editor->release_resources().ok());
  }
  surface->set_on_present({});
  editor->player().set_progress_callback({});
  editor.reset();

  EXPECT_EQ(completed_ops, kWorkers * kOpsPerWorker);
  EXPECT_EQ(unexpected_errors.load(), std::size_t{0});
  for (const auto& msg : error_details) {
    session.step("err: " + msg);
  }
  EXPECT_EQ(audio->bad_samples(), std::size_t{0});
  EXPECT_TRUE(progress_calls.load() > 0U);
  EXPECT_TRUE(last_progress_ns.load() >= 0);
  EXPECT_TRUE(present_hook_calls.load() > 0U);
  session.clear_dumpers();
}

TEST(EngineSmokeThreading, DedicatedBackgroundThreadFullLifecycle) {
  StressSession session("EngineSmokeThreading.DedicatedBackgroundThreadFullLifecycle",
                        std::chrono::seconds{30}, 403);
  TempDirGuard tmp("threading_bg_lifecycle");
  const DraftBundle draft = make_short_av_draft(1500);
  ASSERT_TRUE(draft.valid());

  const std::thread::id main_tid = std::this_thread::get_id();
  const std::filesystem::path mp4_path = tmp.path() / "bg_400ms.mp4";

  struct BgOutcome {
    bool ok = false;
    std::string detail;
    std::thread::id bg_tid{};
    std::size_t presented = 0;
    std::size_t bad_samples = 0;
    std::size_t metrics_samples = 0;
    std::size_t grab_bytes = 0;
  } outcome;

  std::thread bg([&]() {
    outcome.bg_tid = std::this_thread::get_id();
    session.step("bg.start");

    auto opener = std::make_shared<StressAssetOpener>();
    auto surface = std::make_shared<ObservingSurface>();
    auto audio = std::make_shared<ThreadedFakeAudioOutput>();
    auto metrics_sink = std::make_shared<ObservingMetricsSink>();
    register_weak_dumpers(session, surface, audio);

    auto created = make_editor(draft.resource_root, opener, /*prefer_gpu=*/false);
    if (!created) {
      outcome.detail = "make_editor failed: " + status_text(created.error());
      return;
    }
    std::unique_ptr<YACutEditor> editor = std::move(created.value());
    editor->set_metrics(std::make_shared<Metrics>(metrics_sink));

    session.step("bg.load");
    if (const Status st = editor->load(draft.json); !st.ok()) {
      outcome.detail = "load failed: " + status_text(st);
      return;
    }

    session.step("bg.attach_surface");
    if (const Status st = editor->attach_surface(surface, audio); !st.ok()) {
      outcome.detail = "attach_surface failed: " + status_text(st);
      return;
    }

    session.step("bg.play");
    if (const Status st = editor->player().play(); !st.ok()) {
      outcome.detail = "play failed: " + status_text(st);
      return;
    }
    if (!surface->wait_for_frames(3, 3000ms)) {
      outcome.detail = "wait_for_frames(3) timed out";
      return;
    }

    session.step("bg.seek_600ms");
    if (const Status st = editor->player().seek(600ms); !st.ok()) {
      outcome.detail = "seek(600ms) failed: " + status_text(st);
      return;
    }

    session.step("bg.scrub");
    if (const Status st = editor->player().begin_scrub(); !st.ok()) {
      outcome.detail = "begin_scrub failed: " + status_text(st);
      return;
    }
    if (const Status st = editor->player().scrub_to(900ms); !st.ok()) {
      outcome.detail = "scrub_to failed: " + status_text(st);
      return;
    }
    if (const Status st = editor->player().end_scrub(1000ms); !st.ok()) {
      outcome.detail = "end_scrub failed: " + status_text(st);
      return;
    }

    session.step("bg.retarget_to_grabber");
    if (const Status st = editor->retarget_to_grabber(); !st.ok()) {
      outcome.detail = "retarget_to_grabber failed: " + status_text(st);
      return;
    }
    auto grabbed = editor->grabber().grab(500ms);
    if (!grabbed || grabbed.value().pixels.empty()) {
      outcome.detail = "grab(500ms) failed";
      return;
    }
    outcome.grab_bytes = grabbed.value().pixels.size();

    session.step("bg.retarget_to_exporter");
    const ExportConfig exp_cfg = make_fast_mp4_export_config(mp4_path, 400ms);
    if (const Status st = editor->retarget_to_exporter(exp_cfg); !st.ok()) {
      outcome.detail = "retarget_to_exporter failed: " + status_text(st);
      return;
    }
    if (const Status st = editor->exporter().start(); !st.ok()) {
      outcome.detail = "exporter.start failed: " + status_text(st);
      return;
    }
    if (const Status st = editor->exporter().wait(); !st.ok()) {
      outcome.detail = "exporter.wait failed: " + status_text(st);
      return;
    }
    if (editor->exporter().snapshot().state != ExportState::completed) {
      outcome.detail = "exporter did not complete";
      return;
    }

    session.step("bg.detach_target");
    if (const Status st = editor->detach_target(); !st.ok()) {
      outcome.detail = "detach_target failed: " + status_text(st);
      return;
    }

    outcome.presented = surface->presented();
    outcome.bad_samples = audio->bad_samples();
    outcome.metrics_samples = metrics_sink->samples();

    session.step("bg.destroy_editor");
    editor.reset();
    outcome.ok = true;
  });

  bg.join();
  session.clear_dumpers();

  EXPECT_TRUE(outcome.ok);
  if (!outcome.ok) {
    session.step("bg.fail=" + outcome.detail);
  }
  EXPECT_NE(outcome.bg_tid, main_tid);
  EXPECT_TRUE(outcome.presented >= 3U);
  EXPECT_EQ(outcome.bad_samples, std::size_t{0});
  EXPECT_TRUE(outcome.metrics_samples > 0U);
  EXPECT_TRUE(outcome.grab_bytes > 0U);

  std::error_code ec;
  const bool exists = std::filesystem::exists(mp4_path, ec);
  EXPECT_TRUE(!ec && exists);
  const auto bytes = std::filesystem::file_size(mp4_path, ec);
  EXPECT_TRUE(!ec && bytes > 0U);
}

TEST(EngineSmokeThreading, CallbackLifetimeAndNoFireAfterShutdown) {
  StressSession session("EngineSmokeThreading.CallbackLifetimeAndNoFireAfterShutdown",
                        std::chrono::seconds{30}, 404);
  const DraftBundle draft = make_short_av_draft(1500);
  ASSERT_TRUE(draft.valid());

  auto opener = std::make_shared<StressAssetOpener>();
  auto metrics_sink = std::make_shared<ObservingMetricsSink>();
  auto created = make_editor(draft.resource_root, opener, /*prefer_gpu=*/false);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<YACutEditor> editor = std::move(created.value());
  editor->set_metrics(std::make_shared<Metrics>(metrics_sink));
  ASSERT_TRUE(editor->load(draft.json).ok());

  for (int cycle = 0; cycle < 5; ++cycle) {
    session.step("cycle." + std::to_string(cycle) + ".begin");
    auto surface = std::make_shared<ObservingSurface>();
    auto audio = std::make_shared<ThreadedFakeAudioOutput>();
    session.clear_dumpers();
    register_weak_dumpers(session, surface, audio);

    std::atomic<bool> after_shutdown{false};
    std::atomic<std::size_t> progress_before{0};
    std::atomic<std::size_t> progress_after{0};
    std::atomic<std::size_t> present_before{0};
    std::atomic<std::size_t> present_after{0};

    editor->player().set_progress_callback([&](const PlayerProgress& /*p*/) {
      if (after_shutdown.load(std::memory_order_acquire)) {
        progress_after.fetch_add(1, std::memory_order_relaxed);
      } else {
        progress_before.fetch_add(1, std::memory_order_relaxed);
      }
    });
    surface->set_on_present([&](std::size_t /*seq*/, std::chrono::nanoseconds /*pts*/) {
      if (after_shutdown.load(std::memory_order_acquire)) {
        present_after.fetch_add(1, std::memory_order_relaxed);
      } else {
        present_before.fetch_add(1, std::memory_order_relaxed);
      }
    });

    ASSERT_TRUE(editor->attach_surface(surface, audio).ok());
    ASSERT_TRUE(editor->player().play().ok());
    EXPECT_TRUE(surface->wait_for_frames(2, 3000ms));

    // Rapid seek/pause/play transitions to keep pipeline & callbacks active right before teardown.
    session.step("cycle." + std::to_string(cycle) + ".rapid_transitions");
    EXPECT_TRUE(editor->player().seek(400ms).ok());
    EXPECT_TRUE(editor->player().pause().ok());
    EXPECT_TRUE(editor->player().play().ok());
    EXPECT_TRUE(editor->player().seek(900ms).ok());
    std::this_thread::sleep_for(40ms);

    const bool use_release = (cycle % 2) == 1;
    session.step("cycle." + std::to_string(cycle) +
                 (use_release ? ".release_resources" : ".detach_surface"));
    const Status shutdown_st =
        use_release ? editor->release_resources() : editor->detach_surface();
    ASSERT_TRUE(shutdown_st.ok());

    const std::size_t audio_cb_at_shutdown = audio->callbacks();
    const std::size_t metrics_at_shutdown = metrics_sink->samples();
    after_shutdown.store(true, std::memory_order_release);

    session.step("cycle." + std::to_string(cycle) + ".quiescence_wait_80ms");
    std::this_thread::sleep_for(80ms);

    EXPECT_TRUE(progress_before.load() > 0U);
    EXPECT_TRUE(present_before.load() > 0U);
    EXPECT_TRUE(audio_cb_at_shutdown > 0U);
    EXPECT_EQ(progress_after.load(), std::size_t{0});
    EXPECT_EQ(present_after.load(), std::size_t{0});
    EXPECT_EQ(audio->callbacks(), audio_cb_at_shutdown);
    EXPECT_EQ(metrics_sink->samples(), metrics_at_shutdown);
    EXPECT_EQ(audio->bad_samples(), std::size_t{0});

    surface->set_on_present({});
    editor->player().set_progress_callback({});
  }

  session.step("teardown");
  editor.reset();
  session.clear_dumpers();
}

TEST(EngineSmokeThreading, Win32UiThreadVsHostThreadAndOffUiDestruction) {
  StressSession session("EngineSmokeThreading.Win32UiThreadVsHostThreadAndOffUiDestruction",
                        std::chrono::seconds{30}, 405);
#if defined(_WIN32) && defined(YACUT_HAS_WIN32_DESKTOP_WINDOW)
  const DraftBundle draft = make_short_av_draft(1200);
  ASSERT_TRUE(draft.valid());

  const std::thread::id host_tid = std::this_thread::get_id();

  for (int cycle = 0; cycle < 3; ++cycle) {
    session.step("cycle." + std::to_string(cycle) + ".spawn_ui_thread");
    std::mutex ready_mtx;
    std::condition_variable ready_cv;
    bool ui_ready = false;
    bool create_ok = false;
    std::thread::id ui_tid{};
    std::shared_ptr<yacut::hal::VideoSurface> host_surface;
    std::atomic<int> loop_rc{-999};

    // UI thread creates DesktopVideoSurface, transfers sole ownership out, and pumps Win32 loop.
    std::thread ui_thread([&]() {
      yacut::platform::windows::DesktopSurfaceConfig cfg;
      cfg.width = 160;
      cfg.height = 120;
      cfg.title = L"YACut OffUiDestruction Smoke";
      cfg.prefer_vulkan = false;
      cfg.initially_visible = false;

      auto win_surface = std::make_shared<yacut::platform::windows::DesktopVideoSurface>(cfg);
      const Status st = win_surface->create();
      {
        std::lock_guard<std::mutex> lock(ready_mtx);
        ui_tid = std::this_thread::get_id();
        create_ok = st.ok();
        if (create_ok) {
          host_surface = std::move(win_surface);
        }
        ui_ready = true;
      }
      ready_cv.notify_all();
      if (!st.ok()) {
        return;
      }

      // Pump Win32 message queue on UI thread without holding a C++ reference to DesktopVideoSurface,
      // so off-UI destruction triggers PostMessageW(WM_CLOSE) -> DestroyWindow -> WM_NCDESTROY -> WM_QUIT.
      MSG msg{};
      BOOL res = 0;
      while ((res = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
      }
      loop_rc.store(res == -1 ? -1 : static_cast<int>(msg.wParam), std::memory_order_release);
    });

    std::unique_ptr<YACutEditor> editor;
    struct UiCleanupGuard {
      std::unique_ptr<YACutEditor>& ed;
      std::shared_ptr<yacut::hal::VideoSurface>& surf;
      std::thread& ui;
      ~UiCleanupGuard() {
        if (ed) {
          static_cast<void>(ed->detach_surface());
          ed.reset();
        }
        surf.reset();
        if (ui.joinable()) {
          ui.join();
        }
      }
    } ui_cleanup{editor, host_surface, ui_thread};

    {
      std::unique_lock<std::mutex> lock(ready_mtx);
      ready_cv.wait(lock, [&]() { return ui_ready; });
    }

    ASSERT_TRUE(create_ok);
    ASSERT_TRUE(host_surface != nullptr);
    EXPECT_NE(ui_tid, host_tid);

    auto opener = std::make_shared<StressAssetOpener>();
    auto audio = std::make_shared<ThreadedFakeAudioOutput>();
    session.clear_dumpers();
    register_weak_dumpers(session, nullptr, audio);

    auto created = make_editor(draft.resource_root, opener, /*prefer_gpu=*/false);
    ASSERT_TRUE(created.has_value());
    editor = std::move(created.value());

    session.step("cycle." + std::to_string(cycle) + ".host_attach_play_seek");
    ASSERT_TRUE(editor->load(draft.json).ok());
    ASSERT_TRUE(editor->attach_surface(host_surface, audio).ok());
    ASSERT_TRUE(editor->player().play().ok());
    std::this_thread::sleep_for(80ms);
    EXPECT_TRUE(editor->player().seek(400ms).ok());

    host_surface->set_fill_mode(FillMode::aspect_fill);
    std::this_thread::sleep_for(60ms);
    host_surface->set_fill_mode(FillMode::stretch);
    std::this_thread::sleep_for(60ms);
    host_surface->set_fill_mode(FillMode::aspect_fit);
    std::this_thread::sleep_for(50ms);

    session.step("cycle." + std::to_string(cycle) + ".host_detach_surface");
    ASSERT_TRUE(editor->detach_surface().ok());
    editor.reset();

    // Drop the LAST std::shared_ptr<VideoSurface> strictly on a 3rd non-UI background thread.
    session.step("cycle." + std::to_string(cycle) + ".drop_surface_on_third_thread");
    std::thread::id drop_tid{};
    std::thread drop_thread([s = std::move(host_surface), &drop_tid]() mutable {
      drop_tid = std::this_thread::get_id();
      s.reset();
    });
    drop_thread.join();

    session.step("cycle." + std::to_string(cycle) + ".join_ui_thread");
    ui_thread.join();

    EXPECT_NE(drop_tid, ui_tid);
    EXPECT_NE(drop_tid, host_tid);
    EXPECT_EQ(loop_rc.load(std::memory_order_acquire), 0);
    EXPECT_EQ(audio->bad_samples(), std::size_t{0});
  }

  session.clear_dumpers();
#else
  session.step("skipped: Win32 DesktopWindow not enabled");
  std::fprintf(stderr,
               "  [skip] EngineSmokeThreading.Win32UiThreadVsHostThreadAndOffUiDestruction "
               "(Win32 DesktopWindow not enabled)\n");
#endif
}

TEST(EngineSmokeThreading, Win32WindowAttachDetachVulkanPresentStress) {
  StressSession session("EngineSmokeThreading.Win32WindowAttachDetachVulkanPresentStress",
                        std::chrono::seconds{30}, 406);
#if defined(_WIN32) && defined(YACUT_HAS_WIN32_DESKTOP_WINDOW)
  const DraftBundle draft = make_short_av_draft(1500);
  ASSERT_TRUE(draft.valid());

  std::mutex ready_mtx;
  std::condition_variable ready_cv;
  bool ui_ready = false;
  bool create_ok = false;
  std::shared_ptr<yacut::platform::windows::DesktopVideoSurface> shared_win_surface;
  std::atomic<std::uint64_t> overlay_ticks{0};
  std::atomic<int> loop_rc{-999};

  session.step("spawn_ui_thread");
  std::thread ui_thread([&]() {
    yacut::platform::windows::DesktopSurfaceConfig cfg;
    cfg.width = 160;
    cfg.height = 120;
    cfg.title = L"YACut Vulkan Present Stress";
    cfg.prefer_vulkan = true;
    cfg.initially_visible = false;

    auto win_surface = std::make_shared<yacut::platform::windows::DesktopVideoSurface>(cfg);
    const Status st = win_surface->create();
    if (st.ok()) {
      win_surface->set_overlay_provider([&overlay_ticks]() -> std::wstring {
        const auto tick = overlay_ticks.load(std::memory_order_relaxed);
        return L"tick=" + std::to_wstring(tick);
      });
    }
    {
      std::lock_guard<std::mutex> lock(ready_mtx);
      create_ok = st.ok();
      if (create_ok) {
        shared_win_surface = win_surface;
      }
      ui_ready = true;
    }
    ready_cv.notify_all();
    if (!st.ok()) {
      return;
    }

    const int rc = win_surface->run_message_loop();
    loop_rc.store(rc, std::memory_order_release);
  });

  std::unique_ptr<YACutEditor> editor;
  struct VulkanUiCleanupGuard {
    std::unique_ptr<YACutEditor>& ed;
    std::shared_ptr<yacut::platform::windows::DesktopVideoSurface>& surf;
    std::thread& ui;
    ~VulkanUiCleanupGuard() {
      if (ed) {
        static_cast<void>(ed->detach_surface());
        ed.reset();
      }
      if (surf) {
        surf->close();
        surf.reset();
      }
      if (ui.joinable()) {
        ui.join();
      }
    }
  } ui_cleanup{editor, shared_win_surface, ui_thread};

  {
    std::unique_lock<std::mutex> lock(ready_mtx);
    ready_cv.wait(lock, [&]() { return ui_ready; });
  }
  ASSERT_TRUE(create_ok);
  ASSERT_TRUE(shared_win_surface != nullptr);

  auto opener = std::make_shared<StressAssetOpener>();
  auto audio = std::make_shared<ThreadedFakeAudioOutput>();
  register_weak_dumpers(session, nullptr, audio);

  auto created = make_editor(draft.resource_root, opener, /*prefer_gpu=*/true);
  ASSERT_TRUE(created.has_value());
  editor = std::move(created.value());
  ASSERT_TRUE(editor->load(draft.json).ok());

  for (int cycle = 0; cycle < 3; ++cycle) {
    session.step("cycle." + std::to_string(cycle) + ".attach_surface");
    ASSERT_TRUE(editor->attach_surface(shared_win_surface, audio).ok());
    session.step("cycle." + std::to_string(cycle) + ".using_gpu=" +
                 (editor->using_gpu_renderer() ? "1" : "0") +
                 " using_vulkan=" + (shared_win_surface->using_vulkan() ? "1" : "0"));

    session.step("cycle." + std::to_string(cycle) + ".play_and_seek");
    ASSERT_TRUE(editor->player().play().ok());
    for (int step_i = 0; step_i < 4; ++step_i) {
      overlay_ticks.fetch_add(1, std::memory_order_relaxed);
      std::this_thread::sleep_for(25ms);
    }
    EXPECT_TRUE(editor->player().seek(std::chrono::milliseconds{300 + cycle * 200}).ok());
    overlay_ticks.fetch_add(1, std::memory_order_relaxed);
    std::this_thread::sleep_for(50ms);

    session.step("cycle." + std::to_string(cycle) + ".retarget_to_grabber");
    ASSERT_TRUE(editor->retarget_to_grabber().ok());
    auto grabbed = editor->grabber().grab(400ms);
    ASSERT_TRUE(grabbed.has_value());
    EXPECT_FALSE(grabbed.value().pixels.empty());

    session.step("cycle." + std::to_string(cycle) + ".retarget_to_player");
    ASSERT_TRUE(editor->retarget_to_player(shared_win_surface, audio).ok());
    ASSERT_TRUE(editor->player().play().ok());
    overlay_ticks.fetch_add(1, std::memory_order_relaxed);
    std::this_thread::sleep_for(70ms);

    session.step("cycle." + std::to_string(cycle) + ".detach_surface");
    ASSERT_TRUE(editor->detach_surface().ok());
  }

  // Safe to read presented() after detach_surface() drained all present tasks.
  const std::uint64_t total_presented = shared_win_surface->presented();
  session.step("teardown.close_window total_presented=" + std::to_string(total_presented));
  editor.reset();
  session.clear_dumpers();

  shared_win_surface->close();
  shared_win_surface.reset();
  ui_thread.join();

  EXPECT_EQ(loop_rc.load(std::memory_order_acquire), 0);
  EXPECT_EQ(audio->bad_samples(), std::size_t{0});
  EXPECT_TRUE(total_presented > 0U);
#else
  session.step("skipped: Win32 DesktopWindow not enabled");
  std::fprintf(stderr,
               "  [skip] EngineSmokeThreading.Win32WindowAttachDetachVulkanPresentStress "
               "(Win32 DesktopWindow not enabled)\n");
#endif
}

TEST(EngineSmokeThreading, DeterministicSeededRandomStateMachineFuzz) {
  StressSession session("EngineSmokeThreading.DeterministicSeededRandomStateMachineFuzz",
                        std::chrono::seconds{30}, 407);
  const DraftBundle rich_draft = make_rich_multiclip_draft();
  const DraftBundle short_draft = make_short_av_draft(1500);
  ASSERT_TRUE(rich_draft.valid());
  ASSERT_TRUE(short_draft.valid());

  auto opener = std::make_shared<StressAssetOpener>();
  auto surface = std::make_shared<ObservingSurface>();
  auto audio = std::make_shared<ThreadedFakeAudioOutput>();
  auto metrics_sink = std::make_shared<ObservingMetricsSink>();
  register_weak_dumpers(session, surface, audio);

  auto created = make_editor(rich_draft.resource_root, opener, /*prefer_gpu=*/false);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<YACutEditor> editor = std::move(created.value());
  editor->set_metrics(std::make_shared<Metrics>(metrics_sink));

  ASSERT_TRUE(editor->load(rich_draft.json).ok());
  ASSERT_TRUE(editor->attach_surface(surface, audio).ok());

  std::mt19937_64 rng(session.seed());
  std::uniform_int_distribution<std::int64_t> pts_dist(0, 5500);
  std::uniform_int_distribution<int> vol_dist(0, 12);
  std::uniform_int_distribution<int> pct_dist(0, 99);

  bool using_rich = true;
  bool in_scrub = false;

  constexpr int kTotalOps = 120;
  for (int op = 0; op < kTotalOps; ++op) {
    const int roll = pct_dist(rng);

    if (editor->current_target() == EditorTarget::grabber) {
      if (roll < 55) {
        const Status st = editor->retarget_to_player(surface, audio);
        session.step("op#" + std::to_string(op) + " [grabber] retarget_to_player -> " +
                     status_text(st));
        ASSERT_TRUE(st.ok());
        in_scrub = false;
      } else if (roll < 80) {
        const std::chrono::milliseconds pts{pts_dist(rng)};
        auto g = editor->grabber().grab(
            pts, GrabOptions{160, 90, FillMode::aspect_fit, false, (op & 1) == 0});
        session.step("op#" + std::to_string(op) + " [grabber] grab(" +
                     std::to_string(pts.count()) + "ms) -> " +
                     (g ? "ok" : status_text(g.error())));
        ASSERT_TRUE(g.has_value());
        EXPECT_FALSE(g.value().pixels.empty());
      } else if (roll < 92) {
        using_rich = !using_rich;
        const Status st = editor->load(using_rich ? rich_draft.json : short_draft.json);
        session.step("op#" + std::to_string(op) + " [grabber] load(" +
                     (using_rich ? "rich" : "short") + ") -> " + status_text(st));
        ASSERT_TRUE(st.ok());
      } else {
        const Status dt = editor->detach_target();
        session.step("op#" + std::to_string(op) + " [grabber] detach_target -> " +
                     status_text(dt));
        ASSERT_TRUE(dt.ok());
        const Status at = editor->attach_surface(surface, audio);
        session.step("op#" + std::to_string(op) + " [none] attach_surface -> " + status_text(at));
        ASSERT_TRUE(at.ok());
        in_scrub = false;
      }
      continue;
    }

    // Active target is EditorTarget::player.
    if (roll < 10) {
      const Status st = editor->player().play();
      in_scrub = false;
      session.step("op#" + std::to_string(op) + " play -> " + status_text(st));
      ASSERT_TRUE(st.ok());
    } else if (roll < 18) {
      const Status st = editor->player().pause();
      in_scrub = false;
      session.step("op#" + std::to_string(op) + " pause -> " + status_text(st));
      ASSERT_TRUE(st.ok());
    } else if (roll < 24) {
      const Status st = editor->player().stop();
      in_scrub = false;
      session.step("op#" + std::to_string(op) + " stop -> " + status_text(st));
      ASSERT_TRUE(st.ok());
    } else if (roll < 36) {
      const std::chrono::milliseconds pts{pts_dist(rng)};
      const Status st = editor->player().seek(pts);
      in_scrub = false;
      session.step("op#" + std::to_string(op) + " seek(" + std::to_string(pts.count()) +
                   "ms) -> " + status_text(st));
      ASSERT_TRUE(st.ok());
    } else if (roll < 44) {
      const Status st = editor->player().begin_scrub();
      in_scrub = true;
      session.step("op#" + std::to_string(op) + " begin_scrub -> " + status_text(st));
      ASSERT_TRUE(st.ok());
    } else if (roll < 56) {
      if (!in_scrub) {
        const Status bs = editor->player().begin_scrub();
        session.step("op#" + std::to_string(op) + " begin_scrub(auto) -> " + status_text(bs));
        ASSERT_TRUE(bs.ok());
        in_scrub = true;
      }
      const std::chrono::milliseconds pts{pts_dist(rng)};
      const ScrubOptions opts{(op % 3 == 0) ? ScrubAccuracy::keyframe : ScrubAccuracy::auto_velocity};
      const Status st = editor->player().scrub_to(pts, opts);
      session.step("op#" + std::to_string(op) + " scrub_to(" + std::to_string(pts.count()) +
                   "ms) -> " + status_text(st));
      ASSERT_TRUE(st.ok());
    } else if (roll < 64) {
      const bool with_final = (op & 1) == 0;
      const std::optional<std::chrono::nanoseconds> final_pos =
          with_final
              ? std::optional<std::chrono::nanoseconds>{std::chrono::nanoseconds{
                    std::chrono::milliseconds{pts_dist(rng)}}}
              : std::nullopt;
      const Status st = editor->player().end_scrub(final_pos);
      in_scrub = false;
      session.step("op#" + std::to_string(op) + " end_scrub(" +
                   (with_final ? std::to_string(final_pos->count() / 1'000'000LL) + "ms" : "none") +
                   ") -> " + status_text(st));
      ASSERT_TRUE(st.ok());
    } else if (roll < 70) {
      const bool loop = (op & 1) == 0;
      const Status st = editor->player().set_loop(loop);
      session.step("op#" + std::to_string(op) + " set_loop(" + (loop ? "1" : "0") + ") -> " +
                   status_text(st));
      ASSERT_TRUE(st.ok());
    } else if (roll < 76) {
      const float vol = static_cast<float>(vol_dist(rng)) * 0.1F;
      const Status st = editor->player().set_volume(vol);
      session.step("op#" + std::to_string(op) + " set_volume(" + std::to_string(vol) + ") -> " +
                   status_text(st));
      ASSERT_TRUE(st.ok());
    } else if (roll < 81) {
      const bool mute = (op % 2) == 1;
      const Status st = editor->player().set_mute(mute);
      session.step("op#" + std::to_string(op) + " set_mute(" + (mute ? "1" : "0") + ") -> " +
                   status_text(st));
      ASSERT_TRUE(st.ok());
    } else if (roll < 87) {
      const std::chrono::milliseconds pts{pts_dist(rng)};
      const Status st = editor->player().prepare(
          PrepareOptions{std::chrono::nanoseconds{pts}, /*wait_ready=*/false});
      session.step("op#" + std::to_string(op) + " prepare(async," + std::to_string(pts.count()) +
                   "ms) -> " + status_text(st));
      ASSERT_TRUE(st.ok());
    } else if (roll < 92) {
      const Status rg = editor->retarget_to_grabber();
      in_scrub = false;
      session.step("op#" + std::to_string(op) + " retarget_to_grabber -> " + status_text(rg));
      ASSERT_TRUE(rg.ok());
      const std::chrono::milliseconds pts{pts_dist(rng)};
      auto g = editor->grabber().grab(pts, GrabOptions{160, 90, FillMode::aspect_fit, false, true});
      session.step("op#" + std::to_string(op) + " grab(" + std::to_string(pts.count()) +
                   "ms) -> " + (g ? "ok" : status_text(g.error())));
      ASSERT_TRUE(g.has_value());
      EXPECT_FALSE(g.value().pixels.empty());
    } else if (roll < 95) {
      const Status rp = editor->retarget_to_player(surface, audio);
      in_scrub = false;
      session.step("op#" + std::to_string(op) + " retarget_to_player -> " + status_text(rp));
      ASSERT_TRUE(rp.ok());
    } else if (roll < 97) {
      const Status dt = editor->detach_target();
      in_scrub = false;
      session.step("op#" + std::to_string(op) + " detach_target -> " + status_text(dt));
      ASSERT_TRUE(dt.ok());
      const Status at = editor->attach_surface(surface, audio);
      session.step("op#" + std::to_string(op) + " attach_surface -> " + status_text(at));
      ASSERT_TRUE(at.ok());
    } else {
      // Load is only valid when not playing; pause first if currently playing.
      const TransportSnapshot snap = editor->player().snapshot();
      if (snap.state == TransportState::playing) {
        const Status ps = editor->player().pause();
        session.step("op#" + std::to_string(op) + " pause(pre-load) -> " + status_text(ps));
        ASSERT_TRUE(ps.ok());
      }
      in_scrub = false;
      using_rich = !using_rich;
      const Status ld = editor->load(using_rich ? rich_draft.json : short_draft.json);
      session.step("op#" + std::to_string(op) + " load(" + (using_rich ? "rich" : "short") +
                   ") -> " + status_text(ld));
      ASSERT_TRUE(ld.ok());
    }
  }

  session.step("fuzz.teardown");
  if (editor->current_target() == EditorTarget::player && in_scrub) {
    EXPECT_TRUE(editor->player().end_scrub().ok());
  }
  EXPECT_TRUE(editor->release_resources().ok());
  EXPECT_EQ(audio->bad_samples(), std::size_t{0});
  EXPECT_TRUE(metrics_sink->samples() > 0U);
  editor.reset();
  session.clear_dumpers();
}
