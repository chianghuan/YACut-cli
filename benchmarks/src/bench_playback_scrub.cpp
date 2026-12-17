// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// 端到端播放（TTFF / Seek / 多轨实时播放）与 Scrub（关键帧快拖 / 精确帧慢拖 / 高频突发合并）基准。
// 使用无头 GPU 直通 Surface（零窗口 / 零物理声卡依赖），精确记录 GPU 完成后的上屏时刻、
// 实际呈现帧数、掉帧数与卡顿/严重卡顿统计。

#include "bench_harness.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "yacut/hal/surface.hpp"

namespace yacut::bench {
namespace {

struct PresentEvent {
  Clock::time_point wall_ts;
  std::chrono::nanoseconds timeline_ts{0};
};

class HeadlessBenchSurface final : public hal::VideoSurface {
 public:
  HeadlessBenchSurface(std::uint32_t w, std::uint32_t h) : width_(w), height_(h) {}

  hal::SurfaceInfo info() const override { return {width_, height_}; }

  bool attach_renderer(std::shared_ptr<hal::IRenderer> renderer) override {
    std::lock_guard<std::mutex> lock(mutex_);
    renderer_ = std::move(renderer);
    return true;
  }

  void detach_renderer() noexcept override {
    std::shared_ptr<hal::IRenderer> old;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      old = std::move(renderer_);
    }
    old.reset();
  }

  core::Status present(const core::VideoToken& token, const core::FrameRef& frame) override {
    std::shared_ptr<hal::IRenderer> r;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      r = renderer_;
    }
    // 等待 GPU 渲染同步点完成，确保上屏时刻反映真实渲染耗时而非仅命令提交耗时。
    if (r != nullptr && !frame.sync().ready()) {
      static_cast<void>(r->context().wait_cpu(frame.sync()));
    }
    const auto now = Clock::now();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ++total_count_;
      events_.push_back(PresentEvent{now, token.timeline_ts});
    }
    cv_.notify_all();
    return {};
  }

  std::uint64_t count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return total_count_;
  }

  void clear_events() {
    std::lock_guard<std::mutex> lock(mutex_);
    events_.clear();
  }

  std::vector<PresentEvent> snapshot_events() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return events_;
  }

  bool wait_for_count(std::uint64_t target, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, timeout, [&]() { return total_count_ >= target; });
  }

 private:
  std::uint32_t width_ = 1280;
  std::uint32_t height_ = 720;
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::shared_ptr<hal::IRenderer> renderer_;
  std::uint64_t total_count_ = 0;
  std::vector<PresentEvent> events_;
};

PlaybackStats compute_playback_stats(const std::vector<PresentEvent>& events, double duration_s,
                                     double target_fps) {
  PlaybackStats st;
  st.valid = true;
  st.presented_frames = static_cast<std::uint64_t>(events.size());
  st.expected_frames = static_cast<std::uint64_t>(std::llround(duration_s * target_fps));
  st.dropped_frames =
      (st.expected_frames > st.presented_frames) ? (st.expected_frames - st.presented_frames) : 0U;
  st.presented_fps = (duration_s > 0.0) ? (static_cast<double>(st.presented_frames) / duration_s)
                                        : 0.0;

  const double frame_ms = 1000.0 / std::max(target_fps, 1.0);
  const double jank_thresh_ms = frame_ms * 1.5;
  const double severe_thresh_ms = frame_ms * 3.0;
  for (std::size_t i = 1; i < events.size(); ++i) {
    const double gap_ms =
        std::chrono::duration<double, std::milli>(events[i].wall_ts - events[i - 1].wall_ts)
            .count();
    if (gap_ms > st.max_frame_gap_ms) {
      st.max_frame_gap_ms = gap_ms;
    }
    if (gap_ms > severe_thresh_ms) {
      ++st.severe_jank_count;
      ++st.jank_count;
    } else if (gap_ms > jank_thresh_ms) {
      ++st.jank_count;
    }
  }
  return st;
}

std::unique_ptr<editor::YACutEditor> create_loaded_editor(const std::filesystem::path& draft_path,
                                                          bool cpu_only) {
  const std::string draft_json = read_text_file(draft_path);
  auto opener = std::make_shared<FileAssetOpener>();
  editor::EditorConfig cfg;
  cfg.resource_root = draft_path.parent_path().string();
  cfg.asset_opener = opener;
  cfg.prefer_gpu = !cpu_only;
  auto ed = editor::YACutEditor::create(cfg);
  if (!ed) {
    return nullptr;
  }
  register_desktop_backends(*ed.value(), cpu_only);
  if (!ed.value()->load(draft_json).ok()) {
    return nullptr;
  }
  return std::move(ed.value());
}

}  // namespace

void run_playback_scrub_benchmarks(BenchContext& ctx) {
  const bool cpu_only = ctx.options().cpu_only;
  const std::string suffix = cpu_only ? "_cpu" : "_gpu";
  const auto single_draft = data_path("drafts/10-preview-video-embedded-audio-720p.json");
  const auto overlay_draft = data_path("drafts/12-preview-image-overlay-720p.json");

  // P1. 冷启动开播首帧延迟（TTFF: attach_surface + play -> 首帧 present）
  ctx.run(
      "e2e_play_ttff_720p" + suffix, "playback", 1, 5,
      [&]() {
        auto ed = create_loaded_editor(single_draft, cpu_only);
        auto surface = std::make_shared<HeadlessBenchSurface>(1280, 720);
        editor::PlayerConfig pcfg;
        pcfg.allow_silent_audio_fallback = true;
        if (!ed || !ed->attach_surface(surface, nullptr, pcfg).ok()) {
          std::cerr << "e2e_play_ttff attach_surface failed\n";
          std::exit(1);
        }
        const std::uint64_t before = surface->count();
        if (!ed->player().play().ok() ||
            !surface->wait_for_count(before + 1U, std::chrono::milliseconds(3000))) {
          std::cerr << "e2e_play_ttff first frame timeout\n";
          std::exit(1);
        }
        static_cast<void>(ed->player().stop());
        static_cast<void>(ed->detach_surface());
      },
      1.0, "starts/s");

  // P2. 播放态跨 GOP 随机 Seek 响应延迟（每次 seek 等待新帧上屏）
  if (ctx.matches("e2e_play_seek_720p" + suffix) && !ctx.options().list_only) {
    auto ed = create_loaded_editor(single_draft, cpu_only);
    auto surface = std::make_shared<HeadlessBenchSurface>(1280, 720);
    editor::PlayerConfig pcfg;
    pcfg.allow_silent_audio_fallback = true;
    if (ed && ed->attach_surface(surface, nullptr, pcfg).ok()) {
      static_cast<void>(ed->player().prepare({std::chrono::milliseconds(0), true}));
      const std::chrono::milliseconds targets[] = {
          std::chrono::milliseconds(2400), std::chrono::milliseconds(600),
          std::chrono::milliseconds(4100), std::chrono::milliseconds(1300),
          std::chrono::milliseconds(5000), std::chrono::milliseconds(300),
      };
      std::size_t idx = 0;
      ctx.run(
          "e2e_play_seek_720p" + suffix, "playback", 2, 12,
          [&]() {
            const auto pos = targets[idx++ % (sizeof(targets) / sizeof(targets[0]))];
            const std::uint64_t before = surface->count();
            if (!ed->player().seek(pos).ok() ||
                !surface->wait_for_count(before + 1U, std::chrono::milliseconds(3000))) {
              std::cerr << "e2e_play_seek failed\n";
              std::exit(1);
            }
          },
          1.0, "seeks/s");
      static_cast<void>(ed->detach_surface());
    }
  } else if (ctx.options().list_only) {
    ctx.run("e2e_play_seek_720p" + suffix, "playback", 0, 1, []() {});
  }

  // P3. 多轨叠加 2 秒实时播放（记录上屏帧数 / 掉帧 / 卡顿 / 严重卡顿 / 最大帧间隔）
  if (ctx.matches("e2e_play_multilayer_720p_2s" + suffix) && !ctx.options().list_only) {
    auto ed = create_loaded_editor(overlay_draft, cpu_only);
    auto surface = std::make_shared<HeadlessBenchSurface>(1280, 720);
    editor::PlayerConfig pcfg;
    pcfg.allow_silent_audio_fallback = true;
    if (ed && ed->attach_surface(surface, nullptr, pcfg).ok()) {
      // 先定位到 1500ms（3 条轨道全部激活区域）并预热，再连续播放 2 秒。
      static_cast<void>(ed->player().seek(std::chrono::milliseconds(1500)));
      static_cast<void>(surface->wait_for_count(1U, std::chrono::milliseconds(2000)));

      PlaybackStats last_stats;
      ctx.run(
          "e2e_play_multilayer_720p_2s" + suffix, "playback", 1, 2,
          [&]() {
            static_cast<void>(ed->player().pause());
            const std::uint64_t ready_c = surface->count();
            static_cast<void>(ed->player().seek(std::chrono::milliseconds(1500)));
            static_cast<void>(surface->wait_for_count(ready_c + 1U, std::chrono::milliseconds(2000)));
            surface->clear_events();

            const auto t_start = Clock::now();
            if (!ed->player().play().ok()) {
              std::cerr << "e2e_play_multilayer play failed\n";
              std::exit(1);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2000));
            static_cast<void>(ed->player().pause());
            const double elapsed_s =
                std::chrono::duration<double>(Clock::now() - t_start).count();
            const auto evs = surface->snapshot_events();
            last_stats = compute_playback_stats(evs, elapsed_s, 30.0);
          },
          60.0, "fps", &last_stats);
      static_cast<void>(ed->detach_surface());
    }
  } else if (ctx.options().list_only) {
    ctx.run("e2e_play_multilayer_720p_2s" + suffix, "playback", 0, 1, []() {});
  }

  // S1. Scrub 关键帧快拖（正/反向跨 GOP 连续 12 步）
  if (ctx.matches("e2e_scrub_keyframe_sweep_720p" + suffix) && !ctx.options().list_only) {
    auto ed = create_loaded_editor(single_draft, cpu_only);
    auto surface = std::make_shared<HeadlessBenchSurface>(1280, 720);
    editor::PlayerConfig pcfg;
    pcfg.allow_silent_audio_fallback = true;
    if (ed && ed->attach_surface(surface, nullptr, pcfg).ok()) {
      static_cast<void>(ed->player().prepare({std::chrono::milliseconds(0), true}));
      const std::chrono::milliseconds sweep[] = {
          std::chrono::milliseconds(500),  std::chrono::milliseconds(1500),
          std::chrono::milliseconds(2500), std::chrono::milliseconds(3500),
          std::chrono::milliseconds(4500), std::chrono::milliseconds(5500),
          std::chrono::milliseconds(4800), std::chrono::milliseconds(3800),
          std::chrono::milliseconds(2800), std::chrono::milliseconds(1800),
          std::chrono::milliseconds(800),  std::chrono::milliseconds(200),
      };
      constexpr std::size_t kSteps = sizeof(sweep) / sizeof(sweep[0]);
      PlaybackStats scrub_stats;
      ctx.run(
          "e2e_scrub_keyframe_sweep_720p" + suffix, "scrub", 1, 4,
          [&]() {
            surface->clear_events();
            const auto t0 = Clock::now();
            if (!ed->player().begin_scrub().ok()) {
              std::cerr << "scrub begin failed\n";
              std::exit(1);
            }
            for (const auto pos : sweep) {
              const std::uint64_t before = surface->count();
              if (!ed->player().scrub_to(pos, {editor::ScrubAccuracy::keyframe}).ok()) {
                std::cerr << "scrub_to keyframe failed\n";
                std::exit(1);
              }
              static_cast<void>(surface->wait_for_count(before + 1U, std::chrono::milliseconds(1500)));
            }
            static_cast<void>(ed->player().end_scrub());
            const double elapsed_s = std::chrono::duration<double>(Clock::now() - t0).count();
            const auto evs = surface->snapshot_events();
            scrub_stats.valid = true;
            scrub_stats.presented_frames = static_cast<std::uint64_t>(evs.size());
            scrub_stats.expected_frames = static_cast<std::uint64_t>(kSteps);
            scrub_stats.dropped_frames =
                (scrub_stats.expected_frames > scrub_stats.presented_frames)
                    ? (scrub_stats.expected_frames - scrub_stats.presented_frames)
                    : 0U;
            scrub_stats.presented_fps =
                (elapsed_s > 0.0) ? (static_cast<double>(evs.size()) / elapsed_s) : 0.0;
            scrub_stats.max_frame_gap_ms = 0.0;
            for (std::size_t i = 1; i < evs.size(); ++i) {
              const double gap =
                  std::chrono::duration<double, std::milli>(evs[i].wall_ts - evs[i - 1].wall_ts)
                      .count();
              if (gap > scrub_stats.max_frame_gap_ms) {
                scrub_stats.max_frame_gap_ms = gap;
              }
            }
          },
          static_cast<double>(kSteps), "steps/s", &scrub_stats);
      static_cast<void>(ed->detach_surface());
    }
  } else if (ctx.options().list_only) {
    ctx.run("e2e_scrub_keyframe_sweep_720p" + suffix, "scrub", 0, 1, []() {});
  }

  // S2. Scrub 精确帧定位 + 松手收敛（8 个跨 GOP 非关键帧落点）
  if (ctx.matches("e2e_scrub_exact_seek_720p" + suffix) && !ctx.options().list_only) {
    auto ed = create_loaded_editor(single_draft, cpu_only);
    auto surface = std::make_shared<HeadlessBenchSurface>(1280, 720);
    editor::PlayerConfig pcfg;
    pcfg.allow_silent_audio_fallback = true;
    if (ed && ed->attach_surface(surface, nullptr, pcfg).ok()) {
      static_cast<void>(ed->player().prepare({std::chrono::milliseconds(0), true}));
      const std::chrono::milliseconds exact_pts[] = {
          std::chrono::milliseconds(733),  std::chrono::milliseconds(1866),
          std::chrono::milliseconds(3133), std::chrono::milliseconds(4466),
          std::chrono::milliseconds(2633), std::chrono::milliseconds(1233),
          std::chrono::milliseconds(5166), std::chrono::milliseconds(366),
      };
      constexpr std::size_t kSteps = sizeof(exact_pts) / sizeof(exact_pts[0]);
      ctx.run(
          "e2e_scrub_exact_seek_720p" + suffix, "scrub", 1, 3,
          [&]() {
            if (!ed->player().begin_scrub().ok()) {
              std::cerr << "scrub exact begin failed\n";
              std::exit(1);
            }
            for (const auto pos : exact_pts) {
              const std::uint64_t before = surface->count();
              if (!ed->player().scrub_to(pos, {editor::ScrubAccuracy::exact}).ok()) {
                std::cerr << "scrub_to exact failed\n";
                std::exit(1);
              }
              static_cast<void>(surface->wait_for_count(before + 1U, std::chrono::milliseconds(2000)));
            }
            static_cast<void>(ed->player().end_scrub());
          },
          static_cast<double>(kSteps), "steps/s");
      static_cast<void>(ed->detach_surface());
    }
  } else if (ctx.options().list_only) {
    ctx.run("e2e_scrub_exact_seek_720p" + suffix, "scrub", 0, 1, []() {});
  }

  // S3. Scrub 高频突发合并（模拟 120Hz 拖动 60 次 scrub_to + end_scrub 收敛）
  if (ctx.matches("e2e_scrub_coalesce_burst_720p" + suffix) && !ctx.options().list_only) {
    auto ed = create_loaded_editor(single_draft, cpu_only);
    auto surface = std::make_shared<HeadlessBenchSurface>(1280, 720);
    editor::PlayerConfig pcfg;
    pcfg.allow_silent_audio_fallback = true;
    if (ed && ed->attach_surface(surface, nullptr, pcfg).ok()) {
      static_cast<void>(ed->player().prepare({std::chrono::milliseconds(0), true}));
      PlaybackStats burst_stats;
      ctx.run(
          "e2e_scrub_coalesce_burst_720p" + suffix, "scrub", 1, 5,
          [&]() {
            surface->clear_events();
            const auto t0 = Clock::now();
            static_cast<void>(ed->player().begin_scrub());
            for (int i = 0; i < 60; ++i) {
              const auto pos = std::chrono::milliseconds(200 + i * 80);
              static_cast<void>(
                  ed->player().scrub_to(pos, {editor::ScrubAccuracy::auto_velocity}));
              std::this_thread::sleep_for(std::chrono::milliseconds(4));
            }
            static_cast<void>(ed->player().end_scrub(std::chrono::milliseconds(5000)));
            const double elapsed_s = std::chrono::duration<double>(Clock::now() - t0).count();
            const auto evs = surface->snapshot_events();
            burst_stats.valid = true;
            burst_stats.presented_frames = static_cast<std::uint64_t>(evs.size());
            burst_stats.expected_frames = 60U;  // 高频输入事件数（合法合并，presented < 60 属正常）
            burst_stats.dropped_frames = 0U;
            burst_stats.presented_fps =
                (elapsed_s > 0.0) ? (static_cast<double>(evs.size()) / elapsed_s) : 0.0;
            burst_stats.max_frame_gap_ms = 0.0;
            for (std::size_t i = 1; i < evs.size(); ++i) {
              const double gap =
                  std::chrono::duration<double, std::milli>(evs[i].wall_ts - evs[i - 1].wall_ts)
                      .count();
              if (gap > burst_stats.max_frame_gap_ms) {
                burst_stats.max_frame_gap_ms = gap;
              }
            }
          },
          60.0, "events/s", &burst_stats);
      static_cast<void>(ed->detach_surface());
    }
  } else if (ctx.options().list_only) {
    ctx.run("e2e_scrub_coalesce_burst_720p" + suffix, "scrub", 0, 1, []() {});
  }
}

}  // namespace yacut::bench
