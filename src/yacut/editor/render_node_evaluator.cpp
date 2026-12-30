// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/render_node_evaluator.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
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
  core::PortIndex expected_outputs = 1;

  core::Task<core::NodeOutputs> operator()(const core::ClipDecodeOp& op) const {
    return eval_clip_decode(ctx, op, inputs, token);
  }
  core::Task<core::NodeOutputs> operator()(const core::ImageLoadOp& op) const {
    return eval_image_load(ctx, op, inputs, token);
  }
  core::Task<core::NodeOutputs> operator()(const core::TextRenderOp& op) const {
    return eval_text_render(ctx, op, inputs, token);
  }
  core::Task<core::NodeOutputs> operator()(const core::ColorNormalizeOp& op) const {
    return eval_color_normalize(ctx, op, inputs, token);
  }
  core::Task<core::NodeOutputs> operator()(const core::EffectOp& op) const {
    return eval_effect(ctx, op, inputs, token, expected_outputs);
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
  core::Task<core::NodeOutputs> operator()(const core::GeneratorOp& op) const {
    return eval_generator(ctx, op, inputs, token);
  }
};

}  // namespace

struct RenderNodeEvaluator::Impl {
  Impl(EditorRuntime& rt, hal::IRenderer& rend, RenderNodeEvaluatorConfig cfg)
      : ctx(rt, rend, cfg.session_config), config(cfg) {}

  OpContext ctx;
  RenderNodeEvaluatorConfig config;
};

RenderNodeEvaluator::RenderNodeEvaluator(EditorRuntime& runtime, hal::IRenderer& renderer,
                                           RenderNodeEvaluatorConfig config)
    : impl_(std::make_unique<Impl>(runtime, renderer, config)) {}

RenderNodeEvaluator::~RenderNodeEvaluator() = default;

void RenderNodeEvaluator::set_assets(std::unordered_map<core::AssetId, AssetEntry> sources) {
  std::lock_guard<std::mutex> lock(impl_->ctx.mutex);
  impl_->ctx.assets = std::move(sources);
}

void RenderNodeEvaluator::set_effect_package_bindings(
    const EffectPackageBindingTable& bindings) {
  impl_->ctx.set_effect_package_bindings(bindings);
}

void RenderNodeEvaluator::set_asset_idts(const AssetIdtTable& idts) {
  impl_->ctx.set_asset_idts(idts);
}

void RenderNodeEvaluator::set_track_count(std::size_t track_count) noexcept {
  // 软上限为 0（桌面端默认不限制）时，不额外裁剪闲置 cooldown 槽数，仅靠 TTL 回收。
  if (impl_->config.session_config.soft_max_decoders == 0U) {
    impl_->ctx.sessions().set_max_idle_cooldown_sessions(0U);
    return;
  }
  // 纯闲置 cooldown 槽数与有效视频轨道数按比例挂钩（约 0.5x，夹在 [1, soft_max / 3]）：
  // 当前帧活跃片段受 active_now_clips 保护不计入闲置槽，避免多段切点/Scrub 堆积过多冗余解码器。
  const std::size_t soft_cap =
      std::max<std::size_t>(1U, impl_->config.session_config.soft_max_decoders / 3U);
  const std::size_t proportional = (track_count + 1U) / 2U;
  const std::size_t idle_limit = std::clamp<std::size_t>(proportional, 1U, soft_cap);
  impl_->ctx.sessions().set_max_idle_cooldown_sessions(idle_limit);
}

core::Executor& RenderNodeEvaluator::executor_for(const core::RenderNode& node) noexcept {
  if (const auto* dec = std::get_if<core::ClipDecodeOp>(&node.op)) {
    return impl_->ctx.clip_decode_exec(dec->clip_id);
  }
  if (const auto* img = std::get_if<core::ImageLoadOp>(&node.op)) {
    return impl_->ctx.clip_io_exec(img->clip_id);
  }
  if (const auto* txt = std::get_if<core::TextRenderOp>(&node.op)) {
    return impl_->ctx.clip_io_exec(txt->clip_id);
  }
  if (std::holds_alternative<core::GeneratorOp>(node.op)) {
    return impl_->ctx.gpu_or_render_exec();
  }
  return impl_->ctx.gpu_or_render_exec();
}

core::Task<core::NodeOutputs> RenderNodeEvaluator::evaluate(
    const core::RenderNode& node, const std::vector<core::EvaluatedInput>& inputs,
    const core::VideoToken& token) {
  if (token.cancelled()) {
    co_return core::NodeOutputs::cancelled();
  }
  co_return co_await std::visit(OpDispatcher{impl_->ctx, inputs, token, node.output_count}, node.op);
}

namespace {

std::chrono::milliseconds effective_lookahead(const RenderNodeEvaluatorConfig& cfg,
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
  std::vector<std::size_t> now_clip_indices;
  std::vector<std::size_t> future_clip_indices;
  now_clip_indices.reserve(4);
  future_clip_indices.reserve(8);

  for (std::size_t idx = 0; idx < clips.size(); ++idx) {
    const core::Clip& clip = clips[idx];
    if (clip.offline || clip.is_image || clip.is_text || clip.is_generator) {
      continue;
    }
    const core::Timestamp start = clip.timeline_start;
    const core::Timestamp end = core::clip_end(clip);
    if (end <= start) {
      continue;
    }
    if (start <= playhead && playhead < end) {
      now_clip_indices.push_back(idx);
      out.active_now_clips.push_back(clip.id);
      continue;
    }
    if (dir > 0) {
      if (start > playhead && start <= win_end) {
        future_clip_indices.push_back(idx);
      }
    } else {
      if (end <= playhead && end >= win_start) {
        future_clip_indices.push_back(idx);
      }
    }
  }

  auto has_same_track_overlap = [&](const core::Clip& c) noexcept -> bool {
    const core::Timestamp c_start = c.timeline_start;
    const core::Timestamp c_end = core::clip_end(c);
    for (const core::Clip& other : clips) {
      if (other.id == c.id || other.offline || other.is_image || other.is_text ||
          other.is_generator || other.track != c.track) {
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

  out.targets.reserve((include_now_clips ? now_clip_indices.size() : 0) +
                      future_clip_indices.size());

  if (include_now_clips) {
    for (const std::size_t idx : now_clip_indices) {
      const core::Clip& c = clips[idx];
      pipeline::ClipPrewarmTarget t;
      t.clip_id = c.id;
      t.asset_id = c.asset_id;
      t.boundary = playhead;
      t.is_overlap_transition = has_same_track_overlap(c);
      t.clip_start = c.timeline_start;
      t.clip_end = core::clip_end(c);
      out.targets.push_back(t);
    }
  }

  // 先按距 playhead 由近及远排序候选未来片段，确保每条轨道只取最近的 1 个非同源硬切未来片段。
  std::sort(future_clip_indices.begin(), future_clip_indices.end(),
            [&clips, playhead, dir](std::size_t a_idx, std::size_t b_idx) noexcept {
              const core::Clip& a = clips[a_idx];
              const core::Clip& b = clips[b_idx];
              const core::Timestamp ba = dir > 0 ? a.timeline_start : core::clip_end(a);
              const core::Timestamp bb = dir > 0 ? b.timeline_start : core::clip_end(b);
              const auto da = std::llabs((ba - playhead).count());
              const auto db = std::llabs((bb - playhead).count());
              if (da != db) {
                return da < db;
              }
              return a.id < b.id;
            });

  std::vector<bool> donor_claimed(now_clip_indices.size(), false);
  std::unordered_map<core::TrackId, bool> track_claimed;
  track_claimed.reserve(4);
  for (const std::size_t c_idx : future_clip_indices) {
    const core::Clip& c = clips[c_idx];
    if (track_claimed.find(c.track) != track_claimed.end()) {
      continue;  // 每条轨道在预热窗口内最多预热最近的 1 个未来片段。
    }
    const bool overlap = has_same_track_overlap(c);
    bool covered_by_same_source_handoff = false;
    if (!overlap) {
      const core::Timestamp c_start = c.timeline_start;
      const core::Timestamp c_end = core::clip_end(c);
      for (std::size_t i = 0; i < now_clip_indices.size(); ++i) {
        if (donor_claimed[i]) {
          continue;
        }
        const core::Clip& active = clips[now_clip_indices[i]];
        const core::Timestamp a_start = active.timeline_start;
        const core::Timestamp a_end = core::clip_end(active);
        const bool intervals_overlap = a_start < c_end && c_start < a_end;
        if (active.asset_id == c.asset_id && active.id != c.id && !intervals_overlap) {
          donor_claimed[i] = true;
          covered_by_same_source_handoff = true;
          break;
        }
      }
    }
    track_claimed.emplace(c.track, true);
    if (covered_by_same_source_handoff) {
      continue;
    }

    pipeline::ClipPrewarmTarget t;
    t.clip_id = c.id;
    t.asset_id = c.asset_id;
    t.boundary = dir > 0 ? c.timeline_start : core::clip_end(c);
    t.is_overlap_transition = overlap;
    t.clip_start = c.timeline_start;
    t.clip_end = core::clip_end(c);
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

bool spec_has_extended_decode_sources(const core::SequenceSpec& spec) noexcept {
  if (!spec.compound_clips.empty()) {
    return true;
  }
  for (const auto& [track_id, mod] : spec.track_modifiers) {
    (void)track_id;
    if (!mod.transition_extra_clips.empty()) {
      return true;
    }
  }
  return false;
}

void append_spec_dry_run_targets(const core::SequenceSpec& spec, core::Timestamp playhead, int dir,
                                 std::chrono::nanoseconds lookahead, WindowScanResult& scanned) {
  if (!spec_has_extended_decode_sources(spec)) {
    return;
  }
  const core::Timestamp probe_ts =
      std::max(core::Timestamp{0}, playhead + (dir >= 0 ? lookahead : -lookahead));
  const core::RenderPlan future = core::build_render_plan(spec, probe_ts);
  std::unordered_set<core::ClipId> seen;
  seen.reserve(scanned.targets.size() + 8U);
  for (const auto& t : scanned.targets) {
    seen.insert(t.clip_id);
  }
  for (const core::ClipDecodeOp& dec : core::extract_decode_targets(future)) {
    if (seen.insert(dec.clip_id).second) {
      scanned.targets.push_back(pipeline::ClipPrewarmTarget{
          dec.clip_id, dec.asset_id, probe_ts, dec.is_overlap_transition});
    }
  }
}

}  // namespace

bool RenderNodeEvaluator::needs_prewarm_work(const core::SequenceSpec& spec,
                                              core::Timestamp playhead, int direction,
                                              bool keyframe_scrub_mode,
                                              bool include_now_clips, double speed) const noexcept try {
  if (!spec.timeline) {
    return false;
  }
  const auto st = impl_->ctx.sessions().stats();
  if (st.cooldown_decoders > 0 || st.warm_l0_containers > 0 || st.warm_l1_decoders > 0) {
    return true;
  }
  if (keyframe_scrub_mode && !include_now_clips) {
    return false;
  }
  const int dir = direction < 0 ? -1 : 1;
  const auto lookahead = effective_lookahead(impl_->config, speed);
  WindowScanResult scanned =
      scan_prewarm_window(*spec.timeline, playhead, dir, lookahead, include_now_clips);
  append_spec_dry_run_targets(spec, playhead, dir, lookahead, scanned);
  return !scanned.targets.empty();
} catch (...) {
  return false;
}

namespace {

// 两条 prewarm_window 重载（SequenceSpec / Timeline）在扫描之后的会话同步与追踪输出
// 完全一致，收为一份，避免只改一侧导致预热行为分叉。
void apply_prewarm_scan(pipeline::ClipSessionManager& sessions, core::Timestamp playhead, int dir,
                        bool keyframe_scrub_mode, core::CancelView cancel, std::uint64_t epoch,
                        const WindowScanResult& scanned) {
  const auto before_stats = sessions.stats();
  if (scanned.targets.empty() && before_stats.cooldown_decoders == 0 &&
      before_stats.warm_l0_containers == 0 && before_stats.warm_l1_decoders == 0) {
    return;
  }

  sessions.sync_window(pipeline::ClipSessionManager::WallClock::now(), playhead, dir,
                       scanned.targets, keyframe_scrub_mode, scanned.active_now_clips, cancel,
                       epoch);
  if (!trace_prewarm_enabled()) {
    return;
  }
  const auto after_stats = sessions.stats();
  if (after_stats.warm_l1_decoders == before_stats.warm_l1_decoders &&
      after_stats.warm_l0_containers == before_stats.warm_l0_containers &&
      after_stats.evictions == before_stats.evictions) {
    return;
  }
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

}  // namespace

bool RenderNodeEvaluator::needs_prewarm_work(const core::Timeline& timeline,
                                              core::Timestamp playhead, int direction,
                                              bool keyframe_scrub_mode,
                                              bool include_now_clips, double speed) const noexcept try {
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
} catch (...) {
  return false;
}

void RenderNodeEvaluator::prewarm_window(const core::SequenceSpec& spec, core::Timestamp playhead,
                                          int direction, bool keyframe_scrub_mode,
                                          bool include_now_clips, core::CancelView cancel,
                                          std::uint64_t epoch, double speed) {
  if (cancel.cancelled(epoch) || !spec.timeline) {
    return;
  }
  const int dir = direction < 0 ? -1 : 1;
  const auto lookahead = effective_lookahead(impl_->config, speed);
  WindowScanResult scanned =
      scan_prewarm_window(*spec.timeline, playhead, dir, lookahead, include_now_clips);
  append_spec_dry_run_targets(spec, playhead, dir, lookahead, scanned);
  apply_prewarm_scan(impl_->ctx.sessions(), playhead, dir, keyframe_scrub_mode, cancel, epoch,
                     scanned);
}

void RenderNodeEvaluator::prewarm_window(const core::Timeline& timeline, core::Timestamp playhead,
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
  apply_prewarm_scan(impl_->ctx.sessions(), playhead, dir, keyframe_scrub_mode, cancel, epoch,
                     scanned);
}

void RenderNodeEvaluator::prewarm_dry_run(const core::SequenceSpec& spec,
                                           core::Timestamp playhead, int direction,
                                           bool keyframe_scrub_mode, bool include_now_clips) {
  prewarm_window(spec, playhead, direction, keyframe_scrub_mode, include_now_clips);
}

void RenderNodeEvaluator::abort_in_flight(bool permanent) noexcept {
  impl_->ctx.sessions().for_each_session(
      [permanent](core::ClipId, core::AssetId, pipeline::ClipSessionState,
                  const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        static_cast<RealClipDecodeSession*>(sess.get())->abort_in_flight(permanent);
      });
}

void RenderNodeEvaluator::quiesce(std::uint64_t /*epoch*/,
                                   std::chrono::nanoseconds /*target*/) {
  impl_->ctx.sessions().for_each_session(
      [](core::ClipId, core::AssetId, pipeline::ClipSessionState,
         const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        static_cast<RealClipDecodeSession*>(sess.get())->quiesce();
      });
}

namespace {

std::unordered_map<core::ClipId, core::EdgeOverflowPolicy> build_clip_overflow_map(
    const core::Timeline& timeline) {
  std::unordered_map<core::ClipId, core::EdgeOverflowPolicy> out;
  out.reserve(timeline.clips().size());
  for (const core::Clip& clip : timeline.clips()) {
    out.emplace(clip.id, clip.overflow_policy);
  }
  return out;
}

}  // namespace

core::Status RenderNodeEvaluator::position_sources(const EditorContent& content,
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
  const auto overflow_policies = build_clip_overflow_map(content.timeline);

  core::Status first_err{};
  impl_->ctx.sessions().for_each_session(
      [&](core::ClipId clip_id, core::AssetId, pipeline::ClipSessionState,
          const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        auto* real = static_cast<RealClipDecodeSession*>(sess.get());
        const auto found = active_reqs.find(clip_id);
        if (found != active_reqs.end()) {
          core::ClipRequest req = found->second;
          if (const auto pol_it = overflow_policies.find(clip_id);
              pol_it != overflow_policies.end() &&
              pol_it->second != core::EdgeOverflowPolicy::transparent) {
            req.source_ts = normalize_overflow_source_ts(req.source_ts, pol_it->second,
                                                         real->duration(), impl_->ctx.runtime.fps);
          }
          const core::Status st = real->position_for_epoch(epoch, req, hint, force_reposition);
          if (!st.ok() && first_err.ok()) {
            first_err = st;
          }
        } else {
          real->set_inactive_epoch(epoch);
        }
      });
  return first_err;
}

core::Status RenderNodeEvaluator::reset_local(const EditorContent& content, std::uint64_t epoch,
                                               std::chrono::nanoseconds target) {
  std::unordered_map<core::ClipId, core::ClipRequest> active_reqs;
  for (const core::ClipRequest& req : core::resolve_clip_requests(content.timeline, target)) {
    if (content.track_kind(req.track) != TrackKind::video) {
      continue;
    }
    active_reqs.emplace(req.clip_id, req);
  }
  const auto overflow_policies = build_clip_overflow_map(content.timeline);
  impl_->ctx.sessions().for_each_session(
      [&](core::ClipId clip_id, core::AssetId, pipeline::ClipSessionState,
          const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        if (const auto found = active_reqs.find(clip_id); found != active_reqs.end()) {
          auto* real = static_cast<RealClipDecodeSession*>(sess.get());
          std::chrono::nanoseconds source_ts = found->second.source_ts;
          if (const auto pol_it = overflow_policies.find(clip_id);
              pol_it != overflow_policies.end() &&
              pol_it->second != core::EdgeOverflowPolicy::transparent) {
            source_ts = normalize_overflow_source_ts(source_ts, pol_it->second, real->duration(),
                                                     impl_->ctx.runtime.fps);
          }
          real->reset_local_for_epoch(epoch, source_ts);
        }
      });
  return {};
}

void RenderNodeEvaluator::resume(std::uint64_t /*epoch*/) {
  impl_->ctx.sessions().for_each_session(
      [](core::ClipId, core::AssetId, pipeline::ClipSessionState,
         const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        static_cast<RealClipDecodeSession*>(sess.get())->resume();
      });
}

std::uint64_t RenderNodeEvaluator::total_reader_seeks() const noexcept {
  std::uint64_t total = 0;
  impl_->ctx.sessions().for_each_session(
      [&total](core::ClipId, core::AssetId, pipeline::ClipSessionState,
               const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        total += static_cast<const RealClipDecodeSession*>(sess.get())->reader_seeks();
      });
  return total;
}

std::uint64_t RenderNodeEvaluator::total_decoder_flushes() const noexcept {
  std::uint64_t total = 0;
  impl_->ctx.sessions().for_each_session(
      [&total](core::ClipId, core::AssetId, pipeline::ClipSessionState,
               const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        total += static_cast<const RealClipDecodeSession*>(sess.get())->decoder_flushes();
      });
  return total;
}

std::size_t RenderNodeEvaluator::gc_expired() noexcept {
  return impl_->ctx.sessions().gc_expired();
}

void RenderNodeEvaluator::clear_idle() noexcept { impl_->ctx.sessions().clear_idle(); }

void RenderNodeEvaluator::retain_and_rebind_sessions(
    const std::function<std::optional<core::AssetId>(core::ClipId, core::AssetId)>&
        rebind) noexcept {
  impl_->ctx.sessions().retain_and_rebind_sessions(rebind);
}

void RenderNodeEvaluator::clear_image_cache() noexcept {
  impl_->ctx.clear_image_cache();
}

void RenderNodeEvaluator::shutdown() noexcept { impl_->ctx.shutdown(); }

pipeline::ClipSessionState RenderNodeEvaluator::session_state(
    core::ClipId clip_id) const noexcept {
  return impl_->ctx.sessions().state_of(clip_id);
}

pipeline::ClipSessionStats RenderNodeEvaluator::session_stats() const noexcept {
  return impl_->ctx.sessions().stats();
}

}  // namespace yacut::editor
