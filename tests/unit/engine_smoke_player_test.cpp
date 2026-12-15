// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>

#include "support/engine_stress_harness.hpp"

namespace {

using yacut::core::ErrorCode;
using yacut::core::Metrics;
using yacut::core::Status;
using yacut::core::TransportSnapshot;
using yacut::core::TransportState;
using yacut::editor::EditorTarget;
using yacut::editor::PlayerProgress;
using yacut::editor::PrepareOptions;
using yacut::editor::ScrubAccuracy;
using yacut::editor::ScrubOptions;
using yacut::editor::YACutEditor;
using yacut::editor::YACutPlayer;
using yacut::test::stress::DraftBundle;
using yacut::test::stress::ObservingMetricsSink;
using yacut::test::stress::ObservingSurface;
using yacut::test::stress::StressAssetOpener;
using yacut::test::stress::StressSession;
using yacut::test::stress::ThreadedFakeAudioOutput;
using yacut::test::stress::make_audio_only_draft;
using yacut::test::stress::make_editor;
using yacut::test::stress::make_rich_multiclip_draft;
using yacut::test::stress::make_short_av_draft;

void register_surface_dumper(StressSession& session, std::string label,
                             const std::shared_ptr<ObservingSurface>& surface) {
  std::weak_ptr<ObservingSurface> weak_surface = surface;
  session.add_dumper(std::move(label), [weak_surface]() -> std::string {
    if (const auto locked = weak_surface.lock()) {
      return locked->summary();
    }
    return "<expired>";
  });
}

void register_audio_dumper(StressSession& session, std::string label,
                           const std::shared_ptr<ThreadedFakeAudioOutput>& audio) {
  std::weak_ptr<ThreadedFakeAudioOutput> weak_audio = audio;
  session.add_dumper(std::move(label), [weak_audio]() -> std::string {
    if (const auto locked = weak_audio.lock()) {
      return locked->summary();
    }
    return "<expired>";
  });
}

void register_metrics_dumper(StressSession& session, std::string label,
                             const std::shared_ptr<ObservingMetricsSink>& sink) {
  std::weak_ptr<ObservingMetricsSink> weak_sink = sink;
  session.add_dumper(std::move(label), [weak_sink]() -> std::string {
    if (const auto locked = weak_sink.lock()) {
      std::ostringstream os;
      os << "samples=" << locked->samples() << " wall=" << locked->wall_samples();
      return os.str();
    }
    return "<expired>";
  });
}

struct EosTracker {
  std::mutex mutex;
  std::condition_variable cv;
  double max_progress = 0.0;
  bool reached_eos = false;
  std::size_t callbacks = 0;

  void reset() {
    std::lock_guard<std::mutex> lock(mutex);
    max_progress = 0.0;
    reached_eos = false;
  }

  void on_progress(const PlayerProgress& progress) {
    bool notify = false;
    {
      std::lock_guard<std::mutex> lock(mutex);
      ++callbacks;
      if (progress.progress > max_progress) {
        max_progress = progress.progress;
      }
      if (progress.progress >= 0.999 && progress.state != TransportState::playing) {
        reached_eos = true;
        notify = true;
      }
    }
    if (notify) {
      cv.notify_all();
    }
  }

  bool wait_for_eos(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex);
    return cv.wait_for(lock, timeout, [this]() { return reached_eos; });
  }

  double observed_max_progress() {
    std::lock_guard<std::mutex> lock(mutex);
    return max_progress;
  }
};

}  // namespace

TEST(EngineSmokePlayer, FullTransportStateMachineAndNaturalEosLoop) {
  StressSession session("EngineSmokePlayer.FullTransportStateMachineAndNaturalEosLoop",
                        std::chrono::seconds{30}, 101);

  session.step("prepare short AV draft (1200ms)");
  const DraftBundle draft = make_short_av_draft(1200);
  ASSERT_TRUE(draft.valid());

  auto opener = std::make_shared<StressAssetOpener>();
  auto surface = std::make_shared<ObservingSurface>();
  auto audio = std::make_shared<ThreadedFakeAudioOutput>();
  auto tracker = std::make_shared<EosTracker>();

  register_surface_dumper(session, "surface", surface);
  register_audio_dumper(session, "audio", audio);

  session.step("create editor, load draft, attach surface + audio");
  auto created = make_editor(draft.resource_root, opener, /*prefer_gpu=*/false);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<YACutEditor> editor = std::move(created.value());
  ASSERT_TRUE(editor->load(draft.json).ok());
  ASSERT_TRUE(editor->attach_surface(surface, audio).ok());

  YACutPlayer& player = editor->player();
  player.set_progress_callback(
      [tracker](const PlayerProgress& progress) { tracker->on_progress(progress); });

  session.step("verify initial stopped state -> play -> wait frames");
  EXPECT_EQ(player.snapshot().state, TransportState::stopped);
  ASSERT_TRUE(player.play().ok());
  EXPECT_TRUE(surface->wait_for_frames(3U, std::chrono::milliseconds{3000}));
  EXPECT_EQ(player.snapshot().state, TransportState::playing);

  session.step("pause -> seek(300ms) -> play");
  ASSERT_TRUE(player.pause().ok());
  EXPECT_EQ(player.snapshot().state, TransportState::paused);
  ASSERT_TRUE(player.seek(std::chrono::milliseconds{300}).ok());
  const TransportSnapshot after_seek = player.snapshot();
  EXPECT_EQ(after_seek.state, TransportState::paused);
  EXPECT_EQ(after_seek.playhead, std::chrono::milliseconds{300});

  const std::size_t before_resume = surface->presented();
  ASSERT_TRUE(player.play().ok());
  EXPECT_TRUE(surface->wait_for_frames(before_resume + 3U, std::chrono::milliseconds{3000}));

  session.step("stop -> seek(0) -> play to natural EOS");
  ASSERT_TRUE(player.stop().ok());
  EXPECT_EQ(player.snapshot().state, TransportState::stopped);
  ASSERT_TRUE(player.seek(std::chrono::milliseconds{0}).ok());

  tracker->reset();
  ASSERT_TRUE(player.play().ok());
  const bool eos_ok = tracker->wait_for_eos(std::chrono::milliseconds{6000});
  EXPECT_TRUE(eos_ok);
  EXPECT_TRUE(tracker->observed_max_progress() >= 0.999);
  const TransportSnapshot eos_snap = player.snapshot();
  EXPECT_NE(eos_snap.state, TransportState::playing);
  EXPECT_TRUE(eos_snap.playhead >= editor->duration());

  session.step("replay from EOS -> enable loop -> play past 1.2s continuously");
  const std::size_t before_replay = surface->presented();
  ASSERT_TRUE(player.play().ok());
  EXPECT_TRUE(surface->wait_for_frames(before_replay + 3U, std::chrono::milliseconds{3000}));
  EXPECT_EQ(player.snapshot().state, TransportState::playing);

  ASSERT_TRUE(player.set_loop(true).ok());
  EXPECT_TRUE(player.loop_enabled());

  const auto loop_start = std::chrono::steady_clock::now();
  while (std::chrono::steady_clock::now() - loop_start < std::chrono::milliseconds{1350}) {
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    EXPECT_EQ(player.snapshot().state, TransportState::playing);
  }
  const std::size_t after_loop_elapsed = surface->presented();
  EXPECT_TRUE(
      surface->wait_for_frames(after_loop_elapsed + 3U, std::chrono::milliseconds{2500}));
  EXPECT_EQ(player.snapshot().state, TransportState::playing);

  session.step("pause -> stop -> verify audio integrity & clean shutdown");
  ASSERT_TRUE(player.pause().ok());
  EXPECT_EQ(player.snapshot().state, TransportState::paused);
  ASSERT_TRUE(player.stop().ok());
  EXPECT_EQ(player.snapshot().state, TransportState::stopped);

  player.set_progress_callback(nullptr);
  EXPECT_EQ(audio->bad_samples(), std::size_t{0});
  EXPECT_TRUE(audio->callbacks() > std::size_t{0});

  ASSERT_TRUE(editor->release_resources().ok());
  editor.reset();
  session.clear_dumpers();
}

TEST(EngineSmokePlayer, RapidInterruptCancellationStorm) {
  StressSession session("EngineSmokePlayer.RapidInterruptCancellationStorm",
                        std::chrono::seconds{30}, 102);

  session.step("prepare rich multiclip draft + metrics + surface + audio");
  const DraftBundle draft = make_rich_multiclip_draft();
  ASSERT_TRUE(draft.valid());

  auto opener = std::make_shared<StressAssetOpener>();
  auto surface = std::make_shared<ObservingSurface>();
  auto audio = std::make_shared<ThreadedFakeAudioOutput>();
  auto metrics_sink = std::make_shared<ObservingMetricsSink>();
  auto metrics = std::make_shared<Metrics>(metrics_sink);

  register_surface_dumper(session, "surface", surface);
  register_audio_dumper(session, "audio", audio);
  register_metrics_dumper(session, "metrics", metrics_sink);

  auto created = make_editor(draft.resource_root, opener, /*prefer_gpu=*/false);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<YACutEditor> editor = std::move(created.value());
  editor->set_metrics(metrics);
  ASSERT_TRUE(editor->load(draft.json).ok());
  ASSERT_TRUE(editor->attach_surface(surface, audio).ok());

  YACutPlayer& player = editor->player();
  const std::int64_t dur_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(editor->duration()).count();
  ASSERT_TRUE(dur_ms > 0);

  session.step("kick off initial playback before 35-op cancellation storm");
  ASSERT_TRUE(player.play().ok());
  EXPECT_TRUE(surface->wait_for_frames(2U, std::chrono::milliseconds{3000}));

  std::mt19937_64 rng(session.seed());
  std::uniform_int_distribution<int> sleep_dist(0, 15);
  std::uniform_int_distribution<std::int64_t> pos_dist(0, dur_ms);
  const float volumes[] = {0.0F, 0.25F, 0.7F, 1.0F, 1.4F};

  for (std::size_t step_idx = 0; step_idx < 35U; ++step_idx) {
    Status op_status{};
    const std::size_t kind = step_idx % 10U;
    switch (kind) {
      case 0: {
        session.step("storm[" + std::to_string(step_idx) + "] play");
        op_status = player.play();
        break;
      }
      case 1: {
        const std::int64_t target_ms = pos_dist(rng);
        session.step("storm[" + std::to_string(step_idx) + "] seek(" + std::to_string(target_ms) +
                     "ms)");
        op_status = player.seek(std::chrono::milliseconds{target_ms});
        break;
      }
      case 2: {
        session.step("storm[" + std::to_string(step_idx) + "] pause");
        op_status = player.pause();
        break;
      }
      case 3: {
        // Alternate 0, duration, negative out-of-range, and beyond-duration out-of-range.
        const std::int64_t edge_targets[] = {0, dur_ms, -300, dur_ms + 1500};
        const std::int64_t target_ms = edge_targets[(step_idx / 10U) % 4U];
        session.step("storm[" + std::to_string(step_idx) + "] edge seek(" +
                     std::to_string(target_ms) + "ms)");
        op_status = player.seek(std::chrono::milliseconds{target_ms});
        break;
      }
      case 4: {
        session.step("storm[" + std::to_string(step_idx) + "] play");
        op_status = player.play();
        break;
      }
      case 5: {
        const float vol = volumes[step_idx % 5U];
        session.step("storm[" + std::to_string(step_idx) + "] set_volume");
        op_status = player.set_volume(vol);
        break;
      }
      case 6: {
        const bool muted = ((step_idx / 10U) % 2U) == 0U;
        session.step("storm[" + std::to_string(step_idx) + "] set_mute(" +
                     (muted ? "true" : "false") + ")");
        op_status = player.set_mute(muted);
        break;
      }
      case 7: {
        const std::int64_t prep_ms = pos_dist(rng);
        session.step("storm[" + std::to_string(step_idx) + "] prepare(" + std::to_string(prep_ms) +
                     "ms, wait_ready=false)");
        op_status = player.prepare(PrepareOptions{std::chrono::milliseconds{prep_ms}, false});
        break;
      }
      case 8: {
        const bool loop_on = ((step_idx / 10U) % 2U) == 0U;
        session.step("storm[" + std::to_string(step_idx) + "] set_loop");
        op_status = player.set_loop(loop_on);
        break;
      }
      default: {
        session.step("storm[" + std::to_string(step_idx) + "] stop");
        op_status = player.stop();
        break;
      }
    }
    EXPECT_TRUE(op_status.ok());

    const int delay_ms = sleep_dist(rng);
    if (delay_ms > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds{delay_ms});
    }
  }

  session.step("post-storm recovery: seek -> play -> verify healthy presentation -> stop");
  ASSERT_TRUE(player.set_mute(false).ok());
  ASSERT_TRUE(player.set_volume(1.0F).ok());
  ASSERT_TRUE(player.set_loop(false).ok());
  ASSERT_TRUE(player.seek(std::chrono::milliseconds{600}).ok());
  const std::size_t before_recover = surface->presented();
  ASSERT_TRUE(player.play().ok());
  EXPECT_TRUE(surface->wait_for_frames(before_recover + 2U, std::chrono::milliseconds{3000}));
  ASSERT_TRUE(player.stop().ok());

  EXPECT_EQ(audio->bad_samples(), std::size_t{0});
  EXPECT_TRUE(metrics_sink->samples() > std::size_t{0});

  ASSERT_TRUE(editor->release_resources().ok());
  editor.reset();
  session.clear_dumpers();
}

TEST(EngineSmokePlayer, ScrubTortureCoalesceReverseAndInterrupts) {
  StressSession session("EngineSmokePlayer.ScrubTortureCoalesceReverseAndInterrupts",
                        std::chrono::seconds{30}, 103);

  session.step("prepare rich multiclip draft (overlap + reverse + speed)");
  const DraftBundle draft = make_rich_multiclip_draft();
  ASSERT_TRUE(draft.valid());

  auto opener = std::make_shared<StressAssetOpener>();
  auto surface = std::make_shared<ObservingSurface>();
  register_surface_dumper(session, "surface", surface);

  auto created = make_editor(draft.resource_root, opener, /*prefer_gpu=*/false);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<YACutEditor> editor = std::move(created.value());
  ASSERT_TRUE(editor->load(draft.json).ok());
  ASSERT_TRUE(editor->attach_surface(surface).ok());

  YACutPlayer& player = editor->player();

  session.step("part A: play briefly -> idempotent begin_scrub -> 40 rapid scrub_to");
  ASSERT_TRUE(player.play().ok());
  EXPECT_TRUE(surface->wait_for_frames(2U, std::chrono::milliseconds{3000}));

  ASSERT_TRUE(player.begin_scrub().ok());
  ASSERT_TRUE(player.begin_scrub().ok());  // Idempotent double call.

  // 40 scrub targets: forward across overlap & cut, backward across reversed clip,
  // oscillating across overlap (1400-1800ms) and reverse cut (3200ms), plus boundary clamps.
  const std::int64_t targets_ms[40] = {
      0,    250,  600,  1100, 1400, 1550, 1750, 1950, 2400, 2900,
      3150, 3250, 3600, 4100, 4600, 4950, 5000, 4700, 4300, 3850,
      3400, 3200, 3100, 2700, 2100, 1700, 1500, 1300, 800,  200,
      1450, 1750, 1500, 1800, 3150, 3250, 3180, 3300, 4400, 2600,
  };
  const ScrubAccuracy modes[3] = {
      ScrubAccuracy::auto_velocity,
      ScrubAccuracy::exact,
      ScrubAccuracy::keyframe,
  };

  for (std::size_t idx = 0; idx < 40U; ++idx) {
    const ScrubOptions opts{modes[idx % 3U]};
    ASSERT_TRUE(player.scrub_to(std::chrono::milliseconds{targets_ms[idx]}, opts).ok());
    if ((idx % 4U) == 0U) {
      std::this_thread::sleep_for(std::chrono::milliseconds{2});
    }
  }

  session.step("part A: end_scrub(2500ms) -> verify paused state & frame presented");
  const std::size_t before_end_scrub = surface->presented();
  ASSERT_TRUE(player.end_scrub(std::chrono::milliseconds{2500}).ok());
  const TransportSnapshot settled = player.snapshot();
  EXPECT_EQ(settled.state, TransportState::paused);
  EXPECT_EQ(settled.playhead, std::chrono::milliseconds{2500});
  EXPECT_TRUE(surface->presented() > before_end_scrub);

  session.step("part B1: begin_scrub -> 15 scrub_to -> interrupt directly with seek()");
  ASSERT_TRUE(player.begin_scrub().ok());
  for (std::size_t idx = 0; idx < 15U; ++idx) {
    const std::int64_t pos_ms = static_cast<std::int64_t>((idx * 340U) % 4900U);
    ASSERT_TRUE(player.scrub_to(std::chrono::milliseconds{pos_ms}, ScrubOptions{modes[idx % 3U]})
                    .ok());
  }
  ASSERT_TRUE(player.seek(std::chrono::milliseconds{1200}).ok());
  EXPECT_EQ(player.snapshot().playhead, std::chrono::milliseconds{1200});

  session.step("part B2: begin_scrub -> 15 scrub_to -> interrupt directly with stop()");
  ASSERT_TRUE(player.begin_scrub().ok());
  for (std::size_t idx = 0; idx < 15U; ++idx) {
    const std::int64_t pos_ms = static_cast<std::int64_t>(4800U - idx * 300U);
    ASSERT_TRUE(player.scrub_to(std::chrono::milliseconds{pos_ms}, ScrubOptions{modes[idx % 3U]})
                    .ok());
  }
  ASSERT_TRUE(player.stop().ok());
  EXPECT_EQ(player.snapshot().state, TransportState::stopped);

  session.step("part B3: begin_scrub -> 15 scrub_to -> interrupt directly with play()");
  ASSERT_TRUE(player.begin_scrub().ok());
  for (std::size_t idx = 0; idx < 15U; ++idx) {
    const std::int64_t pos_ms = static_cast<std::int64_t>(500U + idx * 200U);
    ASSERT_TRUE(player.scrub_to(std::chrono::milliseconds{pos_ms}, ScrubOptions{modes[idx % 3U]})
                    .ok());
  }
  const std::size_t before_play_interrupt = surface->presented();
  ASSERT_TRUE(player.play().ok());
  EXPECT_TRUE(
      surface->wait_for_frames(before_play_interrupt + 3U, std::chrono::milliseconds{3000}));
  EXPECT_EQ(player.snapshot().state, TransportState::playing);

  session.step("stop and release resources");
  ASSERT_TRUE(player.stop().ok());
  ASSERT_TRUE(editor->release_resources().ok());
  editor.reset();
  session.clear_dumpers();
}

TEST(EngineSmokePlayer, PrewarmPrepareRacingWithSeekStopAndDraftReload) {
  StressSession session("EngineSmokePlayer.PrewarmPrepareRacingWithSeekStopAndDraftReload",
                        std::chrono::seconds{30}, 104);

  session.step("prepare rich & short drafts with tight decode_session_soft_limit=2");
  const DraftBundle rich_draft = make_rich_multiclip_draft();
  const DraftBundle short_draft = make_short_av_draft(1500);
  ASSERT_TRUE(rich_draft.valid());
  ASSERT_TRUE(short_draft.valid());

  auto opener = std::make_shared<StressAssetOpener>();
  auto surface = std::make_shared<ObservingSurface>();
  auto audio = std::make_shared<ThreadedFakeAudioOutput>();
  register_surface_dumper(session, "surface", surface);
  register_audio_dumper(session, "audio", audio);

  auto created = make_editor(rich_draft.resource_root, opener, /*prefer_gpu=*/false,
                             std::chrono::milliseconds{2000}, std::chrono::milliseconds{2000},
                             /*decode_session_soft_limit=*/2U);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<YACutEditor> editor = std::move(created.value());
  ASSERT_TRUE(editor->load(rich_draft.json).ok());
  ASSERT_TRUE(editor->attach_surface(surface, audio).ok());

  YACutPlayer& player = editor->player();

  const std::int64_t prewarm_targets[4][4] = {
      {1500, 3400, 200, 4200},
      {3300, 1600, 4500, 500},
      {400, 3800, 1450, 2800},
      {3600, 100, 2200, 4600},
  };

  for (std::size_t round = 0; round < 4U; ++round) {
    session.step("round " + std::to_string(round) + ": prepare(async) + play + seek storms");
    ASSERT_TRUE(
        player.prepare(PrepareOptions{std::chrono::milliseconds{prewarm_targets[round][0]}, false})
            .ok());
    ASSERT_TRUE(player.play().ok());
    ASSERT_TRUE(player.seek(std::chrono::milliseconds{prewarm_targets[round][1]}).ok());
    ASSERT_TRUE(
        player.prepare(PrepareOptions{std::chrono::milliseconds{prewarm_targets[round][2]}, false})
            .ok());
    ASSERT_TRUE(player.seek(std::chrono::milliseconds{prewarm_targets[round][3]}).ok());

    session.step("round " + std::to_string(round) + ": stop -> prepare(wait_ready=true)");
    ASSERT_TRUE(player.stop().ok());
    const Status sync_prep =
        player.prepare(PrepareOptions{std::chrono::milliseconds{prewarm_targets[round][1]}, true});
    EXPECT_TRUE(sync_prep.ok() || sync_prep.error() == ErrorCode::cancelled);

    session.step("round " + std::to_string(round) + ": async prepare racing with load(short)");
    ASSERT_TRUE(player.prepare(PrepareOptions{std::chrono::milliseconds{3500}, false}).ok());
    ASSERT_TRUE(editor->load(short_draft.json).ok());
    EXPECT_EQ(editor->duration(), std::chrono::milliseconds{1500});

    const std::size_t before_short_play = surface->presented();
    ASSERT_TRUE(player.play().ok());
    EXPECT_TRUE(surface->wait_for_frames(before_short_play + 2U, std::chrono::milliseconds{3000}));
    ASSERT_TRUE(player.stop().ok());

    session.step("round " + std::to_string(round) + ": async prepare racing with load(rich)");
    ASSERT_TRUE(player.prepare(PrepareOptions{std::chrono::milliseconds{800}, false}).ok());
    ASSERT_TRUE(editor->load(rich_draft.json).ok());
    EXPECT_EQ(editor->duration(), std::chrono::milliseconds{5000});

    ASSERT_TRUE(player.prepare(PrepareOptions{std::chrono::milliseconds{3400}, true}).ok());
    ASSERT_TRUE(player.seek(std::chrono::milliseconds{3400}).ok());
    const std::size_t before_rich_play = surface->presented();
    ASSERT_TRUE(player.play().ok());
    EXPECT_TRUE(surface->wait_for_frames(before_rich_play + 2U, std::chrono::milliseconds{3000}));
    ASSERT_TRUE(player.stop().ok());
  }

  EXPECT_EQ(audio->bad_samples(), std::size_t{0});
  EXPECT_TRUE(surface->presented() > std::size_t{0});

  ASSERT_TRUE(editor->release_resources().ok());
  editor.reset();
  session.clear_dumpers();
}

TEST(EngineSmokePlayer, DrainTimeoutOrphanedSessionReaperTorture) {
  StressSession session("EngineSmokePlayer.DrainTimeoutOrphanedSessionReaperTorture",
                        std::chrono::seconds{30}, 105);

  const DraftBundle draft = make_short_av_draft(1500);
  ASSERT_TRUE(draft.valid());
  auto opener = std::make_shared<StressAssetOpener>();

  for (std::size_t round = 0; round < 3U; ++round) {
    session.step("round " + std::to_string(round) + ": create editor (80ms drain/refresh timeout)");
    auto surface = std::make_shared<ObservingSurface>();
    auto metrics_sink = std::make_shared<ObservingMetricsSink>();
    auto metrics = std::make_shared<Metrics>(metrics_sink);

    std::weak_ptr<ObservingSurface> weak_surface = surface;
    std::weak_ptr<ObservingMetricsSink> weak_sink = metrics_sink;

    struct UnblockGuard {
      std::weak_ptr<ObservingSurface> target;
      ~UnblockGuard() {
        if (const auto locked = target.lock()) {
          locked->unblock();
        }
      }
    } unblock_guard{weak_surface};

    register_surface_dumper(session, "surface_r" + std::to_string(round), surface);
    register_metrics_dumper(session, "metrics_r" + std::to_string(round), metrics_sink);

    auto created = make_editor(draft.resource_root, opener, /*prefer_gpu=*/false,
                               std::chrono::milliseconds{80}, std::chrono::milliseconds{80});
    ASSERT_TRUE(created.has_value());
    std::unique_ptr<YACutEditor> editor = std::move(created.value());
    editor->set_metrics(metrics);

    // Drop local strong references to metrics so only editor/runtime/orphan reaper own them.
    metrics.reset();
    metrics_sink.reset();

    ASSERT_TRUE(editor->load(draft.json).ok());
    ASSERT_TRUE(editor->attach_surface(surface).ok());

    session.step("round " + std::to_string(round) + ": arm_block -> play -> wait_blocked");
    surface->arm_block();
    ASSERT_TRUE(editor->player().play().ok());
    ASSERT_TRUE(surface->wait_blocked(std::chrono::milliseconds{3000}));

    session.step("round " + std::to_string(round) + ": verify seek fails with timeout while blocked");
    const Status seek_st = editor->player().seek(std::chrono::milliseconds{500});
    EXPECT_EQ(seek_st.error(), ErrorCode::timeout);

    session.step("round " + std::to_string(round) +
                 ": destroy editor while still blocked (trigger OrphanedSession reaper)");
    editor.reset();

    // While present() is still blocked, the orphaned reaper must keep both surface and metrics alive.
    EXPECT_FALSE(weak_surface.expired());
    EXPECT_FALSE(weak_sink.expired());

    session.step("round " + std::to_string(round) +
                 ": unblock surface -> drop local owner -> wait for reaper cleanup");
    surface->unblock();
    surface.reset();

    const auto reap_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{4000};
    while ((!weak_surface.expired() || !weak_sink.expired()) &&
           std::chrono::steady_clock::now() < reap_deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    EXPECT_TRUE(weak_surface.expired());
    EXPECT_TRUE(weak_sink.expired());

    session.clear_dumpers();
  }
}

TEST(EngineSmokePlayer, AudioVideoChaosWithBluetoothLatencyAndMuteToggle) {
  StressSession session("EngineSmokePlayer.AudioVideoChaosWithBluetoothLatencyAndMuteToggle",
                        std::chrono::seconds{30}, 106);

  session.step("prepare rich multiclip draft + 150ms Bluetooth-latency audio output");
  const DraftBundle draft = make_rich_multiclip_draft();
  ASSERT_TRUE(draft.valid());

  auto opener = std::make_shared<StressAssetOpener>();
  auto surface = std::make_shared<ObservingSurface>();
  auto audio = std::make_shared<ThreadedFakeAudioOutput>(
      std::chrono::milliseconds{150}, std::size_t{480}, std::chrono::milliseconds{5});
  auto tracker = std::make_shared<EosTracker>();

  register_surface_dumper(session, "surface", surface);
  register_audio_dumper(session, "audio", audio);

  auto created = make_editor(draft.resource_root, opener, /*prefer_gpu=*/false);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<YACutEditor> editor = std::move(created.value());
  ASSERT_TRUE(editor->load(draft.json).ok());
  ASSERT_TRUE(editor->attach_surface(surface, audio).ok());

  YACutPlayer& player = editor->player();
  player.set_progress_callback(
      [tracker](const PlayerProgress& progress) { tracker->on_progress(progress); });

  session.step("play and toggle mute/volume across fade-in and cuts");
  ASSERT_TRUE(player.play().ok());
  EXPECT_TRUE(surface->wait_for_frames(3U, std::chrono::milliseconds{3000}));

  const float volume_seq[] = {0.0F, 0.3F, 1.0F, 1.5F, 0.3F, 1.0F};
  for (std::size_t idx = 0; idx < 6U; ++idx) {
    ASSERT_TRUE(player.set_mute((idx % 2U) == 0U).ok());
    ASSERT_TRUE(player.set_volume(volume_seq[idx]).ok());
    std::this_thread::sleep_for(std::chrono::milliseconds{15});
  }

  session.step("seek across fade-in (50ms) and overlap cut (1500ms) with mute toggles");
  ASSERT_TRUE(player.seek(std::chrono::milliseconds{50}).ok());
  ASSERT_TRUE(player.set_mute(false).ok());
  ASSERT_TRUE(player.set_volume(1.0F).ok());
  std::this_thread::sleep_for(std::chrono::milliseconds{80});

  ASSERT_TRUE(player.seek(std::chrono::milliseconds{1500}).ok());
  ASSERT_TRUE(player.set_mute(true).ok());
  std::this_thread::sleep_for(std::chrono::milliseconds{25});
  ASSERT_TRUE(player.set_mute(false).ok());
  ASSERT_TRUE(player.set_volume(1.5F).ok());
  std::this_thread::sleep_for(std::chrono::milliseconds{80});

  session.step("seek across reverse cut (3250ms) -> pause -> resume");
  ASSERT_TRUE(player.seek(std::chrono::milliseconds{3250}).ok());
  ASSERT_TRUE(player.pause().ok());
  EXPECT_EQ(player.snapshot().state, TransportState::paused);
  std::this_thread::sleep_for(std::chrono::milliseconds{30});
  ASSERT_TRUE(player.set_volume(1.0F).ok());
  ASSERT_TRUE(player.set_mute(false).ok());
  ASSERT_TRUE(player.play().ok());
  std::this_thread::sleep_for(std::chrono::milliseconds{80});

  session.step("seek near end (4400ms) across fade-out and drain cleanly to natural EOS");
  tracker->reset();
  ASSERT_TRUE(player.seek(std::chrono::milliseconds{4400}).ok());
  const bool eos_ok = tracker->wait_for_eos(std::chrono::milliseconds{5000});
  EXPECT_TRUE(eos_ok);
  EXPECT_TRUE(tracker->observed_max_progress() >= 0.999);
  EXPECT_NE(player.snapshot().state, TransportState::playing);

  player.set_progress_callback(nullptr);
  EXPECT_TRUE(audio->callbacks() > std::size_t{0});
  EXPECT_TRUE(audio->non_silent_callbacks() > std::size_t{0});
  EXPECT_EQ(audio->bad_samples(), std::size_t{0});

  ASSERT_TRUE(editor->release_resources().ok());
  editor.reset();
  session.clear_dumpers();
}

TEST(EngineSmokePlayer, LiveDraftReloadMatrixAndFailureRollback) {
  StressSession session("EngineSmokePlayer.LiveDraftReloadMatrixAndFailureRollback",
                        std::chrono::seconds{30}, 107);

  session.step("prepare rich, short, and audio-only drafts");
  const DraftBundle rich_draft = make_rich_multiclip_draft();
  const DraftBundle short_draft = make_short_av_draft(1400);
  const DraftBundle audio_draft = make_audio_only_draft(1800);
  ASSERT_TRUE(rich_draft.valid());
  ASSERT_TRUE(short_draft.valid());
  ASSERT_TRUE(audio_draft.valid());

  const std::string missing_asset_json = R"json({
    "version": 1,
    "canvas": {"width": 640, "height": 360},
    "assets": [{"id": "missing", "path": "media/does-not-exist-98.mp4"}],
    "tracks": [
      {"id": "v1", "kind": "video", "clips": [
        {"id": "c-missing", "type": "video", "asset": "missing", "layer": 0,
         "timeline": {"start": 0, "end": 2000}, "source": {"in": 0, "out": 2000}}
      ]}
    ]
  })json";

  auto opener = std::make_shared<StressAssetOpener>();
  auto surface = std::make_shared<ObservingSurface>();
  auto audio = std::make_shared<ThreadedFakeAudioOutput>();
  register_surface_dumper(session, "surface", surface);
  register_audio_dumper(session, "audio", audio);

  auto created = make_editor(rich_draft.resource_root, opener, /*prefer_gpu=*/false);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<YACutEditor> editor = std::move(created.value());
  ASSERT_TRUE(editor->load(rich_draft.json).ok());
  ASSERT_TRUE(editor->attach_surface(surface, audio).ok());

  YACutPlayer& player = editor->player();

  session.step("start playback -> verify load() while PLAYING is rejected and playback continues");
  ASSERT_TRUE(player.play().ok());
  EXPECT_TRUE(surface->wait_for_frames(3U, std::chrono::milliseconds{3000}));

  const Status reload_playing = editor->load(short_draft.json);
  EXPECT_FALSE(reload_playing.ok());
  EXPECT_EQ(editor->duration(), std::chrono::milliseconds{5000});
  EXPECT_EQ(player.snapshot().state, TransportState::playing);

  const std::size_t frames_after_reject = surface->presented();
  EXPECT_TRUE(
      surface->wait_for_frames(frames_after_reject + 3U, std::chrono::milliseconds{3000}));

  session.step("pause/stop -> reload audio-only draft -> play & seek -> stop");
  ASSERT_TRUE(player.pause().ok());
  ASSERT_TRUE(player.stop().ok());
  ASSERT_TRUE(editor->load(audio_draft.json).ok());
  EXPECT_EQ(editor->duration(), std::chrono::milliseconds{1800});
  EXPECT_EQ(editor->canvas_width(), std::uint32_t{320});
  EXPECT_EQ(editor->canvas_height(), std::uint32_t{180});

  const std::size_t audio_cb_before = audio->callbacks();
  ASSERT_TRUE(player.play().ok());
  std::this_thread::sleep_for(std::chrono::milliseconds{100});
  EXPECT_TRUE(audio->callbacks() > audio_cb_before);
  ASSERT_TRUE(player.seek(std::chrono::milliseconds{600}).ok());
  std::this_thread::sleep_for(std::chrono::milliseconds{60});
  ASSERT_TRUE(player.stop().ok());

  session.step("reload invalid JSON -> verify rollback preserves audio-only draft");
  const Status invalid_json_st = editor->load("{broken");
  EXPECT_FALSE(invalid_json_st.ok());
  EXPECT_TRUE(editor->loaded());
  EXPECT_EQ(editor->duration(), std::chrono::milliseconds{1800});
  EXPECT_EQ(editor->canvas_width(), std::uint32_t{320});

  session.step("reload missing-asset draft -> verify offline clip succeeds with warning & plays");
  const Status missing_st = editor->load(missing_asset_json);
  ASSERT_TRUE(missing_st.ok());
  EXPECT_TRUE(editor->loaded());
  EXPECT_FALSE(editor->warnings().empty());
  EXPECT_EQ(editor->duration(), std::chrono::milliseconds{2000});
  EXPECT_EQ(editor->canvas_width(), std::uint32_t{640});
  ASSERT_TRUE(player.play().ok());
  std::this_thread::sleep_for(std::chrono::milliseconds{80});
  ASSERT_TRUE(player.stop().ok());

  session.step("reload rich multiclip draft -> play -> verify frames present cleanly");
  ASSERT_TRUE(editor->load(rich_draft.json).ok());
  EXPECT_EQ(editor->duration(), std::chrono::milliseconds{5000});
  EXPECT_EQ(editor->canvas_width(), std::uint32_t{480});
  EXPECT_EQ(editor->canvas_height(), std::uint32_t{270});

  const std::size_t frames_before_rich = surface->presented();
  ASSERT_TRUE(player.play().ok());
  EXPECT_TRUE(surface->wait_for_frames(frames_before_rich + 4U, std::chrono::milliseconds{3000}));
  ASSERT_TRUE(player.stop().ok());

  EXPECT_EQ(audio->bad_samples(), std::size_t{0});
  ASSERT_TRUE(editor->release_resources().ok());
  editor.reset();
  session.clear_dumpers();
}

TEST(EngineSmokePlayer, MobileSurfaceRecycleDetachReattachAndMetricsReplacement) {
  StressSession session(
      "EngineSmokePlayer.MobileSurfaceRecycleDetachReattachAndMetricsReplacement",
      std::chrono::seconds{30}, 108);

  session.step("prepare rich multiclip draft + initial metrics1 + Surface A");
  const DraftBundle draft = make_rich_multiclip_draft();
  ASSERT_TRUE(draft.valid());

  auto opener = std::make_shared<StressAssetOpener>();
  auto sink1 = std::make_shared<ObservingMetricsSink>();
  auto metrics1 = std::make_shared<Metrics>(sink1);
  auto surface_a = std::make_shared<ObservingSurface>();
  std::weak_ptr<ObservingSurface> weak_a = surface_a;

  register_surface_dumper(session, "surface_a", surface_a);
  register_metrics_dumper(session, "metrics1", sink1);

  auto created = make_editor(draft.resource_root, opener, /*prefer_gpu=*/false);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<YACutEditor> editor = std::move(created.value());
  editor->set_metrics(metrics1);
  ASSERT_TRUE(editor->load(draft.json).ok());
  ASSERT_TRUE(editor->attach_surface(surface_a).ok());

  session.step("seek(1200ms) -> play on Surface A -> capture playhead before detach_target");
  ASSERT_TRUE(editor->player().seek(std::chrono::milliseconds{1200}).ok());
  ASSERT_TRUE(editor->player().play().ok());
  EXPECT_TRUE(surface_a->wait_for_frames(4U, std::chrono::milliseconds{3000}));
  const std::chrono::nanoseconds min_expected_bookmark = editor->player().snapshot().playhead;
  EXPECT_TRUE(min_expected_bookmark >= std::chrono::milliseconds{1200});

  session.step("detach_target() -> destroy Surface A -> verify Surface A expired");
  ASSERT_TRUE(editor->detach_target().ok());
  EXPECT_EQ(editor->current_target(), EditorTarget::none);
  EXPECT_FALSE(editor->player().active());
  surface_a.reset();
  EXPECT_TRUE(weak_a.expired());
  EXPECT_TRUE(sink1->samples() > std::size_t{0});

  session.step("set_metrics(metrics2) while idle -> retarget_to_player(Surface B)");
  auto sink2 = std::make_shared<ObservingMetricsSink>();
  auto metrics2 = std::make_shared<Metrics>(sink2);
  editor->set_metrics(metrics2);
  register_metrics_dumper(session, "metrics2", sink2);

  auto surface_b = std::make_shared<ObservingSurface>();
  std::weak_ptr<ObservingSurface> weak_b = surface_b;
  register_surface_dumper(session, "surface_b", surface_b);

  ASSERT_TRUE(editor->retarget_to_player(surface_b).ok());
  EXPECT_EQ(editor->current_target(), EditorTarget::player);
  EXPECT_TRUE(editor->player().active());

  const std::chrono::nanoseconds restored_playhead = editor->player().snapshot().playhead;
  EXPECT_TRUE(restored_playhead >= min_expected_bookmark);
  EXPECT_TRUE(restored_playhead <= editor->duration());
  EXPECT_TRUE(surface_b->presented() >= std::size_t{1});

  session.step("resume playback on Surface B -> verify frames & metrics2 active");
  const std::size_t before_b_play = surface_b->presented();
  ASSERT_TRUE(editor->player().play().ok());
  EXPECT_TRUE(surface_b->wait_for_frames(before_b_play + 4U, std::chrono::milliseconds{3000}));
  EXPECT_TRUE(sink2->samples() > std::size_t{0});

  session.step("try set_metrics(metrics3) while active -> verify safely ignored");
  auto sink3 = std::make_shared<ObservingMetricsSink>();
  auto metrics3 = std::make_shared<Metrics>(sink3);
  register_metrics_dumper(session, "metrics3", sink3);
  const std::size_t sink2_before_ignored = sink2->samples();
  editor->set_metrics(metrics3);

  const std::size_t before_b_more = surface_b->presented();
  EXPECT_TRUE(surface_b->wait_for_frames(before_b_more + 3U, std::chrono::milliseconds{3000}));
  EXPECT_EQ(sink3->samples(), std::size_t{0});
  EXPECT_TRUE(sink2->samples() > sink2_before_ignored);

  session.step("release_resources() -> destroy Surface B -> re-attach_surface(Surface C)");
  ASSERT_TRUE(editor->release_resources().ok());
  EXPECT_EQ(editor->current_target(), EditorTarget::none);
  EXPECT_FALSE(editor->player().active());
  surface_b.reset();
  EXPECT_TRUE(weak_b.expired());

  auto surface_c = std::make_shared<ObservingSurface>();
  register_surface_dumper(session, "surface_c", surface_c);
  ASSERT_TRUE(editor->attach_surface(surface_c).ok());
  ASSERT_TRUE(editor->player().play().ok());
  EXPECT_TRUE(surface_c->wait_for_frames(4U, std::chrono::milliseconds{3000}));
  ASSERT_TRUE(editor->player().stop().ok());

  ASSERT_TRUE(editor->release_resources().ok());
  editor.reset();
  session.clear_dumpers();
}
