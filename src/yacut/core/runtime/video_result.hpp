// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <utility>

#include "yacut/core/runtime/frame_ref.hpp"
#include "yacut/core/runtime/exec_result.hpp"

namespace yacut::core {

// 本 token 实际使用的源素材帧时刻：由解码侧带到呈现侧，用于诊断日志里
// 对账「请求时刻 vs 上屏帧的真实源时刻」（YACUT_TRACE_PTS）。
void dbg_record_source_pts(std::uint64_t token_id, std::chrono::nanoseconds pts) noexcept;
std::optional<std::chrono::nanoseconds> dbg_lookup_source_pts(std::uint64_t token_id) noexcept;

struct VideoResult {
  ExecStatus status = ExecStatus::missing;
  FrameRef frame;
  ExecError error = ExecError::none;
  // 产出帧在源时间轴上的实际时刻（不是请求时刻；at_or_before 命中或关键帧降级时会早于请求）。
  // 仅 status == ok 时有意义，供诊断与内容身份使用。
  std::chrono::nanoseconds pts{0};

  static VideoResult success(FrameRef frame, std::chrono::nanoseconds pts = {}) {
    return VideoResult{ExecStatus::ok, std::move(frame), ExecError::none, pts};
  }

  static VideoResult missing() { return {}; }

  static VideoResult no_material() {
    return VideoResult{ExecStatus::no_material, {}, ExecError::none};
  }

  static VideoResult end_of_stream() {
    return VideoResult{ExecStatus::end_of_stream, {}, ExecError::none};
  }

  static VideoResult end_of_file() {
    return VideoResult{ExecStatus::end_of_file, {}, ExecError::none};
  }

  static VideoResult skipped() {
    return VideoResult{ExecStatus::skipped, {}, ExecError::none};
  }

  static VideoResult cancelled() {
    return VideoResult{ExecStatus::cancelled, {}, ExecError::none};
  }

  static VideoResult failed(ExecError error) {
    return VideoResult{ExecStatus::failed, {}, error};
  }
};

}  // namespace yacut::core
