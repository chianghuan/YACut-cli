// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/media_grabber_planner.hpp"

#include <algorithm>
#include <iterator>
#include <optional>
#include <utility>

namespace yacut::editor::detail {

std::chrono::nanoseconds sat_sub_ns(std::chrono::nanoseconds a,
                                    std::chrono::nanoseconds b) noexcept {
  if (b <= std::chrono::nanoseconds::zero()) {
    return a;
  }
  const std::int64_t min_v = std::chrono::nanoseconds::min().count();
  if (a.count() <= min_v + b.count()) {
    return std::chrono::nanoseconds::min();
  }
  return a - b;
}

std::chrono::nanoseconds sat_add_ns(std::chrono::nanoseconds a,
                                    std::chrono::nanoseconds b) noexcept {
  if (b <= std::chrono::nanoseconds::zero()) {
    return a;
  }
  const std::int64_t max_v = std::chrono::nanoseconds::max().count();
  if (a.count() >= max_v - b.count()) {
    return std::chrono::nanoseconds::max();
  }
  return a + b;
}

std::uint64_t abs_dist_ns(std::chrono::nanoseconds a, std::chrono::nanoseconds b) noexcept {
  const std::int64_t diff = a.count() - b.count();
  return static_cast<std::uint64_t>(diff < 0 ? -(diff + 1) + 1ULL : diff);
}

GrabTolerance sanitize_tolerance(GrabTolerance tol) noexcept {
  if (tol.before < std::chrono::nanoseconds::zero()) {
    tol.before = std::chrono::nanoseconds::zero();
  }
  if (tol.after < std::chrono::nanoseconds::zero()) {
    tol.after = std::chrono::nanoseconds::zero();
  }
  return tol;
}

std::chrono::nanoseconds estimate_keyframe_dts_to_pts_shift(
    const core::KeyframeIndex* keyframes) noexcept {
  if (keyframes == nullptr || keyframes->empty()) {
    return std::chrono::nanoseconds::zero();
  }
  const std::chrono::nanoseconds first = keyframes->entries().front().pts;
  return first < std::chrono::nanoseconds::zero() ? -first : std::chrono::nanoseconds::zero();
}

std::chrono::nanoseconds safe_keyframe_seek_pts(const std::vector<core::Keyframe>& entries,
                                                std::size_t idx, std::chrono::nanoseconds shift,
                                                std::chrono::nanoseconds duration) noexcept {
  const std::chrono::nanoseconds est_pts =
      std::max(std::chrono::nanoseconds::zero(), entries[idx].pts + shift);
  std::chrono::nanoseconds cushion = std::chrono::milliseconds(200);
  if (idx + 1U < entries.size()) {
    const std::chrono::nanoseconds next_est = std::max(est_pts, entries[idx + 1U].pts + shift);
    const std::chrono::nanoseconds half_gap = (next_est - est_pts) / 2;
    cushion = std::min(cushion, half_gap);
  }
  std::chrono::nanoseconds seek_pts = sat_add_ns(est_pts, cushion);
  if (duration > std::chrono::nanoseconds::zero() && seek_pts >= duration) {
    seek_pts = duration - std::chrono::nanoseconds{1};
  }
  return std::max(std::chrono::nanoseconds::zero(), seek_pts);
}

ResolvedGrabTarget resolve_grab_target(std::chrono::nanoseconds effective_pts, GrabTolerance tol,
                                       const core::KeyframeIndex* keyframes,
                                       std::chrono::nanoseconds duration) noexcept {
  ResolvedGrabTarget out;
  out.decode_pts = effective_pts;
  if (tol.is_exact()) {
    return out;
  }

  std::chrono::nanoseconds lo = sat_sub_ns(effective_pts, tol.before);
  std::chrono::nanoseconds hi = sat_add_ns(effective_pts, tol.after);
  if (lo < std::chrono::nanoseconds::zero()) {
    lo = std::chrono::nanoseconds::zero();
  }
  if (duration > std::chrono::nanoseconds::zero() && hi >= duration) {
    hi = duration - std::chrono::nanoseconds{1};
  }

  if (keyframes != nullptr && !keyframes->empty()) {
    const auto& entries = keyframes->entries();
    const std::chrono::nanoseconds shift = estimate_keyframe_dts_to_pts_shift(keyframes);
    const std::chrono::nanoseconds query_raw = effective_pts - shift;

    const auto it = std::upper_bound(
        entries.begin(), entries.end(), query_raw,
        [](std::chrono::nanoseconds q, const core::Keyframe& kf) noexcept { return q < kf.pts; });

    std::optional<std::size_t> before_idx;
    if (it != entries.begin()) {
      const std::size_t idx = static_cast<std::size_t>(std::distance(entries.begin(), it) - 1);
      const std::chrono::nanoseconds est =
          std::max(std::chrono::nanoseconds::zero(), entries[idx].pts + shift);
      if (est >= lo && est <= hi) {
        before_idx = idx;
      }
    }
    std::optional<std::size_t> after_idx;
    if (it != entries.end()) {
      const std::size_t idx = static_cast<std::size_t>(std::distance(entries.begin(), it));
      const std::chrono::nanoseconds est =
          std::max(std::chrono::nanoseconds::zero(), entries[idx].pts + shift);
      if (est >= lo && est <= hi) {
        after_idx = idx;
      }
    }

    std::optional<std::size_t> chosen_idx;
    if (before_idx.has_value() && after_idx.has_value()) {
      const std::chrono::nanoseconds est_b =
          std::max(std::chrono::nanoseconds::zero(), entries[*before_idx].pts + shift);
      const std::chrono::nanoseconds est_a =
          std::max(std::chrono::nanoseconds::zero(), entries[*after_idx].pts + shift);
      const std::uint64_t d_before = abs_dist_ns(effective_pts, est_b);
      const std::uint64_t d_after = abs_dist_ns(est_a, effective_pts);
      chosen_idx = (d_after < d_before) ? after_idx : before_idx;
    } else if (before_idx.has_value()) {
      chosen_idx = before_idx;
    } else if (after_idx.has_value()) {
      chosen_idx = after_idx;
    }

    if (chosen_idx.has_value()) {
      out.decode_pts = safe_keyframe_seek_pts(entries, *chosen_idx, shift, duration);
      out.keyframe_only = true;
      return out;
    }
  }

  if (tol.before == std::chrono::nanoseconds::max()) {
    out.keyframe_only = true;
    return out;
  }

  out.tolerance_before = tol.before;
  out.tolerance_after = tol.after;
  return out;
}

std::vector<MediaBatchGroup> build_media_batch_groups(
    const std::vector<std::chrono::nanoseconds>& timestamps, std::chrono::nanoseconds duration,
    GrabTolerance tol, const core::KeyframeIndex* keyframes) {
  struct Entry {
    std::chrono::nanoseconds clamped{0};
    ResolvedGrabTarget resolved{};
    std::size_t index = 0;
  };
  std::vector<Entry> entries;
  entries.reserve(timestamps.size());

  const bool has_duration = duration > std::chrono::nanoseconds::zero();
  const std::chrono::nanoseconds max_valid =
      has_duration ? (duration - std::chrono::nanoseconds{1}) : std::chrono::nanoseconds::zero();

  for (std::size_t i = 0; i < timestamps.size(); ++i) {
    std::chrono::nanoseconds clamped =
        timestamps[i] < std::chrono::nanoseconds::zero() ? std::chrono::nanoseconds::zero()
                                                         : timestamps[i];
    if (has_duration && clamped >= duration) {
      clamped = max_valid;
    }
    entries.push_back(Entry{clamped, resolve_grab_target(clamped, tol, keyframes, duration), i});
  }

  std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
    if (a.resolved.decode_pts != b.resolved.decode_pts) {
      return a.resolved.decode_pts < b.resolved.decode_pts;
    }
    if (a.resolved.keyframe_only != b.resolved.keyframe_only) {
      return a.resolved.keyframe_only && !b.resolved.keyframe_only;
    }
    if (a.clamped != b.clamped) {
      return a.clamped < b.clamped;
    }
    return a.index < b.index;
  });

  std::vector<MediaBatchGroup> groups;
  groups.reserve(entries.size());
  for (const Entry& e : entries) {
    const bool can_merge =
        !groups.empty() &&
        ((e.resolved.keyframe_only && groups.back().target.keyframe_only &&
          e.resolved.decode_pts == groups.back().target.decode_pts) ||
         (!e.resolved.keyframe_only && !groups.back().target.keyframe_only &&
          e.clamped == groups.back().effective_pts));
    if (can_merge) {
      groups.back().requests.push_back(GrabRequestSlot{e.index, timestamps[e.index]});
    } else {
      MediaBatchGroup g;
      g.effective_pts = e.clamped;
      g.target = e.resolved;
      g.requests.push_back(GrabRequestSlot{e.index, timestamps[e.index]});
      groups.push_back(std::move(g));
    }
  }
  return groups;
}

std::vector<std::chrono::nanoseconds> filter_keyframe_timestamps(
    const core::KeyframeIndex* index, const KeyframeFilterOptions& filter) {
  std::vector<std::chrono::nanoseconds> out;
  if (filter.start < std::chrono::nanoseconds::zero() ||
      filter.min_interval < std::chrono::nanoseconds::zero()) {
    return out;
  }
  if (filter.end > std::chrono::nanoseconds::zero() && filter.end <= filter.start) {
    return out;
  }
  if (index == nullptr || index->empty()) {
    return out;
  }
  const std::chrono::nanoseconds shift = estimate_keyframe_dts_to_pts_shift(index);
  std::optional<std::chrono::nanoseconds> last_emitted;
  for (const core::Keyframe& kf : index->entries()) {
    if (filter.max_frames > 0 && out.size() >= filter.max_frames) {
      break;
    }
    const std::chrono::nanoseconds kf_pts =
        std::max(std::chrono::nanoseconds::zero(), kf.pts + shift);
    if (kf_pts < filter.start) {
      continue;
    }
    if (filter.end > std::chrono::nanoseconds::zero() && kf_pts >= filter.end) {
      break;
    }
    if (last_emitted.has_value() && (kf_pts - *last_emitted) < filter.min_interval) {
      continue;
    }
    out.push_back(kf_pts);
    last_emitted = kf_pts;
  }
  return out;
}

}  // namespace yacut::editor::detail
