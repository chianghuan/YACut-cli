// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 原始时间戳展开：把容器/协议的时间戳转换为「0 起、严格递增」的纳秒时间。
//
// 约束（design D3b）：
// 1. 每流一个实例；状态独立，不得跨流共享。
// 2. 回绕跟踪基于 DTS（解码顺序），不是 PTS；PTS 因 B 帧可回退。
// 3. 位宽由 demuxer / 协议给出：MPEG-TS 为 33，32 位微秒源为 32，MP4 通常为 64。
// 4. 回退或大前跳判定为不连续，按名义间隔重基并向上层报告一次，禁止静默映射为 0。
// 5. 输出必须严格递增；同一时间戳重复出现时至少 +1ns。

#include <chrono>
#include <cstdint>
#include <optional>

#include "yacut/ffmpeg/time_base.hpp"

namespace yacut::ffmpeg {

struct TimestampUnwrapperConfig {
  Rational time_base{1, 1000};
  // 0 或 64 表示不做模回绕（MP4 常见），只做原点归一与不连续检测。
  std::uint32_t wrap_bits = 64;
  // 名义帧间隔；用于不连续重基与自动阈值，未知时保持 0。
  std::chrono::nanoseconds nominal_interval{0};
  // 前跳超过该阈值判定为不连续；0 表示自动取 max(1s, 2 × 名义间隔)。
  std::chrono::nanoseconds discontinuity_threshold{0};
};

struct UnwrappedTimestamp {
  std::chrono::nanoseconds value{0};
  // 本次输入被判为不连续并重基；上层决定切段或失败，不得当作正常推进。
  bool discontinuity = false;
};

class TimestampUnwrapper {
 public:
  explicit TimestampUnwrapper(TimestampUnwrapperConfig config) noexcept;

  // 清空状态，下一帧重新作为原点（seek / flush 时调用）。
  void reset() noexcept;

  // 以给定原始时间戳重新锚定到指定时间轴位置。
  // 用于 seek / flush 后保持容器时间轴连续，而不是把新位置重新归零。
  void rebase(std::int64_t raw_timestamp, std::chrono::nanoseconds timeline) noexcept;

  // 以容器原点 origin（ns）锚定原始时间戳：输出时间轴 = to_nanoseconds(unwrapped_ticks) - origin，
  // 保证同流无 B 帧时 packet.dts 与 packet.pts 按同一原点逐纳秒严格一致。
  void anchor(std::int64_t raw_timestamp, std::chrono::nanoseconds origin) noexcept;

  // 输入原始时间戳（解码顺序），输出展开后的纳秒时间。
  UnwrappedTimestamp unwrap(std::int64_t raw_timestamp) noexcept;

  // 在最近一次 anchor/rebase/unwrap 建立的同一展开坐标系内换算同包 PTS：
  // 通过带回绕感知的有符号差值 (raw_pts - last_raw_) 叠加到 unwrapped_ticks_，并同步
  // 叠加重包 +1ns 推高量，避免在重复 DTS、33/32-bit 回绕或不连续重基时人为制造 dts > pts，
  // 同时如实保留输入源自带的负 composition offset（raw_pts < raw_dts）。
  std::optional<std::chrono::nanoseconds> unwrap_pts(std::int64_t raw_pts) const noexcept;

  bool started() const noexcept { return started_; }
  std::chrono::nanoseconds last_output() const noexcept { return last_output_; }

 private:
  std::chrono::nanoseconds effective_threshold() const noexcept;

  TimestampUnwrapperConfig config_;
  bool started_ = false;
  std::int64_t last_raw_ = 0;
  std::int64_t unwrapped_ticks_ = 0;
  std::int64_t nominal_ticks_ = 0;
  std::chrono::nanoseconds base_timeline_{0};
  std::chrono::nanoseconds origin_offset_{0};
  std::chrono::nanoseconds last_output_{0};
  std::chrono::nanoseconds last_bump_{0};
};

}  // namespace yacut::ffmpeg
