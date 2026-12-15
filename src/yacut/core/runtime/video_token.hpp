// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <chrono>

#include "yacut/core/runtime/request.hpp"

namespace yacut::core {

// 一个 VideoToken 对应时间线上某一时刻的最多一帧输出（纯值类型，不持有堆资源）。
struct VideoToken {
  TokenContext context;
  std::chrono::nanoseconds timeline_ts{0};
  ScrubHint scrub;
  // 极速关键帧模式：解码阶段仅解目标前最近 1 个关键帧即返回（跳过 P/B 帧），供快速缩略图/网格拼图使用。
  bool keyframe_only = false;
  // 抓帧时间容差窗口（仅非播放抓帧按需设置；默认 0，对播放与精确导出完全无影响）：
  // 任一为正时，解码器可在 [source_ts - tolerance_before, source_ts + tolerance_after] 闭区间内
  // 命中缓存帧或提前停解返回首达有效帧。
  std::chrono::nanoseconds tolerance_before{0};
  std::chrono::nanoseconds tolerance_after{0};

  bool has_tolerance() const noexcept {
    return tolerance_before > std::chrono::nanoseconds::zero() ||
           tolerance_after > std::chrono::nanoseconds::zero();
  }

  bool cancelled() const noexcept { return context.cancelled(); }
  bool stale() const noexcept { return context.stale(); }

  // 播放态严重迟到判定：供色转/上传/合成等后半段渲染节点在解码之后早停跳过，
  // 保留解码参考链不断，同时省下重算力并尽快释放槽位。
  bool expired_for_playback() const noexcept {
    if (context.immediate_present || context.output_kind != OutputKind::playback ||
        context.clock == nullptr || context.late_drop_threshold.count() <= 0) {
      return false;
    }
    const MediaClockSnapshot snap = context.clock->snapshot();
    if (!snap.running || snap.epoch != context.epoch) {
      return false;
    }
    return (snap.playhead - timeline_ts) > context.late_drop_threshold;
  }
};

}  // namespace yacut::core
