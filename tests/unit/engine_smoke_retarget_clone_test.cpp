// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// 引擎热形态切换（Player <-> Grabber <-> Exporter）、clone() 并发扇出、
// GPU 离屏逃逸 FrameRef 生命周期以及短命启停风暴冒烟与契约测试。

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <utility>

#include "support/engine_stress_harness.hpp"
#include "support/test_framework.hpp"

namespace {

using yacut::core::ErrorCode;
using yacut::core::FrameRef;
using yacut::core::Metrics;
using yacut::core::Status;
using yacut::core::TransportState;
using yacut::editor::EditorTarget;
using yacut::editor::ExportConfig;
using yacut::editor::ExportSnapshot;
using yacut::editor::ExportState;
using yacut::editor::GrabbedFrame;
using yacut::editor::GrabSaveOptions;
using yacut::editor::YACutEditor;
using yacut::hal::GpuTexture;
using yacut::hal::ImageEncodeFormat;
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

bool is_valid_grabbed_frame(const GrabbedFrame& frame, std::uint32_t expected_w,
                            std::uint32_t expected_h) noexcept {
  if (frame.width != expected_w || frame.height != expected_h) {
    return false;
  }
  if (frame.stride < frame.width * 4U) {
    return false;
  }
  const std::size_t expected_bytes =
      static_cast<std::size_t>(frame.stride) * static_cast<std::size_t>(frame.height);
  if (frame.pixels.size() != expected_bytes || frame.pixels.empty()) {
    return false;
  }
  for (std::uint8_t byte : frame.pixels) {
    if (byte != 0U) {
      return true;
    }
  }
  return false;
}

bool file_non_empty(const std::filesystem::path& path) noexcept {
  std::error_code ec;
  if (!std::filesystem::exists(path, ec) || ec) {
    return false;
  }
  const std::uintmax_t sz = std::filesystem::file_size(path, ec);
  return !ec && sz > 0U;
}

bool has_png_signature(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return false;
  }
  unsigned char magic[8] = {};
  in.read(reinterpret_cast<char*>(magic), sizeof(magic));
  if (in.gcount() != 8) {
    return false;
  }
  return magic[0] == 0x89U && magic[1] == 0x50U && magic[2] == 0x4EU && magic[3] == 0x47U &&
         magic[4] == 0x0DU && magic[5] == 0x0AU && magic[6] == 0x1AU && magic[7] == 0x0AU;
}

void register_surface_dumper(StressSession& session, std::string label,
                             const std::shared_ptr<ObservingSurface>& surface) {
  std::weak_ptr<ObservingSurface> weak_surface = surface;
  session.add_dumper(std::move(label), [weak_surface]() -> std::string {
    if (auto locked = weak_surface.lock()) {
      return locked->summary();
    }
    return "<destroyed>";
  });
}

void register_audio_dumper(StressSession& session, std::string label,
                           const std::shared_ptr<ThreadedFakeAudioOutput>& audio) {
  std::weak_ptr<ThreadedFakeAudioOutput> weak_audio = audio;
  session.add_dumper(std::move(label), [weak_audio]() -> std::string {
    if (auto locked = weak_audio.lock()) {
      return locked->summary();
    }
    return "<destroyed>";
  });
}

struct WorkerResult {
  bool ok = true;
  std::string error;

  void fail(std::string msg) {
    if (ok) {
      ok = false;
      error = std::move(msg);
    }
  }
};

}  // namespace

TEST(EngineSmokeRetargetClone, HotRetargetCarouselPlayerGrabberExporter) {
  StressSession session("EngineSmokeRetargetClone.HotRetargetCarouselPlayerGrabberExporter",
                        std::chrono::seconds{30}, 1001);

  const DraftBundle draft = make_short_av_draft(1200);
  ASSERT_TRUE(draft.valid());
  TempDirGuard tmp("hot_retarget_carousel");

  auto opener = std::make_shared<StressAssetOpener>();
  session.step("create and load short av draft");
  auto created = make_editor(draft.resource_root, opener, /*prefer_gpu=*/false);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<YACutEditor> editor = std::move(created.value());
  ASSERT_TRUE(editor->load(draft.json).ok());

  const std::uint32_t canvas_w = editor->canvas_width();
  const std::uint32_t canvas_h = editor->canvas_height();
  EXPECT_EQ(canvas_w, 320U);
  EXPECT_EQ(canvas_h, 180U);

  const std::chrono::milliseconds grab_times[3] = {
      std::chrono::milliseconds{0},
      std::chrono::milliseconds{500},
      std::chrono::milliseconds{1000},
  };

  for (int round = 0; round < 3; ++round) {
    const std::string tag = "round=" + std::to_string(round);
    ObservingSurface::Options surf_opts{};
    surf_opts.width = canvas_w;
    surf_opts.height = canvas_h;
    auto surface_a = std::make_shared<ObservingSurface>(surf_opts);
    auto surface_b = std::make_shared<ObservingSurface>(surf_opts);
    auto audio = std::make_shared<ThreadedFakeAudioOutput>();

    register_surface_dumper(session, "surface_a_" + std::to_string(round), surface_a);
    register_surface_dumper(session, "surface_b_" + std::to_string(round), surface_b);
    register_audio_dumper(session, "audio_" + std::to_string(round), audio);

    session.step(tag + " attach_surface(A) + play 150ms + seek 400ms");
    ASSERT_TRUE(editor->attach_surface(surface_a, audio).ok());
    EXPECT_EQ(editor->current_target(), EditorTarget::player);
    EXPECT_TRUE(editor->player().active());
    ASSERT_TRUE(editor->player().play().ok());
    EXPECT_TRUE(surface_a->wait_for_frames(1U, std::chrono::milliseconds{2500}));
    std::this_thread::sleep_for(std::chrono::milliseconds{150});

    ASSERT_TRUE(editor->player().seek(std::chrono::milliseconds{400}).ok());
    ASSERT_TRUE(editor->player().pause().ok());
    const std::chrono::nanoseconds bookmark_before = editor->player().snapshot().playhead;
    EXPECT_TRUE(bookmark_before >= std::chrono::milliseconds{350});

    session.step(tag + " retarget_to_grabber + grab 3 timestamps");
    ASSERT_TRUE(editor->retarget_to_grabber().ok());
    EXPECT_EQ(editor->current_target(), EditorTarget::grabber);
    EXPECT_TRUE(editor->grabber().active());
    EXPECT_FALSE(editor->player().active());
    for (const auto& ts : grab_times) {
      auto grabbed = editor->grabber().grab(ts);
      ASSERT_TRUE(grabbed.has_value());
      EXPECT_TRUE(is_valid_grabbed_frame(grabbed.value(), canvas_w, canvas_h));
    }

    session.step(tag + " retarget_to_exporter + export mp4");
    const std::filesystem::path mp4_path =
        tmp.path() / ("carousel_round_" + std::to_string(round) + ".mp4");
    ExportConfig exp_cfg{};
    exp_cfg.output_path = mp4_path.string();
    exp_cfg.export_in = std::chrono::milliseconds{0};
    exp_cfg.export_out = std::chrono::milliseconds{600};
    ASSERT_TRUE(editor->retarget_to_exporter(exp_cfg).ok());
    EXPECT_EQ(editor->current_target(), EditorTarget::exporter);
    EXPECT_TRUE(editor->exporter().active());
    ASSERT_TRUE(editor->exporter().start().ok());
    ASSERT_TRUE(editor->exporter().wait().ok());
    const ExportSnapshot exp_snap = editor->exporter().snapshot();
    EXPECT_EQ(exp_snap.state, ExportState::completed);
    EXPECT_TRUE(exp_snap.committed_frames > 0U);
    EXPECT_TRUE(file_non_empty(mp4_path));

    session.step(tag + " retarget_to_player(B) + verify bookmark + play");
    ASSERT_TRUE(editor->retarget_to_player(surface_b, audio).ok());
    EXPECT_EQ(editor->current_target(), EditorTarget::player);
    EXPECT_TRUE(editor->player().active());
    const std::chrono::nanoseconds restored = editor->player().snapshot().playhead;
    const std::int64_t diff_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(restored - bookmark_before).count();
    const std::int64_t abs_diff_ms = diff_ms < 0 ? -diff_ms : diff_ms;
    EXPECT_TRUE(abs_diff_ms <= 80);

    const std::size_t before_b = surface_b->presented();
    ASSERT_TRUE(editor->player().play().ok());
    EXPECT_TRUE(surface_b->wait_for_frames(before_b + 2U, std::chrono::milliseconds{2500}));

    session.step(tag + " detach_target");
    ASSERT_TRUE(editor->detach_target().ok());
    EXPECT_EQ(editor->current_target(), EditorTarget::none);
    EXPECT_FALSE(editor->player().active());
    EXPECT_EQ(audio->bad_samples(), 0U);

    session.clear_dumpers();
  }

  session.step("release_resources");
  ASSERT_TRUE(editor->release_resources().ok());
}

TEST(EngineSmokeRetargetClone, RetargetUnderActivePlaybackAndScrubFire) {
  StressSession session("EngineSmokeRetargetClone.RetargetUnderActivePlaybackAndScrubFire",
                        std::chrono::seconds{30}, 1002);

  const DraftBundle draft = make_rich_multiclip_draft();
  ASSERT_TRUE(draft.valid());
  TempDirGuard tmp("retarget_under_fire");

  auto opener = std::make_shared<StressAssetOpener>();
  session.step("create and load rich multiclip draft");
  auto created = make_editor(draft.resource_root, opener, /*prefer_gpu=*/false);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<YACutEditor> editor = std::move(created.value());
  ASSERT_TRUE(editor->load(draft.json).ok());

  ObservingSurface::Options surf_opts{};
  surf_opts.width = editor->canvas_width();
  surf_opts.height = editor->canvas_height();
  auto surface = std::make_shared<ObservingSurface>(surf_opts);
  auto audio = std::make_shared<ThreadedFakeAudioOutput>();
  register_surface_dumper(session, "surface", surface);
  register_audio_dumper(session, "audio", audio);

  session.step("attach_surface + active play");
  ASSERT_TRUE(editor->attach_surface(surface, audio).ok());
  ASSERT_TRUE(editor->player().play().ok());
  ASSERT_TRUE(surface->wait_for_frames(2U, std::chrono::milliseconds{3000}));
  EXPECT_EQ(editor->player().snapshot().state, TransportState::playing);

  session.step("retarget_to_grabber directly from active playback (no stop)");
  ASSERT_TRUE(editor->retarget_to_grabber().ok());
  EXPECT_EQ(editor->current_target(), EditorTarget::grabber);
  auto grabbed = editor->grabber().grab(std::chrono::milliseconds{1500});
  ASSERT_TRUE(grabbed.has_value());
  EXPECT_TRUE(
      is_valid_grabbed_frame(grabbed.value(), editor->canvas_width(), editor->canvas_height()));

  session.step("retarget_to_player + begin_scrub + rapid scrub_to storm");
  ASSERT_TRUE(editor->retarget_to_player(surface, audio).ok());
  ASSERT_TRUE(editor->player().begin_scrub().ok());
  const std::int64_t scrub_points_ms[] = {200, 600, 1200, 1800, 2600, 3500, 4200, 3100, 2000, 1200};
  for (std::int64_t ms : scrub_points_ms) {
    ASSERT_TRUE(editor->player().scrub_to(std::chrono::milliseconds{ms}).ok());
    std::this_thread::sleep_for(std::chrono::milliseconds{5});
  }

  session.step("retarget_to_exporter directly from active scrub (no end_scrub)");
  const std::filesystem::path short_mp4 = tmp.path() / "retarget_scrub_short.mp4";
  ExportConfig short_cfg{};
  short_cfg.output_path = short_mp4.string();
  short_cfg.export_in = std::chrono::milliseconds{0};
  short_cfg.export_out = std::chrono::milliseconds{600};
  ASSERT_TRUE(editor->retarget_to_exporter(short_cfg).ok());
  EXPECT_EQ(editor->current_target(), EditorTarget::exporter);
  ASSERT_TRUE(editor->exporter().start().ok());
  ASSERT_TRUE(editor->exporter().wait().ok());
  EXPECT_EQ(editor->exporter().snapshot().state, ExportState::completed);
  EXPECT_TRUE(file_non_empty(short_mp4));

  session.step("retarget_to_player after short export + play");
  const std::size_t before_resume = surface->presented();
  ASSERT_TRUE(editor->retarget_to_player(surface, audio).ok());
  ASSERT_TRUE(editor->player().play().ok());
  EXPECT_TRUE(surface->wait_for_frames(before_resume + 2U, std::chrono::milliseconds{3000}));

  session.step("start long export and verify running exporter rejects retarget/detach");
  const std::filesystem::path cancel_mp4 = tmp.path() / "retarget_running_cancel.mp4";
  ExportConfig long_cfg{};
  long_cfg.output_path = cancel_mp4.string();
  long_cfg.export_in = std::chrono::milliseconds{0};
  long_cfg.export_out = std::chrono::milliseconds{5000};
  ASSERT_TRUE(editor->retarget_to_exporter(long_cfg).ok());
  ASSERT_TRUE(editor->exporter().start().ok());
  ASSERT_TRUE(editor->exporter().running());

  const Status reject_retarget = editor->retarget_to_player(surface, audio);
  EXPECT_EQ(reject_retarget.error(), ErrorCode::invalid_argument);
  const Status reject_detach = editor->detach_target();
  EXPECT_EQ(reject_detach.error(), ErrorCode::invalid_argument);
  EXPECT_EQ(editor->current_target(), EditorTarget::exporter);

  session.step("cancel + wait running exporter, then retarget_to_player succeeds");
  const Status cancel_st = editor->exporter().cancel();
  EXPECT_TRUE(cancel_st.ok() || cancel_st.error() == ErrorCode::cancelled);
  const Status wait_st = editor->exporter().wait();
  EXPECT_TRUE(wait_st.ok() || wait_st.error() == ErrorCode::cancelled);
  EXPECT_FALSE(editor->exporter().running());

  ASSERT_TRUE(editor->retarget_to_player(surface, audio).ok());
  EXPECT_EQ(editor->current_target(), EditorTarget::player);
  EXPECT_EQ(audio->bad_samples(), 0U);

  session.step("release_resources");
  ASSERT_TRUE(editor->release_resources().ok());
  session.clear_dumpers();
}

TEST(EngineSmokeRetargetClone, CloneConcurrentFanOutPlayerExporterGrabber) {
  StressSession session("EngineSmokeRetargetClone.CloneConcurrentFanOutPlayerExporterGrabber",
                        std::chrono::seconds{30}, 1003);

  const DraftBundle draft = make_short_av_draft(1500);
  ASSERT_TRUE(draft.valid());
  TempDirGuard tmp("clone_fanout");

  auto opener = std::make_shared<StressAssetOpener>();
  auto metrics_sink = std::make_shared<ObservingMetricsSink>();
  auto metrics = std::make_shared<Metrics>(metrics_sink);

  session.step("create master editor with metrics + load draft");
  auto created = make_editor(draft.resource_root, opener, /*prefer_gpu=*/false);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<YACutEditor> master = std::move(created.value());
  master->set_metrics(metrics);
  ASSERT_TRUE(master->load(draft.json).ok());

  const std::uint32_t canvas_w = master->canvas_width();
  const std::uint32_t canvas_h = master->canvas_height();

  session.step("clone 3 independent editors");
  auto c_player_exp = master->clone();
  auto c_exporter_exp = master->clone();
  auto c_grabber_exp = master->clone();
  ASSERT_TRUE(c_player_exp.has_value());
  ASSERT_TRUE(c_exporter_exp.has_value());
  ASSERT_TRUE(c_grabber_exp.has_value());
  std::unique_ptr<YACutEditor> clone_player = std::move(c_player_exp.value());
  std::unique_ptr<YACutEditor> clone_exporter = std::move(c_exporter_exp.value());
  std::unique_ptr<YACutEditor> clone_grabber = std::move(c_grabber_exp.value());

  ObservingSurface::Options surf_opts{};
  surf_opts.width = canvas_w;
  surf_opts.height = canvas_h;
  auto player_surface = std::make_shared<ObservingSurface>(surf_opts);
  auto player_audio = std::make_shared<ThreadedFakeAudioOutput>();
  register_surface_dumper(session, "clone_player_surface", player_surface);
  register_audio_dumper(session, "clone_player_audio", player_audio);

  const std::filesystem::path cancel_mp4 = tmp.path() / "fanout_cancel.mp4";
  const std::filesystem::path final_mp4 = tmp.path() / "fanout_final.mp4";
  const std::filesystem::path grab_png = tmp.path() / "fanout_grab.png";

  WorkerResult player_res{};
  WorkerResult exporter_res{};
  WorkerResult grabber_res{};
  const std::uint64_t grab_seed = session.seed() ^ 0xCAFEBABE12345678ULL;

  session.step("launch 3 concurrent threads for player/exporter/grabber clones");
  std::thread t_player([&]() {
    session.step("t_player: attach_surface + play");
    if (!clone_player->attach_surface(player_surface, player_audio).ok()) {
      player_res.fail("player attach_surface failed");
      return;
    }
    if (!clone_player->player().play().ok()) {
      player_res.fail("player play failed");
      return;
    }
    if (!player_surface->wait_for_frames(2U, std::chrono::milliseconds{3000})) {
      player_res.fail("player timed out waiting for frames");
      return;
    }
    session.step("t_player: seek + pause + scrub");
    if (!clone_player->player().seek(std::chrono::milliseconds{600}).ok()) {
      player_res.fail("player seek failed");
      return;
    }
    if (!clone_player->player().pause().ok()) {
      player_res.fail("player pause failed");
      return;
    }
    if (!clone_player->player().begin_scrub().ok()) {
      player_res.fail("player begin_scrub failed");
      return;
    }
    const std::int64_t scrub_ms[] = {200, 500, 900, 1200, 400};
    for (std::int64_t ms : scrub_ms) {
      if (!clone_player->player().scrub_to(std::chrono::milliseconds{ms}).ok()) {
        player_res.fail("player scrub_to failed");
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds{6});
    }
    if (!clone_player->player().end_scrub(std::chrono::milliseconds{400}).ok()) {
      player_res.fail("player end_scrub failed");
      return;
    }
    session.step("t_player: play + stop + detach");
    if (!clone_player->player().play().ok()) {
      player_res.fail("player second play failed");
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{80});
    if (!clone_player->player().stop().ok()) {
      player_res.fail("player stop failed");
      return;
    }
    if (!clone_player->detach_target().ok()) {
      player_res.fail("player detach_target failed");
      return;
    }
  });

  std::thread t_exporter([&]() {
    session.step("t_exporter: attach + start + mid-flight cancel + wait");
    ExportConfig cancel_cfg{};
    cancel_cfg.output_path = cancel_mp4.string();
    cancel_cfg.export_in = std::chrono::milliseconds{0};
    cancel_cfg.export_out = std::chrono::milliseconds{1500};
    if (!clone_exporter->attach_exporter(cancel_cfg).ok()) {
      exporter_res.fail("exporter attach (cancel run) failed");
      return;
    }
    if (!clone_exporter->exporter().start().ok()) {
      exporter_res.fail("exporter start (cancel run) failed");
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{15});
    const Status cancel_st = clone_exporter->exporter().cancel();
    if (!cancel_st.ok() && cancel_st.error() != ErrorCode::cancelled) {
      exporter_res.fail("exporter cancel returned unexpected error");
      return;
    }
    const Status wait_cancel = clone_exporter->exporter().wait();
    if (!wait_cancel.ok() && wait_cancel.error() != ErrorCode::cancelled) {
      exporter_res.fail("exporter wait after cancel returned unexpected error");
      return;
    }
    if (!clone_exporter->detach_target().ok()) {
      exporter_res.fail("exporter detach_target after cancel failed");
      return;
    }

    session.step("t_exporter: attach + start + full wait");
    ExportConfig final_cfg{};
    final_cfg.output_path = final_mp4.string();
    final_cfg.export_in = std::chrono::milliseconds{0};
    final_cfg.export_out = std::chrono::milliseconds{1200};
    if (!clone_exporter->attach_exporter(final_cfg).ok()) {
      exporter_res.fail("exporter attach (final run) failed");
      return;
    }
    if (!clone_exporter->exporter().start().ok()) {
      exporter_res.fail("exporter start (final run) failed");
      return;
    }
    if (!clone_exporter->exporter().wait().ok()) {
      exporter_res.fail("exporter wait (final run) failed");
      return;
    }
    if (clone_exporter->exporter().snapshot().state != ExportState::completed) {
      exporter_res.fail("exporter final state != completed");
      return;
    }
    if (!clone_exporter->detach_target().ok()) {
      exporter_res.fail("exporter final detach_target failed");
      return;
    }
  });

  std::thread t_grabber([&]() {
    session.step("t_grabber: attach + 15 random grabs + save PNG");
    if (!clone_grabber->attach_grabber().ok()) {
      grabber_res.fail("grabber attach_grabber failed");
      return;
    }
    std::mt19937_64 rng(grab_seed);
    std::uniform_int_distribution<std::int64_t> dist(0, 1480);
    for (int i = 0; i < 15; ++i) {
      const auto ts = std::chrono::milliseconds{dist(rng)};
      auto frame = clone_grabber->grabber().grab(ts);
      if (!frame.has_value()) {
        grabber_res.fail("grabber grab failed at index " + std::to_string(i));
        return;
      }
      if (!is_valid_grabbed_frame(frame.value(), canvas_w, canvas_h)) {
        grabber_res.fail("grabber produced invalid frame at index " + std::to_string(i));
        return;
      }
    }
    GrabSaveOptions save_opts{};
    save_opts.format = ImageEncodeFormat::png;
    if (!clone_grabber->grabber().save(std::chrono::milliseconds{750}, grab_png.string(),
                                       save_opts).ok()) {
      grabber_res.fail("grabber save PNG failed");
      return;
    }
    if (!clone_grabber->detach_target().ok()) {
      grabber_res.fail("grabber detach_target failed");
      return;
    }
  });

  t_player.join();
  t_exporter.join();
  t_grabber.join();

  session.step("verify all 3 fan-out threads + outputs + metrics");
  if (!player_res.ok) {
    session.step("player thread error: " + player_res.error);
  }
  if (!exporter_res.ok) {
    session.step("exporter thread error: " + exporter_res.error);
  }
  if (!grabber_res.ok) {
    session.step("grabber thread error: " + grabber_res.error);
  }
  EXPECT_TRUE(player_res.ok);
  EXPECT_TRUE(exporter_res.ok);
  EXPECT_TRUE(grabber_res.ok);

  EXPECT_TRUE(file_non_empty(final_mp4));
  EXPECT_TRUE(file_non_empty(grab_png));
  EXPECT_TRUE(has_png_signature(grab_png));
  EXPECT_TRUE(metrics_sink->samples() > 0U);
  EXPECT_EQ(player_audio->bad_samples(), 0U);

  session.clear_dumpers();
}

TEST(EngineSmokeRetargetClone, ClonesOutliveOriginalEditorAndExternalOwners) {
  StressSession session("EngineSmokeRetargetClone.ClonesOutliveOriginalEditorAndExternalOwners",
                        std::chrono::seconds{30}, 1004);

  const DraftBundle draft = make_short_av_draft(1200);
  ASSERT_TRUE(draft.valid());
  TempDirGuard tmp("clones_outlive_original");

  std::unique_ptr<YACutEditor> c1;
  std::unique_ptr<YACutEditor> c2;
  std::weak_ptr<StressAssetOpener> weak_opener;
  std::weak_ptr<Metrics> weak_metrics;
  std::weak_ptr<ObservingMetricsSink> weak_sink;
  std::uint32_t canvas_w = 0;
  std::uint32_t canvas_h = 0;

  {
    session.step("create original editor with local opener & metrics, play briefly, then clone");
    auto local_opener = std::make_shared<StressAssetOpener>();
    auto local_sink = std::make_shared<ObservingMetricsSink>();
    auto local_metrics = std::make_shared<Metrics>(local_sink);
    weak_opener = local_opener;
    weak_metrics = local_metrics;
    weak_sink = local_sink;

    auto created = make_editor(draft.resource_root, local_opener, /*prefer_gpu=*/false);
    ASSERT_TRUE(created.has_value());
    std::unique_ptr<YACutEditor> original = std::move(created.value());
    original->set_metrics(local_metrics);
    ASSERT_TRUE(original->load(draft.json).ok());
    canvas_w = original->canvas_width();
    canvas_h = original->canvas_height();

    ObservingSurface::Options orig_opts{};
    orig_opts.width = canvas_w;
    orig_opts.height = canvas_h;
    auto orig_surface = std::make_shared<ObservingSurface>(orig_opts);
    register_surface_dumper(session, "orig_surface", orig_surface);

    ASSERT_TRUE(original->attach_surface(orig_surface).ok());
    ASSERT_TRUE(original->player().play().ok());
    EXPECT_TRUE(orig_surface->wait_for_frames(1U, std::chrono::milliseconds{2500}));

    auto clone1_exp = original->clone();
    auto clone2_exp = original->clone();
    ASSERT_TRUE(clone1_exp.has_value());
    ASSERT_TRUE(clone2_exp.has_value());
    c1 = std::move(clone1_exp.value());
    c2 = std::move(clone2_exp.value());

    session.clear_dumpers();
    session.step("destroying original editor and dropping local opener/metrics shared_ptrs");
  }

  EXPECT_FALSE(weak_opener.expired());
  EXPECT_FALSE(weak_metrics.expired());
  EXPECT_FALSE(weak_sink.expired());
  std::size_t samples_before = 0;
  std::size_t opens_before = 0;
  if (auto locked_sink = weak_sink.lock()) {
    samples_before = locked_sink->samples();
  }
  if (auto locked_opener = weak_opener.lock()) {
    opens_before = locked_opener->open_calls();
  }

  ObservingSurface::Options c1_opts{};
  c1_opts.width = canvas_w;
  c1_opts.height = canvas_h;
  auto c1_surface = std::make_shared<ObservingSurface>(c1_opts);
  auto c1_audio = std::make_shared<ThreadedFakeAudioOutput>();
  register_surface_dumper(session, "c1_surface", c1_surface);
  register_audio_dumper(session, "c1_audio", c1_audio);

  const std::filesystem::path out_mp4 = tmp.path() / "outlive_clone.mp4";
  WorkerResult res1{};
  WorkerResult res2{};

  session.step("drive c1 (load+play+seek+retarget grab) and c2 (export) concurrently");
  std::thread t1([&]() {
    // Re-loading with an L3 media change exercises the shared AssetOpener after original editor &
    // local shared_ptr died (an identical draft intentionally short-circuits at level `none`).
    yacut::draft::DraftDocument l3_doc = c1->document();
    auto next_media = std::make_shared<yacut::draft::DraftMediaSpec>(*l3_doc.media);
    if (!next_media->assets.empty()) {
      const std::string sample_path = next_media->assets.begin()->second.path;
      next_media->assets.emplace("__clone_l3_probe__",
                                 yacut::draft::DraftAsset{"__clone_l3_probe__", sample_path, std::nullopt});
    }
    l3_doc.media = next_media;
    if (!c1->load(l3_doc).ok()) {
      res1.fail("c1 load failed");
      return;
    }
    if (!c1->attach_surface(c1_surface, c1_audio).ok()) {
      res1.fail("c1 attach_surface failed");
      return;
    }
    if (!c1->player().play().ok()) {
      res1.fail("c1 play failed");
      return;
    }
    if (!c1_surface->wait_for_frames(2U, std::chrono::milliseconds{3000})) {
      res1.fail("c1 timed out waiting for frames");
      return;
    }
    if (!c1->player().seek(std::chrono::milliseconds{500}).ok()) {
      res1.fail("c1 seek failed");
      return;
    }
    if (!c1->retarget_to_grabber().ok()) {
      res1.fail("c1 retarget_to_grabber failed");
      return;
    }
    auto grabbed = c1->grabber().grab(std::chrono::milliseconds{500});
    if (!grabbed.has_value() || !is_valid_grabbed_frame(grabbed.value(), canvas_w, canvas_h)) {
      res1.fail("c1 grab failed or invalid frame");
      return;
    }
    if (!c1->detach_target().ok()) {
      res1.fail("c1 detach_target failed");
      return;
    }
  });

  std::thread t2([&]() {
    ExportConfig exp_cfg{};
    exp_cfg.output_path = out_mp4.string();
    exp_cfg.export_in = std::chrono::milliseconds{0};
    exp_cfg.export_out = std::chrono::milliseconds{700};
    if (!c2->attach_exporter(exp_cfg).ok()) {
      res2.fail("c2 attach_exporter failed");
      return;
    }
    if (!c2->exporter().start().ok()) {
      res2.fail("c2 start failed");
      return;
    }
    if (!c2->exporter().wait().ok()) {
      res2.fail("c2 wait failed");
      return;
    }
    if (c2->exporter().snapshot().state != ExportState::completed) {
      res2.fail("c2 export not completed");
      return;
    }
    if (!c2->detach_target().ok()) {
      res2.fail("c2 detach_target failed");
      return;
    }
  });

  t1.join();
  t2.join();

  if (!res1.ok) {
    session.step("c1 error: " + res1.error);
  }
  if (!res2.ok) {
    session.step("c2 error: " + res2.error);
  }
  EXPECT_TRUE(res1.ok);
  EXPECT_TRUE(res2.ok);
  EXPECT_EQ(c1_audio->bad_samples(), 0U);

  EXPECT_TRUE(file_non_empty(out_mp4));

  if (auto locked_sink = weak_sink.lock()) {
    EXPECT_TRUE(locked_sink->samples() > samples_before);
  } else {
    EXPECT_TRUE(false);
  }
  if (auto locked_opener = weak_opener.lock()) {
    EXPECT_TRUE(locked_opener->open_calls() > opens_before);
  } else {
    EXPECT_TRUE(false);
  }

  session.clear_dumpers();
  session.step("destroy clones and verify zero leaked ownership of opener/metrics");
  c1.reset();
  c2.reset();
  EXPECT_TRUE(weak_opener.expired());
  EXPECT_TRUE(weak_metrics.expired());
  EXPECT_TRUE(weak_sink.expired());
}

TEST(EngineSmokeRetargetClone, VulkanOffscreenGpuRetargetCloneAndEscapedFrameRef) {
  StressSession session(
      "EngineSmokeRetargetClone.VulkanOffscreenGpuRetargetCloneAndEscapedFrameRef",
      std::chrono::seconds{30}, 1005);

  const DraftBundle draft = make_short_av_draft(1200);
  ASSERT_TRUE(draft.valid());
  TempDirGuard tmp("gpu_escaped_frame");

  // Declared outside editor scope so it strictly outlives editor, renderer, and surfaces.
  FrameRef escaped;
  bool gpu_active = false;

  {
    auto opener = std::make_shared<StressAssetOpener>();
    session.step("create editor with prefer_gpu=true and load draft");
    auto created = make_editor(draft.resource_root, opener, /*prefer_gpu=*/true);
    ASSERT_TRUE(created.has_value());
    std::unique_ptr<YACutEditor> editor = std::move(created.value());
    ASSERT_TRUE(editor->load(draft.json).ok());

    const std::uint32_t canvas_w = editor->canvas_width();
    const std::uint32_t canvas_h = editor->canvas_height();

    ObservingSurface::Options pass_opts{};
    pass_opts.width = canvas_w;
    pass_opts.height = canvas_h;
    pass_opts.support_passthrough = true;
    pass_opts.retain_last_frame = true;
    auto surface_pass = std::make_shared<ObservingSurface>(pass_opts);

    ObservingSurface::Options readback_opts{};
    readback_opts.width = canvas_w;
    readback_opts.height = canvas_h;
    readback_opts.support_passthrough = false;
    readback_opts.retain_last_frame = false;
    auto surface_readback = std::make_shared<ObservingSurface>(readback_opts);

    register_surface_dumper(session, "surface_pass", surface_pass);
    register_surface_dumper(session, "surface_readback", surface_readback);

    session.step("attach passthrough surface + play");
    ASSERT_TRUE(editor->attach_surface(surface_pass).ok());
    gpu_active = editor->using_gpu_renderer();
    session.step(std::string("renderer ready using_gpu_renderer=") +
                 (gpu_active ? "true" : "false"));

    ASSERT_TRUE(editor->player().play().ok());
    ASSERT_TRUE(surface_pass->wait_for_frames(3U, std::chrono::milliseconds{3000}));
    ASSERT_TRUE(editor->player().pause().ok());

    escaped = surface_pass->take_retained_frame();
    ASSERT_TRUE(escaped.valid());
    EXPECT_TRUE(escaped.as<GpuTexture>() != nullptr);
    if (gpu_active) {
      EXPECT_TRUE(surface_pass->gpu_frames() > 0U);
    }

    session.step("clone GPU-preferred editor and grab frame");
    auto cloned_exp = editor->clone();
    ASSERT_TRUE(cloned_exp.has_value());
    std::unique_ptr<YACutEditor> cloned = std::move(cloned_exp.value());
    ASSERT_TRUE(cloned->attach_grabber().ok());
    auto clone_frame = cloned->grabber().grab(std::chrono::milliseconds{300});
    ASSERT_TRUE(clone_frame.has_value());
    EXPECT_TRUE(is_valid_grabbed_frame(clone_frame.value(), canvas_w, canvas_h));
    ASSERT_TRUE(cloned->release_resources().ok());
    cloned.reset();

    session.step("retarget to non-passthrough surface (exercises ReadbackPresenterAdapter)");
    ASSERT_TRUE(editor->retarget_to_player(surface_readback).ok());
    ASSERT_TRUE(editor->player().seek(std::chrono::milliseconds{0}).ok());
    ASSERT_TRUE(editor->player().play().ok());
    ASSERT_TRUE(surface_readback->wait_for_frames(3U, std::chrono::milliseconds{3000}));
    EXPECT_TRUE(surface_readback->cpu_frames() > 0U);

    session.step("retarget to Grabber and grab frame");
    ASSERT_TRUE(editor->retarget_to_grabber().ok());
    auto grabbed = editor->grabber().grab(std::chrono::milliseconds{600});
    ASSERT_TRUE(grabbed.has_value());
    EXPECT_TRUE(is_valid_grabbed_frame(grabbed.value(), canvas_w, canvas_h));

    session.step("retarget to Exporter and export 600ms MP4");
    const std::filesystem::path mp4_path = tmp.path() / "gpu_retarget_export.mp4";
    ExportConfig exp_cfg{};
    exp_cfg.output_path = mp4_path.string();
    exp_cfg.export_in = std::chrono::milliseconds{0};
    exp_cfg.export_out = std::chrono::milliseconds{600};
    ASSERT_TRUE(editor->retarget_to_exporter(exp_cfg).ok());
    ASSERT_TRUE(editor->exporter().start().ok());
    ASSERT_TRUE(editor->exporter().wait().ok());
    EXPECT_EQ(editor->exporter().snapshot().state, ExportState::completed);
    EXPECT_TRUE(file_non_empty(mp4_path));

    session.clear_dumpers();
    session.step("destroy editor, renderer, and all surfaces before releasing escaped FrameRef");
    editor.reset();
    surface_pass.reset();
    surface_readback.reset();
    opener.reset();
  }

  session.step(std::string("post-teardown escaped FrameRef check (gpu_active=") +
               (gpu_active ? "true)" : "false)"));
  EXPECT_TRUE(escaped.valid());
  EXPECT_TRUE(escaped.as<GpuTexture>() != nullptr);

  session.step("drop escaped FrameRef");
  escaped = FrameRef{};
  EXPECT_FALSE(escaped.valid());
}

TEST(EngineSmokeRetargetClone, BlockingAndFailingSurfaceRetargetAndErrorPaths) {
  StressSession session("EngineSmokeRetargetClone.BlockingAndFailingSurfaceRetargetAndErrorPaths",
                        std::chrono::seconds{30}, 1006);

  const DraftBundle draft = make_short_av_draft(1200);
  ASSERT_TRUE(draft.valid());
  TempDirGuard tmp("error_paths");

  auto opener = std::make_shared<StressAssetOpener>();
  session.step("create editor and validate pre-load & null-surface error paths");
  auto created = make_editor(draft.resource_root, opener, /*prefer_gpu=*/false);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<YACutEditor> editor = std::move(created.value());

  auto surface_fail = std::make_shared<ObservingSurface>();
  register_surface_dumper(session, "surface_fail", surface_fail);

  // attach_surface(nullptr) -> invalid_argument
  EXPECT_EQ(editor->attach_surface(nullptr).error(), ErrorCode::invalid_argument);
  // attach_surface before load() -> not_ready
  EXPECT_EQ(editor->attach_surface(surface_fail).error(), ErrorCode::not_ready);
  EXPECT_EQ(editor->attach_grabber().error(), ErrorCode::not_ready);

  session.step("load draft + attach_surface + verify double-attach errors");
  ASSERT_TRUE(editor->load(draft.json).ok());
  ASSERT_TRUE(editor->attach_surface(surface_fail).ok());
  EXPECT_EQ(editor->current_target(), EditorTarget::player);

  ExportConfig dup_cfg{};
  dup_cfg.output_path = (tmp.path() / "should_not_exist.mp4").string();
  EXPECT_EQ(editor->attach_exporter(dup_cfg).error(), ErrorCode::invalid_argument);
  EXPECT_EQ(editor->attach_grabber().error(), ErrorCode::invalid_argument);
  EXPECT_EQ(editor->attach_surface(surface_fail).error(), ErrorCode::invalid_argument);

  session.step("enable fail_present during active playback + verify detach_target succeeds");
  surface_fail->set_fail_present(true);
  ASSERT_TRUE(editor->player().play().ok());
  std::this_thread::sleep_for(std::chrono::milliseconds{150});
  ASSERT_TRUE(editor->detach_target().ok());
  EXPECT_EQ(editor->current_target(), EditorTarget::none);
  EXPECT_TRUE(surface_fail->detach_calls() >= 1U);

  session.step("re-attach failing surface + play + retarget_to_grabber without stopping");
  ASSERT_TRUE(editor->attach_surface(surface_fail).ok());
  ASSERT_TRUE(editor->player().play().ok());
  std::this_thread::sleep_for(std::chrono::milliseconds{120});
  ASSERT_TRUE(editor->retarget_to_grabber().ok());
  EXPECT_EQ(editor->current_target(), EditorTarget::grabber);
  auto grabbed = editor->grabber().grab(std::chrono::milliseconds{300});
  ASSERT_TRUE(grabbed.has_value());
  EXPECT_TRUE(
      is_valid_grabbed_frame(grabbed.value(), editor->canvas_width(), editor->canvas_height()));
  ASSERT_TRUE(editor->detach_target().ok());

  session.step("slow surfaces (present_delay=15ms): rapid retarget_to_player + release_resources");
  ObservingSurface::Options slow_opts{};
  slow_opts.width = editor->canvas_width();
  slow_opts.height = editor->canvas_height();
  slow_opts.support_passthrough = true;
  slow_opts.present_delay = std::chrono::milliseconds{15};
  auto slow_s1 = std::make_shared<ObservingSurface>(slow_opts);
  auto slow_s2 = std::make_shared<ObservingSurface>(slow_opts);
  register_surface_dumper(session, "slow_s1", slow_s1);
  register_surface_dumper(session, "slow_s2", slow_s2);

  ASSERT_TRUE(editor->attach_surface(slow_s1).ok());
  ASSERT_TRUE(editor->player().play().ok());
  EXPECT_TRUE(slow_s1->wait_for_frames(1U, std::chrono::milliseconds{2500}));

  for (int hop = 0; hop < 3; ++hop) {
    const auto& next_surface = (hop % 2 == 0) ? slow_s2 : slow_s1;
    session.step("slow surface retarget hop=" + std::to_string(hop));
    ASSERT_TRUE(editor->retarget_to_player(next_surface).ok());
    ASSERT_TRUE(editor->player().play().ok());
    std::this_thread::sleep_for(std::chrono::milliseconds{25});
  }

  session.step("release_resources while slow surface is actively playing");
  ASSERT_TRUE(editor->release_resources().ok());
  EXPECT_EQ(editor->current_target(), EditorTarget::none);
  EXPECT_TRUE(slow_s1->attach_calls() >= 2U);
  EXPECT_TRUE(slow_s2->attach_calls() >= 2U);
  EXPECT_EQ(slow_s1->detach_calls(), slow_s1->attach_calls());
  EXPECT_EQ(slow_s2->detach_calls(), slow_s2->attach_calls());

  session.clear_dumpers();
}

TEST(EngineSmokeRetargetClone, ShortLivedCreatePlayDestroyStorm) {
  StressSession session("EngineSmokeRetargetClone.ShortLivedCreatePlayDestroyStorm",
                        std::chrono::seconds{30}, 1007);

  const DraftBundle draft = make_short_av_draft(1200);
  ASSERT_TRUE(draft.valid());
  TempDirGuard tmp("create_play_destroy_storm");

  auto opener = std::make_shared<StressAssetOpener>();

  for (int iter = 0; iter < 15; ++iter) {
    const int sleep_ms = (iter * 3) % 21;  // 0..20ms varying per iteration
    const std::string tag = "iter=" + std::to_string(iter) + " sleep_ms=" + std::to_string(sleep_ms);

    // 1) create -> load -> attach_surface(+audio) -> play -> sleep(0..20ms) -> immediate destroy
    {
      auto surface = std::make_shared<ObservingSurface>();
      auto audio = std::make_shared<ThreadedFakeAudioOutput>();
      register_surface_dumper(session, "storm_surf_" + std::to_string(iter), surface);
      register_audio_dumper(session, "storm_audio_" + std::to_string(iter), audio);

      session.step(tag + " play-immediate-destroy");
      {
        auto created = make_editor(draft.resource_root, opener, /*prefer_gpu=*/false);
        ASSERT_TRUE(created.has_value());
        std::unique_ptr<YACutEditor> editor = std::move(created.value());
        ASSERT_TRUE(editor->load(draft.json).ok());
        ASSERT_TRUE(editor->attach_surface(surface, audio).ok());
        ASSERT_TRUE(editor->player().play().ok());
        if (sleep_ms > 0) {
          std::this_thread::sleep_for(std::chrono::milliseconds{sleep_ms});
        }
        // Deliberately no stop() or detach_target(): test destructor teardown under active playback.
      }
      EXPECT_EQ(audio->bad_samples(), 0U);
      EXPECT_EQ(surface->detach_calls(), surface->attach_calls());
      session.clear_dumpers();
    }

    // 2) Alternating teardown patterns: grabber destroy vs exporter start->cancel->wait->destroy
    if (iter % 2 == 0) {
      session.step(tag + " grabber-immediate-destroy");
      auto created = make_editor(draft.resource_root, opener, /*prefer_gpu=*/false);
      ASSERT_TRUE(created.has_value());
      std::unique_ptr<YACutEditor> editor = std::move(created.value());
      ASSERT_TRUE(editor->load(draft.json).ok());
      ASSERT_TRUE(editor->attach_grabber().ok());
      const auto ts = std::chrono::milliseconds{(iter * 70) % 1100};
      auto frame = editor->grabber().grab(ts);
      ASSERT_TRUE(frame.has_value());
      EXPECT_TRUE(
          is_valid_grabbed_frame(frame.value(), editor->canvas_width(), editor->canvas_height()));
      // Deliberately no detach_target().
    } else {
      session.step(tag + " exporter-start-cancel-wait-destroy");
      auto created = make_editor(draft.resource_root, opener, /*prefer_gpu=*/false);
      ASSERT_TRUE(created.has_value());
      std::unique_ptr<YACutEditor> editor = std::move(created.value());
      ASSERT_TRUE(editor->load(draft.json).ok());
      ExportConfig exp_cfg{};
      exp_cfg.output_path = (tmp.path() / ("storm_exp_" + std::to_string(iter) + ".mp4")).string();
      exp_cfg.export_in = std::chrono::milliseconds{0};
      exp_cfg.export_out = std::chrono::milliseconds{1000};
      ASSERT_TRUE(editor->attach_exporter(exp_cfg).ok());
      ASSERT_TRUE(editor->exporter().start().ok());
      if (sleep_ms > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds{sleep_ms / 2});
      }
      const Status cancel_st = editor->exporter().cancel();
      EXPECT_TRUE(cancel_st.ok() || cancel_st.error() == ErrorCode::cancelled);
      const Status wait_st = editor->exporter().wait();
      EXPECT_TRUE(wait_st.ok() || wait_st.error() == ErrorCode::cancelled);
      // Deliberately no detach_target().
    }
  }

  session.step("storm complete");
}
