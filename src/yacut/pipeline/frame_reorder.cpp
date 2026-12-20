// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/pipeline/frame_reorder.hpp"

#include <utility>

namespace yacut::pipeline {

FrameReorderBuffer::Budget reorder_budget_for_resolution(std::uint32_t width, std::uint32_t height,
                                                         core::MemoryProfile profile) noexcept {
  constexpr std::uint64_t k720p = 1280ull * 720ull;
  constexpr std::uint64_t k1080p = 1920ull * 1080ull;
  constexpr std::uint64_t k1440p = 2560ull * 1440ull;
  constexpr std::uint64_t k4k = 3840ull * 2160ull;
  constexpr std::size_t kMb = std::size_t{1024} * 1024U;

  // 桌面端按「单帧字节 × 约 20 帧」给足倒放窗口（4K60 很常见，窗口太短会频繁重解）；
  // 移动端整体保守一档。8K 单帧近 50MB，512MB 可保住 10 帧。
  constexpr std::size_t kDesktopMb[] = {32U, 64U, 128U, 256U, 512U};
  constexpr std::size_t kMobileMb[] = {32U, 48U, 64U, 64U, 96U};

  const std::uint64_t pixels = static_cast<std::uint64_t>(width) * height;
  std::size_t tier = 0;
  if (pixels > k4k) {
    tier = 4;
  } else if (pixels > k1440p) {
    tier = 3;
  } else if (pixels > k1080p) {
    tier = 2;
  } else if (pixels > k720p) {
    tier = 1;
  }

  FrameReorderBuffer::Budget budget;
  budget.max_bytes =
      (profile == core::MemoryProfile::desktop ? kDesktopMb[tier] : kMobileMb[tier]) * kMb;
  return budget;
}

bool FrameReorderBuffer::over_budget() const noexcept {
  const bool over_frames = budget_.max_frames > 0 && frames_.size() > budget_.max_frames;
  const bool over_bytes = budget_.max_bytes > 0 && cached_bytes_ > budget_.max_bytes;
  return over_frames || over_bytes;
}

void FrameReorderBuffer::enforce_budget() noexcept {
  // 至少保留 2 帧（1 帧候选 + 1 帧安全点），确保极端小预算下解码仍能正常出帧前进。
  constexpr std::size_t kMinRetainedFrames = 2;
  while (frames_.size() > kMinRetainedFrames && over_budget()) {
    const hal::DecodedFrame& oldest = frames_.front();
    const std::size_t bytes = oldest.frame.size();
    cached_bytes_ = cached_bytes_ >= bytes ? (cached_bytes_ - bytes) : 0;
    if (!evicted_max_pts_.has_value() || oldest.pts > *evicted_max_pts_) {
      evicted_max_pts_ = oldest.pts;
    }
    frames_.erase(frames_.begin());
  }
}

void FrameReorderBuffer::push(hal::DecodedFrame frame) {
  // 已作为「当前帧」保留的重复时间戳同样丢弃，避免同一帧进两次缓冲。
  if (held_.has_value() && held_->pts == frame.pts) {
    return;
  }
  const std::size_t bytes = frame.frame.size();
  for (auto it = frames_.begin(); it != frames_.end(); ++it) {
    if (it->pts == frame.pts) {
      // 重复时间戳：保留先到的帧，后到的丢弃，避免输出不确定。
      return;
    }
    if (frame.pts < it->pts) {
      frames_.insert(it, std::move(frame));
      cached_bytes_ += bytes;
      enforce_budget();
      return;
    }
  }
  frames_.push_back(std::move(frame));
  cached_bytes_ += bytes;
  enforce_budget();
}

void FrameReorderBuffer::prune_forward(std::chrono::nanoseconds target) noexcept {
  auto after = std::upper_bound(
      frames_.begin(), frames_.end(), target,
      [](std::chrono::nanoseconds value, const hal::DecodedFrame& frame) {
        return value < frame.pts;
      });
  if (std::distance(frames_.begin(), after) <= 1) {
    return;
  }
  auto erase_end = after - 1;
  for (auto it = frames_.begin(); it != erase_end; ++it) {
    const std::size_t bytes = it->frame.size();
    cached_bytes_ = cached_bytes_ >= bytes ? (cached_bytes_ - bytes) : 0;
  }
  frames_.erase(frames_.begin(), erase_end);
}

std::optional<hal::DecodedFrame> FrameReorderBuffer::take_for(
    std::chrono::nanoseconds target, std::chrono::nanoseconds tolerance, Direction direction,
    bool hold, bool allow_held, bool prune_on_take) {
  // 安全点：流结束，或已解出的最大 pts 已达 target（解码器按呈现顺序输出），
  // 或保留帧本身已越过 target。容差只影响候选帧的选取，不降低安全点。
  const bool safe = end_of_stream_ || (!frames_.empty() && frames_.back().pts >= target) ||
                    (held_.has_value() && held_->pts >= target);
  if (!safe) {
    return std::nullopt;
  }

  const auto after = std::upper_bound(
      frames_.begin(), frames_.end(), target + tolerance,
      [](std::chrono::nanoseconds value, const hal::DecodedFrame& frame) {
        return value < frame.pts;
      });

  // frames_ 中 pts <= target + tolerance 的最大者。
  bool found = false;
  hal::DecodedFrame best;
  if (after != frames_.begin()) {
    best = *(after - 1);
    found = true;
  }

  // held_ 也参与竞争：取两者中更接近 target 的（pts 更大）。
  // 当 frames_ 有候选时 held_ 总是可以竞争（它更准就赢）；
  // 当 frames_ 没有候选时 held_ 的可用性取决于 allow_held（探测门槛）。
  if (hold && held_.has_value() && held_->pts <= target + tolerance) {
    if (found) {
      if (held_->pts > best.pts) {
        best = *held_;
      }
    } else if (allow_held) {
      best = *held_;
      found = true;
    }
  }

  if (!found) {
    return std::nullopt;
  }

  // 按最终选中帧的 pts 清理 frames_，不管它来自 frames_ 还是 held_。
  // scrub 拖动时（prune_on_take=false）保留预算内双向窗口，支持同 GOP 内往复拖动直接查表命中。
  if (prune_on_take) {
    if (direction == Direction::forward) {
      // 正放：清掉 pts <= best.pts 的帧（选中帧之前，未来不会再用到）。
      auto erase_end = std::upper_bound(
          frames_.begin(), frames_.end(), best.pts,
          [](std::chrono::nanoseconds value, const hal::DecodedFrame& frame) {
            return value < frame.pts;
          });
      for (auto it = frames_.begin(); it != erase_end; ++it) {
        const std::size_t bytes = it->frame.size();
        cached_bytes_ = cached_bytes_ >= bytes ? (cached_bytes_ - bytes) : 0;
      }
      frames_.erase(frames_.begin(), erase_end);
    } else {
      // 倒放：清掉 pts >= best.pts 的帧（选中帧之后，未来不会再用到）。
      auto erase_begin = std::lower_bound(
          frames_.begin(), frames_.end(), best.pts,
          [](const hal::DecodedFrame& frame, std::chrono::nanoseconds value) {
            return frame.pts < value;
          });
      for (auto it = erase_begin; it != frames_.end(); ++it) {
        const std::size_t bytes = it->frame.size();
        cached_bytes_ = cached_bytes_ >= bytes ? (cached_bytes_ - bytes) : 0;
      }
      frames_.erase(erase_begin, frames_.end());
    }
  }
  if (hold) {
    held_ = best;
  } else {
    held_.reset();
  }
  return best;
}

}  // namespace yacut::pipeline
