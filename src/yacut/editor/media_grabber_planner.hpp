// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// MediaGrabber 内部纯算法规划器：关键帧容差吸附、安全 seek 落点计算、批量归并去重与关键帧过滤。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "yacut/core/runtime/keyframe_index.hpp"
#include "yacut/editor/bgra_utils.hpp"
#include "yacut/editor/media_grabber.hpp"

namespace yacut::editor::detail {

std::chrono::nanoseconds sat_sub_ns(std::chrono::nanoseconds a,
                                    std::chrono::nanoseconds b) noexcept;

std::chrono::nanoseconds sat_add_ns(std::chrono::nanoseconds a,
                                    std::chrono::nanoseconds b) noexcept;

std::uint64_t abs_dist_ns(std::chrono::nanoseconds a, std::chrono::nanoseconds b) noexcept;

GrabTolerance sanitize_tolerance(GrabTolerance tol) noexcept;

// 计算 MP4/MOV 等 B 帧容器索引 DTS→PTS 的近似平移量。
std::chrono::nanoseconds estimate_keyframe_dts_to_pts_shift(
    const core::KeyframeIndex* keyframes) noexcept;

// 计算单关键帧 BACKWARD seek 的安全落点。
std::chrono::nanoseconds safe_keyframe_seek_pts(const std::vector<core::Keyframe>& entries,
                                                std::size_t idx, std::chrono::nanoseconds shift,
                                                std::chrono::nanoseconds duration) noexcept;

struct ResolvedGrabTarget {
  std::chrono::nanoseconds decode_pts{0};
  bool keyframe_only = false;
  std::chrono::nanoseconds tolerance_before{0};
  std::chrono::nanoseconds tolerance_after{0};
};

// 第 1 层（关键帧索引前后短路）与第 2 层（容差提前停解）的目标解析。
ResolvedGrabTarget resolve_grab_target(std::chrono::nanoseconds effective_pts, GrabTolerance tol,
                                       const core::KeyframeIndex* keyframes,
                                       std::chrono::nanoseconds duration) noexcept;

struct MediaBatchGroup {
  std::chrono::nanoseconds effective_pts{0};
  ResolvedGrabTarget target{};
  std::vector<GrabRequestSlot> requests;
};

// 第 3 层（批量容差归并去重）：越界钳位 + 关键帧吸附归并 + 按 decode_pts 升序排列。
std::vector<MediaBatchGroup> build_media_batch_groups(
    const std::vector<std::chrono::nanoseconds>& timestamps, std::chrono::nanoseconds duration,
    GrabTolerance tol, const core::KeyframeIndex* keyframes);

// 按区间 / 最小间隔 / 上限过滤容器关键帧索引，返回估计 PTS 列表。
std::vector<std::chrono::nanoseconds> filter_keyframe_timestamps(
    const core::KeyframeIndex* index, const KeyframeFilterOptions& filter);

}  // namespace yacut::editor::detail
