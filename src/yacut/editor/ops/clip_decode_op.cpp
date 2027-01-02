// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <utility>

#include "yacut/core/debug_trace.hpp"
#include "yacut/editor/clip_decode_session.hpp"
#include "yacut/editor/ops/ops.hpp"

namespace yacut::editor {

namespace {

// freeze_edge / loop 重写 source_ts 后，确保 ClipRequest 的 [source_in, source_out) 覆盖目标时刻，
// 防止 ClipDecoder::outside_clip() 将合法定格/循环采样误判为 no_material。
void ensure_source_range_covers(core::ClipDecodeOp& op) noexcept {
  if (op.reversed) {
    op.source_in = std::max(op.source_in, op.source_ts);
    if (op.source_out >= op.source_ts) {
      op.source_out = op.source_ts - std::chrono::nanoseconds{1};
    }
  } else {
    op.source_in = std::min(op.source_in, op.source_ts);
    if (op.source_out <= op.source_ts) {
      op.source_out = op.source_ts + std::chrono::nanoseconds{1};
    }
  }
}

}  // namespace

// ClipDecodeOp：按 ClipId 取专属解码会话解码一帧，并把解码期动态元数据随帧携带。
core::Task<core::NodeOutputs> eval_clip_decode(OpContext& ctx, const core::ClipDecodeOp& op,
                                               std::span<const core::EvaluatedInput>,
                                               const core::VideoToken& token) {
  auto guard = ctx.sessions().acquire_active(op.clip_id, op.asset_id);
  if (!guard) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }
  auto* sess = static_cast<RealClipDecodeSession*>(guard.value().get());

  core::ClipDecodeOp effective_op = op;
  const std::chrono::nanoseconds media_dur = sess->duration();
  const std::chrono::nanoseconds frame_step = nominal_frame_step(ctx.runtime.fps);

  if (op.overflow_policy != core::EdgeOverflowPolicy::transparent) {
    const std::chrono::nanoseconds normalized =
        normalize_overflow_source_ts(effective_op.source_ts, op.overflow_policy, media_dur,
                                     ctx.runtime.fps);
    if (normalized != effective_op.source_ts) {
      effective_op.source_ts = normalized;
      ensure_source_range_covers(effective_op);
    }
  }

  core::VideoResult decoded = co_await sess->decode(effective_op, token, ctx.runtime.metrics);

  // 容器时长未知或音轨/容器略长于视频轨时，在合法容器时长内越过真实尾帧可能触发解码器 EOS：
  // 即使 overflow_policy == transparent，只要请求时刻仍在 [0, actual_media_dur) 容器标称范围内，
  // 也按已耗尽游标的真实末帧 PTS（或关键帧表末项）确定性二次夹取定格，避免片尾闪露底图；
  // 真正越过 actual_media_dur 的 transparent 请求仍忠实返回 end_of_stream。
  // 注：首次冷解码前 sess->duration() 可能为 0，需在 decode() 完成后再读取实际容器时长。
  const std::chrono::nanoseconds actual_media_dur = sess->duration();
  const bool in_container_tail_eos =
      op.overflow_policy == core::EdgeOverflowPolicy::transparent &&
      actual_media_dur > std::chrono::nanoseconds::zero() &&
      effective_op.source_ts < actual_media_dur &&
      effective_op.source_ts >= std::chrono::nanoseconds::zero();
  if (decoded.status == core::ExecStatus::end_of_stream && !token.cancelled() &&
      (op.overflow_policy != core::EdgeOverflowPolicy::transparent || in_container_tail_eos)) {
    std::optional<std::chrono::nanoseconds> retry_ts;
    const pipeline::DecodeCursorSnapshot cur = sess->cursor_snapshot();
    if (op.overflow_policy == core::EdgeOverflowPolicy::freeze_edge || in_container_tail_eos) {
      if (cur.exhausted && cur.last_decoded_pts.has_value() &&
          *cur.last_decoded_pts < effective_op.source_ts) {
        retry_ts = std::max(std::chrono::nanoseconds::zero(), *cur.last_decoded_pts);
      } else if (const core::KeyframeIndex* kf = sess->video_keyframes();
                 kf != nullptr && !kf->empty() &&
                 kf->entries().back().pts < effective_op.source_ts) {
        retry_ts = std::max(std::chrono::nanoseconds::zero(), kf->entries().back().pts);
      } else if (effective_op.source_ts > std::chrono::nanoseconds::zero()) {
        retry_ts = std::chrono::nanoseconds::zero();
      }
    } else if (op.overflow_policy == core::EdgeOverflowPolicy::loop) {
      if (cur.exhausted && cur.last_decoded_pts.has_value()) {
        const std::chrono::nanoseconds last_valid =
            std::max(std::chrono::nanoseconds::zero(), *cur.last_decoded_pts);
        const std::chrono::nanoseconds video_period = last_valid + frame_step;
        if (video_period > std::chrono::nanoseconds::zero()) {
          std::chrono::nanoseconds wrapped = wrap_euclidean_ns(op.source_ts, video_period);
          if (wrapped > last_valid) {
            wrapped = last_valid;
          }
          if (wrapped < effective_op.source_ts) {
            retry_ts = wrapped;
          }
        }
      }
    }
    if (retry_ts.has_value()) {
      effective_op.source_ts = *retry_ts;
      ensure_source_range_covers(effective_op);
      decoded = co_await sess->decode(effective_op, token, ctx.runtime.metrics);
    }
  }

  if (core::trace_pts_enabled()) {
    std::fprintf(stderr,
                 "[pts] decode tl=%.3fs track=%u layer=%u req_src=%.3fs got=%.3fs status=%d "
                 "id=%llu t=%.1f\n",
                 static_cast<double>(token.timeline_ts.count()) / 1e9,
                 static_cast<unsigned>(op.track_id),
                 static_cast<unsigned>(op.layer),
                 static_cast<double>(effective_op.source_ts.count()) / 1e9,
                 static_cast<double>(decoded.pts.count()) / 1e9,
                 static_cast<int>(decoded.status),
                 static_cast<unsigned long long>(token.context.id), core::trace_elapsed_ms());
  }
  if (decoded.status != core::ExecStatus::ok) {
    co_return core::NodeOutputs::status_only(decoded.status, decoded.error);
  }
  core::BufferHandle pkt_h = ctx.packet_pool.acquire();
  if (!pkt_h.valid()) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }
  auto* pkt = pkt_h.as<DynamicDecodedPacket>();
  sess->fill_meta(*pkt);
  pkt->raw_frame = std::move(decoded.frame);
  co_return core::NodeOutputs::single(core::FrameRef(std::move(pkt_h)));
}

}  // namespace yacut::editor
