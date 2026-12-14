// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <utility>

#include "yacut/editor/clip_decode_session.hpp"
#include "yacut/editor/ops/ops.hpp"

namespace yacut::editor {

namespace {

// 诊断开关：打印每条轨道每 token 的请求源时刻与解码产出的实际帧时刻，供对账。
bool trace_pts_enabled() noexcept {
  static const bool enabled = [] {
    const char* env = std::getenv("YACUT_TRACE_PTS");
    return env != nullptr && env[0] != '\0' && env[0] != '0';
  }();
  return enabled;
}

// 与 preview_sink / frame_graph_executor 同一时基的墙钟毫秒。
double dbg_ms() noexcept {
  static const auto origin = std::chrono::steady_clock::now();
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - origin)
      .count();
}

}  // namespace

// ClipDecodeOp：按 ClipId 取专属解码会话解码一帧，并把解码期动态元数据随帧携带。
core::Task<core::NodeOutputs> eval_clip_decode(OpContext& ctx, const core::ClipDecodeOp& op,
                                               std::span<const core::EvaluatedInput>,
                                               const core::VideoToken& token) {
  auto guard = ctx.sessions().acquire_active(op.clip_id, op.source_id);
  if (!guard) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }
  auto* sess = static_cast<RealClipDecodeSession*>(guard.value().get());
  core::VideoResult decoded = co_await sess->decode(op, token, ctx.runtime.metrics);
  if (trace_pts_enabled() && decoded.status == core::ExecStatus::ok && op.layer == 0) {
    // 仅在启用 YACUT_TRACE_PTS 诊断开关时登记源帧时刻，避免稳态无意义全局锁开销。
    core::dbg_record_source_pts(token.context.id, decoded.pts);
  }
  if (trace_pts_enabled()) {
    std::fprintf(stderr,
                 "[pts] decode tl=%.3fs track=%u layer=%u req_src=%.3fs got=%.3fs status=%d "
                 "id=%llu t=%.1f\n",
                 static_cast<double>(token.timeline_ts.count()) / 1e9,
                 static_cast<unsigned>(op.track_id),
                 static_cast<unsigned>(op.layer),
                 static_cast<double>(op.source_ts.count()) / 1e9,
                 static_cast<double>(decoded.pts.count()) / 1e9,
                 static_cast<int>(decoded.status),
                 static_cast<unsigned long long>(token.context.id), dbg_ms());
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
