// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <chrono>
#include <cstdint>

#include "yacut/core/runtime/cancel_view.hpp"
#include "yacut/core/runtime/media_clock.hpp"

namespace yacut::core {

using TokenId = std::uint64_t;
using TrackId = std::uint32_t;
using ClipId = std::uint64_t;
using AssetId = std::uint64_t;
using EffectId = std::uint64_t;

enum class OutputKind : std::uint8_t {
  playback,
  export_,
};

enum class SeekAccuracy : std::uint8_t {
  exact,
  keyframe,
};

struct ScrubHint {
  static constexpr std::chrono::nanoseconds kMinTolerance = std::chrono::milliseconds{1};

  bool active = false;
  SeekAccuracy accuracy = SeekAccuracy::exact;
  // 时间线轴（playhead）上的移动方向：+1 前进、-1 后退。
  // 与片段是否倒放无关——源时刻轴方向需经 source_direction() 换算。
  std::int64_t timeline_direction = 1;
  std::chrono::nanoseconds tolerance = kMinTolerance;

  std::chrono::nanoseconds effective_tolerance() const noexcept {
    return tolerance < kMinTolerance ? kMinTolerance : tolerance;
  }

  // 换算到源时刻轴：倒放片段的时间线前进对应源时刻后退。
  // 非 scrub（播放 / 导出）时时间线恒前进，方向只由片段是否倒放决定。
  std::int64_t source_direction(bool clip_reversed) const noexcept {
    const std::int64_t timeline = (!active || timeline_direction >= 0) ? 1 : -1;
    return clip_reversed ? -timeline : timeline;
  }
};

struct ClipRequest {
  TrackId track = 0;
  ClipId clip_id = 0;
  AssetId asset_id = 0;
  std::chrono::nanoseconds source_ts{0};
  std::chrono::nanoseconds source_in{0};
  std::chrono::nanoseconds source_out{0};
  double speed = 1.0;
  bool reversed = false;
  std::uint32_t layer = 0;
};

// 所有媒体 Token 共享的控制面；不得包含帧、样本或其他媒体载荷。
// Token 是播放会话的主语——Pump 按时钟发放 Token，Admission 给 Token 分配槽位，
// 执行器与算子消费 Token，Sink 按 Token.id 排序。各媒体类型的 Token（VideoToken/AudioToken）
// 都是 TokenContext + 媒体载荷。
struct TokenContext {
  TokenId id = 0;
  std::uint64_t epoch = 0;
  double speed = 1.0;
  OutputKind output_kind = OutputKind::playback;
  std::chrono::steady_clock::time_point deadline{};
  CancelView cancel;
  // 播放主时钟视图（非拥有，生命周期覆盖在途 token）：用于后半段过期早停与汇点节律呈现。
  const IMediaClock* clock = nullptr;
  // 播放态严重迟到早停阈值：> 0 且 (clock.playhead - timeline_ts) > 阈值时，
  // 后半段算子（色转/上传/合成）与预览汇点可直接跳过以腾出槽位；<= 0 表示不早停。
  std::chrono::nanoseconds late_drop_threshold{0};
  // 立即呈现标记：暂停态单帧刷新（seek）使用，绕过时钟节律等待与过期丢弃。
  bool immediate_present = false;

  bool cancelled() const noexcept { return cancel.cancelled(epoch); }
  bool stale() const noexcept { return cancel.stale(epoch); }
};

}  // namespace yacut::core
