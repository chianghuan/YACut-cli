// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/render_graph_evaluator.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "yacut/editor/clip_decode_session.hpp"
#include "yacut/editor/ops/ops.hpp"

namespace yacut::editor {
namespace {

bool trace_prewarm_enabled() noexcept {
  static const bool enabled = [] {
    const char* env = std::getenv("YACUT_TRACE_PREWARM");
    return env != nullptr && env[0] != '\0' && env[0] != '0';
  }();
  return enabled;
}

// 按 variant 实际类型分发到对应算子实现；新增 op 时遗漏重载会在此编译失败。
struct OpDispatcher {
  OpContext& ctx;
  std::span<const core::EvaluatedInput> inputs;
  const core::VideoToken& token;

  core::Task<core::NodeOutputs> operator()(const core::ClipDecodeOp& op) const {
    return eval_clip_decode(ctx, op, inputs, token);
  }
  core::Task<core::NodeOutputs> operator()(const core::ImageLoadOp& op) const {
    return eval_image_load(ctx, op, inputs, token);
  }
  core::Task<core::NodeOutputs> operator()(const core::ColorNormalizeOp& op) const {
    return eval_color_normalize(ctx, op, inputs, token);
  }
  core::Task<core::NodeOutputs> operator()(const core::EffectOp& op) const {
    return eval_effect(ctx, op, inputs, token);
  }
  core::Task<core::NodeOutputs> operator()(const core::TransitionOp& op) const {
    return eval_transition(ctx, op, inputs, token);
  }
  core::Task<core::NodeOutputs> operator()(const core::MaskApplyOp& op) const {
    return eval_mask_apply(ctx, op, inputs, token);
  }
  core::Task<core::NodeOutputs> operator()(const core::CompositorOp& op) const {
    return eval_compositor(ctx, op, inputs, token);
  }
};

}  // namespace

struct RenderGraphEvaluator::Impl {
  Impl(EditorRuntime& rt, hal::IRenderer& rend, RenderGraphConfig cfg)
      : ctx(rt, rend, cfg.session_config), config(cfg) {
    ctx.prefer_gpu_native_output = cfg.prefer_gpu_native_output;
  }

  OpContext ctx;
  RenderGraphConfig config;
};

RenderGraphEvaluator::RenderGraphEvaluator(EditorRuntime& runtime, hal::IRenderer& renderer,
                                           RenderGraphConfig config)
    : impl_(std::make_unique<Impl>(runtime, renderer, config)) {}

RenderGraphEvaluator::~RenderGraphEvaluator() = default;

void RenderGraphEvaluator::set_sources(std::unordered_map<core::SourceId, SourceEntry> sources) {
  std::lock_guard<std::mutex> lock(impl_->ctx.sources_mutex);
  impl_->ctx.sources = std::move(sources);
}

void RenderGraphEvaluator::set_track_count(std::size_t track_count) noexcept {
  // 纯闲置 cooldown 槽数与有效视频轨道数按比例挂钩（约 0.5x，夹在 [1, soft_max / 3]）：
  // 当前帧活跃片段受 active_now_clips 保护不计入闲置槽，避免多段切点/Scrub 堆积过多冗余解码器。
  const std::size_t soft_cap =
      std::max<std::size_t>(1U, impl_->config.session_config.soft_max_decoders / 3U);
  const std::size_t proportional = (track_count + 1U) / 2U;
  const std::size_t idle_limit = std::clamp<std::size_t>(proportional, 1U, soft_cap);
  impl_->ctx.sessions().set_max_idle_cooldown_sessions(idle_limit);
}

void RenderGraphEvaluator::set_prefer_gpu_native_output(bool prefer_native) noexcept {
  impl_->config.prefer_gpu_native_output = prefer_native;
  impl_->ctx.prefer_gpu_native_output = prefer_native;
}

core::Executor& RenderGraphEvaluator::executor_for(const core::RenderNode& node) noexcept {
  if (const auto* dec = std::get_if<core::ClipDecodeOp>(&node.op)) {
    return impl_->ctx.clip_decode_exec(dec->clip_id);
  }
  if (const auto* img = std::get_if<core::ImageLoadOp>(&node.op)) {
    return impl_->ctx.clip_io_exec(img->clip_id);
  }
  return impl_->ctx.gpu_or_render_exec();
}

core::Task<core::NodeOutputs> RenderGraphEvaluator::evaluate(
    const core::RenderNode& node, const std::vector<core::EvaluatedInput>& inputs,
    const core::VideoToken& token) {
  if (token.cancelled()) {
    co_return core::NodeOutputs::cancelled();
  }
  co_return co_await std::visit(OpDispatcher{impl_->ctx, inputs, token}, node.op);
}

namespace {

std::chrono::milliseconds effective_lookahead(const RenderGraphConfig& cfg,
                                              double speed) noexcept {
  const std::int64_t base_ms = std::max<std::int64_t>(0, cfg.prewarm_lookahead.count());
  const std::int64_t max_ms = std::max<std::int64_t>(base_ms, cfg.max_prewarm_lookahead.count());
  const double abs_speed = std::max(1.0, std::abs(speed));
  const auto scaled_ms =
      static_cast<std::int64_t>(std::llround(static_cast<double>(base_ms) * abs_speed));
  return std::chrono::milliseconds{std::clamp(scaled_ms, base_ms, max_ms)};
}

struct WindowScanResult {
  std::vector<core::ClipId> active_now_clips;
  std::vector<pipeline::ClipPrewarmTarget> targets;
};

WindowScanResult scan_prewarm_window(const core::Timeline& timeline, core::Timestamp playhead,
                                     int direction, std::chrono::milliseconds lookahead,
                                     bool include_now_clips) {
  WindowScanResult out;
  const int dir = direction < 0 ? -1 : 1;
  const core::Timestamp win_start =
      dir > 0 ? playhead : std::max(core::Timestamp{0}, playhead - lookahead);
  const core::Timestamp win_end = dir > 0 ? (playhead + lookahead) : playhead;

  const std::vector<core::Clip>& clips = timeline.clips();
  std::vector<const core::Clip*> now_clips;
  std::vector<const core::Clip*> future_clips;
  now_clips.reserve(4);
  future_clips.reserve(8);

  for (const core::Clip& clip : clips) {
    if (clip.offline || clip.is_image) {
      continue;
    }
    const core::Timestamp start = clip.timeline_start;
    const core::Timestamp end = core::clip_end(clip);
    if (end <= start) {
      continue;
    }
    if (start <= playhead && playhead < end) {
      now_clips.push_back(&clip);
      out.active_now_clips.push_back(clip.id);
      continue;
    }
    if (dir > 0) {
      if (start > playhead && start <= win_end) {
        future_clips.push_back(&clip);
      }
    } else {
      if (end <= playhead && end >= win_start) {
        future_clips.push_back(&clip);
      }
    }
  }

  auto has_same_track_overlap = [&](const core::Clip& c) noexcept -> bool {
    const core::Timestamp c_start = c.timeline_start;
    const core::Timestamp c_end = core::clip_end(c);
    for (const core::Clip& other : clips) {
      if (other.id == c.id || other.offline || other.is_image || other.track != c.track) {
        continue;
      }
      const core::Timestamp o_start = other.timeline_start;
      const core::Timestamp o_end = core::clip_end(other);
      if (o_start < c_end && c_start < o_end) {
        return true;
      }
    }
    return false;
  };

  out.targets.reserve((include_now_clips ? now_clips.size() : 0) + future_clips.size());

  if (include_now_clips) {
    for (const core::Clip* c : now_clips) {
      pipeline::ClipPrewarmTarget t;
      t.clip_id = c->id;
      t.source_id = c->source;
      t.boundary = playhead;
      t.is_overlap_transition = has_same_track_overlap(*c);
      t.clip_start = c->timeline_start;
      t.clip_end = core::clip_end(*c);
      out.targets.push_back(t);
    }
  }

  // 先按距 playhead 由近及远排序候选未来片段，确保每条轨道只取最近的 1 个非同源硬切未来片段。
  std::sort(future_clips.begin(), future_clips.end(),
            [playhead, dir](const core::Clip* a, const core::Clip* b) noexcept {
              const core::Timestamp ba = dir > 0 ? a->timeline_start : core::clip_end(*a);
              const core::Timestamp bb = dir > 0 ? b->timeline_start : core::clip_end(*b);
              const auto da = std::llabs((ba - playhead).count());
              const auto db = std::llabs((bb - playhead).count());
              if (da != db) {
                return da < db;
              }
              return a->id < b->id;
            });

  std::vector<bool> donor_claimed(now_clips.size(), false);
  std::unordered_map<core::TrackId, bool> track_claimed;
  track_claimed.reserve(4);
  for (const core::Clip* c : future_clips) {
    if (track_claimed.find(c->track) != track_claimed.end()) {
      continue;  // 每条轨道在预热窗口内最多预热最近的 1 个未来片段。
    }
    const bool overlap = has_same_track_overlap(*c);
    bool covered_by_same_source_handoff = false;
    if (!overlap) {
      const core::Timestamp c_start = c->timeline_start;
      const core::Timestamp c_end = core::clip_end(*c);
      for (std::size_t i = 0; i < now_clips.size(); ++i) {
        if (donor_claimed[i]) {
          continue;
        }
        const core::Clip* active = now_clips[i];
        const core::Timestamp a_start = active->timeline_start;
        const core::Timestamp a_end = core::clip_end(*active);
        const bool intervals_overlap = a_start < c_end && c_start < a_end;
        if (active->source == c->source && active->id != c->id && !intervals_overlap) {
          donor_claimed[i] = true;
          covered_by_same_source_handoff = true;
          break;
        }
      }
    }
    track_claimed.emplace(c->track, true);
    if (covered_by_same_source_handoff) {
      continue;
    }

    pipeline::ClipPrewarmTarget t;
    t.clip_id = c->id;
    t.source_id = c->source;
    t.boundary = dir > 0 ? c->timeline_start : core::clip_end(*c);
    t.is_overlap_transition = overlap;
    t.clip_start = c->timeline_start;
    t.clip_end = core::clip_end(*c);
    out.targets.push_back(t);
  }

  // 按距 playhead 由近及远排序，确保即将进入画面的片段优先完成预热。
  std::sort(out.targets.begin(), out.targets.end(),
            [playhead](const pipeline::ClipPrewarmTarget& a,
                       const pipeline::ClipPrewarmTarget& b) noexcept {
              const auto da = std::llabs((a.boundary - playhead).count());
              const auto db = std::llabs((b.boundary - playhead).count());
              return da < db;
            });
  return out;
}

}  // namespace

bool RenderGraphEvaluator::needs_prewarm_work(const core::Timeline& timeline,
                                              core::Timestamp playhead, int direction,
                                              bool keyframe_scrub_mode,
                                              bool include_now_clips, double speed) const noexcept {
  const auto st = impl_->ctx.sessions().stats();
  if (st.cooldown_decoders > 0 || st.warm_l0_containers > 0 || st.warm_l1_decoders > 0) {
    return true;
  }
  if (keyframe_scrub_mode && !include_now_clips) {
    return false;
  }
  const auto lookahead = effective_lookahead(impl_->config, speed);
  const WindowScanResult scanned =
      scan_prewarm_window(timeline, playhead, direction, lookahead, include_now_clips);
  return !scanned.targets.empty();
}

void RenderGraphEvaluator::prewarm_window(const core::Timeline& timeline, core::Timestamp playhead,
                                          int direction, bool keyframe_scrub_mode,
                                          bool include_now_clips, core::CancelView cancel,
                                          std::uint64_t epoch, double speed) {
  if (cancel.cancelled(epoch)) {
    return;
  }
  const int dir = direction < 0 ? -1 : 1;
  const auto lookahead = effective_lookahead(impl_->config, speed);
  const WindowScanResult scanned =
      scan_prewarm_window(timeline, playhead, dir, lookahead, include_now_clips);

  pipeline::ClipSessionManager& sessions = impl_->ctx.sessions();
  const auto before_stats = sessions.stats();
  if (scanned.targets.empty() && before_stats.cooldown_decoders == 0 &&
      before_stats.warm_l0_containers == 0 && before_stats.warm_l1_decoders == 0) {
    return;
  }

  sessions.sync_window(pipeline::ClipSessionManager::WallClock::now(), playhead, dir,
                       scanned.targets, keyframe_scrub_mode, scanned.active_now_clips, cancel,
                       epoch);
  if (trace_prewarm_enabled()) {
    const auto after_stats = sessions.stats();
    if (after_stats.warm_l1_decoders != before_stats.warm_l1_decoders ||
        after_stats.warm_l0_containers != before_stats.warm_l0_containers ||
        after_stats.evictions != before_stats.evictions) {
      std::fprintf(stderr,
                   "[renderplan-prewarm] now=%.3fs targets=%zu open=%zu/%zu "
                   "(active=%zu warm_l1=%zu cool=%zu l0=%zu hits=%llu handoffs=%llu)\n",
                   static_cast<double>(playhead.count()) / 1e9, scanned.targets.size(),
                   after_stats.total_open_decoders(), after_stats.soft_max_decoders,
                   after_stats.active_decoders, after_stats.warm_l1_decoders,
                   after_stats.cooldown_decoders, after_stats.warm_l0_containers,
                   static_cast<unsigned long long>(after_stats.prewarm_hits),
                   static_cast<unsigned long long>(after_stats.same_source_handoffs));
    }
  }
}

void RenderGraphEvaluator::prewarm_dry_run(const core::SequenceSpec& spec,
                                           core::Timestamp playhead, int direction,
                                           bool keyframe_scrub_mode, bool include_now_clips) {
  if (spec.timeline == nullptr) {
    return;
  }
  prewarm_window(*spec.timeline, playhead, direction, keyframe_scrub_mode, include_now_clips);
}

void RenderGraphEvaluator::abort_in_flight(bool permanent) noexcept {
  impl_->ctx.sessions().for_each_session(
      [permanent](core::ClipId, core::SourceId, pipeline::ClipSessionState,
                  const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        static_cast<RealClipDecodeSession*>(sess.get())->abort_in_flight(permanent);
      });
}

void RenderGraphEvaluator::quiesce(std::uint64_t /*epoch*/,
                                   std::chrono::nanoseconds /*target*/) {
  impl_->ctx.sessions().for_each_session(
      [](core::ClipId, core::SourceId, pipeline::ClipSessionState,
         const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        static_cast<RealClipDecodeSession*>(sess.get())->quiesce();
      });
}

core::Status RenderGraphEvaluator::position_sources(const PlayerContent& content,
                                                    std::uint64_t epoch,
                                                    std::chrono::nanoseconds target,
                                                    const core::ScrubHint& hint,
                                                    bool force_reposition) {
  std::unordered_map<core::ClipId, core::ClipRequest> active_reqs;
  for (const core::ClipRequest& req : core::resolve_clip_requests(content.timeline, target)) {
    if (content.track_kind(req.track) != TrackKind::video) {
      continue;
    }
    active_reqs.emplace(req.clip_id, req);
  }

  core::Status first_err{};
  impl_->ctx.sessions().for_each_session(
      [&](core::ClipId clip_id, core::SourceId, pipeline::ClipSessionState,
          const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        auto* real = static_cast<RealClipDecodeSession*>(sess.get());
        const auto found = active_reqs.find(clip_id);
        if (found != active_reqs.end()) {
          const core::Status st =
              real->position_for_epoch(epoch, found->second, hint, force_reposition);
          if (!st.ok() && first_err.ok()) {
            first_err = st;
          }
        } else {
          real->set_inactive_epoch(epoch);
        }
      });
  return first_err;
}

core::Status RenderGraphEvaluator::reset_local(const PlayerContent& content, std::uint64_t epoch,
                                               std::chrono::nanoseconds target) {
  std::unordered_map<core::ClipId, core::ClipRequest> active_reqs;
  for (const core::ClipRequest& req : core::resolve_clip_requests(content.timeline, target)) {
    if (content.track_kind(req.track) != TrackKind::video) {
      continue;
    }
    active_reqs.emplace(req.clip_id, req);
  }
  impl_->ctx.sessions().for_each_session(
      [&](core::ClipId clip_id, core::SourceId, pipeline::ClipSessionState,
          const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        if (const auto found = active_reqs.find(clip_id); found != active_reqs.end()) {
          static_cast<RealClipDecodeSession*>(sess.get())
              ->reset_local_for_epoch(epoch, found->second.source_ts);
        }
      });
  return {};
}

void RenderGraphEvaluator::resume(std::uint64_t /*epoch*/) {
  impl_->ctx.sessions().for_each_session(
      [](core::ClipId, core::SourceId, pipeline::ClipSessionState,
         const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        static_cast<RealClipDecodeSession*>(sess.get())->resume();
      });
}

std::uint64_t RenderGraphEvaluator::total_reader_seeks() const noexcept {
  std::uint64_t total = 0;
  impl_->ctx.sessions().for_each_session(
      [&total](core::ClipId, core::SourceId, pipeline::ClipSessionState,
               const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        total += static_cast<const RealClipDecodeSession*>(sess.get())->reader_seeks();
      });
  return total;
}

std::uint64_t RenderGraphEvaluator::total_decoder_flushes() const noexcept {
  std::uint64_t total = 0;
  impl_->ctx.sessions().for_each_session(
      [&total](core::ClipId, core::SourceId, pipeline::ClipSessionState,
               const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        total += static_cast<const RealClipDecodeSession*>(sess.get())->decoder_flushes();
      });
  return total;
}

std::size_t RenderGraphEvaluator::gc_expired() noexcept {
  return impl_->ctx.sessions().gc_expired();
}

void RenderGraphEvaluator::clear_idle() noexcept { impl_->ctx.sessions().clear_idle(); }

void RenderGraphEvaluator::retain_matching_sessions(
    const std::function<bool(core::ClipId, core::SourceId)>& keep) noexcept {
  impl_->ctx.sessions().retain_matching_sessions(keep);
}

void RenderGraphEvaluator::clear_image_cache() noexcept {
  impl_->ctx.clear_image_cache();
}

void RenderGraphEvaluator::shutdown() noexcept { impl_->ctx.shutdown(); }

pipeline::ClipSessionState RenderGraphEvaluator::session_state(
    core::ClipId clip_id) const noexcept {
  return impl_->ctx.sessions().state_of(clip_id);
}

pipeline::ClipSessionStats RenderGraphEvaluator::session_stats() const noexcept {
  return impl_->ctx.sessions().stats();
}

}  // namespace yacut::editor
