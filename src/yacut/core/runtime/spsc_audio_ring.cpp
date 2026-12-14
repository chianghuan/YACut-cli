// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/runtime/spsc_audio_ring.hpp"

#include <algorithm>
#include <cstring>
#include <thread>

namespace yacut::core {
namespace {

// 无锁在途活跃守卫：配对 Dekker seq_cst 屏障，确保控制面 reset() 等待在途读写退出后才清零指针，
// 实时音频回调线程全程无锁、无阻塞、无分配。
struct ActiveScope {
  explicit ActiveScope(std::atomic<std::uint32_t>& counter) noexcept : counter_(counter) {
    counter_.fetch_add(1, std::memory_order_seq_cst);
  }
  ~ActiveScope() { counter_.fetch_sub(1, std::memory_order_release); }

  ActiveScope(const ActiveScope&) = delete;
  ActiveScope& operator=(const ActiveScope&) = delete;

 private:
  std::atomic<std::uint32_t>& counter_;
};

}  // namespace

SpscAudioRingBuffer::SpscAudioRingBuffer(std::size_t capacity_frames, std::uint32_t channel_count)
    : capacity_frames_(capacity_frames > 0 ? capacity_frames : 1),
      channel_count_(channel_count > 0 ? channel_count : 1),
      storage_(capacity_frames_ * static_cast<std::size_t>(channel_count_), 0.0F) {}

std::size_t SpscAudioRingBuffer::readable_frames() const noexcept {
  if (resetting_.load(std::memory_order_acquire)) {
    return 0;
  }
  const std::uint64_t w = write_pos_.load(std::memory_order_acquire);
  const std::uint64_t r = read_pos_.load(std::memory_order_acquire);
  return w > r ? static_cast<std::size_t>(w - r) : 0;
}

std::size_t SpscAudioRingBuffer::writable_frames() const noexcept {
  if (resetting_.load(std::memory_order_acquire)) {
    return 0;
  }
  const std::size_t used = readable_frames();
  return used < capacity_frames_ ? (capacity_frames_ - used) : 0;
}

std::size_t SpscAudioRingBuffer::write(std::span<const float> interleaved_in,
                                       std::uint64_t epoch) noexcept {
  const ActiveScope writer_guard(active_writers_);
  if (resetting_.load(std::memory_order_seq_cst) ||
      epoch != epoch_.load(std::memory_order_acquire)) {
    return 0;
  }

  const std::size_t channels = static_cast<std::size_t>(channel_count_);
  const std::size_t in_frames = interleaved_in.size() / channels;
  if (in_frames == 0) {
    return 0;
  }

  const std::uint64_t w = write_pos_.load(std::memory_order_relaxed);
  const std::uint64_t r = read_pos_.load(std::memory_order_acquire);
  const std::size_t used = w > r ? static_cast<std::size_t>(w - r) : 0;
  const std::size_t free_frames = used < capacity_frames_ ? (capacity_frames_ - used) : 0;
  const std::size_t to_write = std::min(in_frames, free_frames);
  if (to_write == 0) {
    return 0;
  }

  const std::size_t offset = static_cast<std::size_t>(w % capacity_frames_);
  const std::size_t first = std::min(to_write, capacity_frames_ - offset);
  const std::size_t second = to_write - first;

  std::memcpy(storage_.data() + offset * channels, interleaved_in.data(),
              first * channels * sizeof(float));
  if (second > 0) {
    std::memcpy(storage_.data(), interleaved_in.data() + first * channels,
                second * channels * sizeof(float));
  }

  // 若写过程中仅发生 set_epoch（未走 reset）则放弃提交旧代次样本；
  // reset() 会等待 active_writers_ 归零后再清零 write_pos_，不会出现旧值覆盖清零态。
  if (resetting_.load(std::memory_order_acquire) ||
      epoch != epoch_.load(std::memory_order_acquire)) {
    return 0;
  }
  write_pos_.store(w + to_write, std::memory_order_release);
  return to_write;
}

std::size_t SpscAudioRingBuffer::read_or_silence(std::span<float> interleaved_out) noexcept {
  callbacks_.fetch_add(1, std::memory_order_relaxed);
  const std::size_t channels = static_cast<std::size_t>(channel_count_);
  const std::size_t out_frames = interleaved_out.size() / channels;
  if (out_frames == 0) {
    return 0;
  }

  const ActiveScope reader_guard(active_readers_);
  if (resetting_.load(std::memory_order_seq_cst)) {
    std::fill(interleaved_out.begin(), interleaved_out.end(), 0.0F);
    return 0;
  }

  const std::uint64_t r = read_pos_.load(std::memory_order_relaxed);
  const std::uint64_t w = write_pos_.load(std::memory_order_acquire);
  const std::size_t avail = w > r ? static_cast<std::size_t>(w - r) : 0;
  const std::size_t to_read = std::min(out_frames, avail);

  if (to_read > 0) {
    const std::size_t offset = static_cast<std::size_t>(r % capacity_frames_);
    const std::size_t first = std::min(to_read, capacity_frames_ - offset);
    const std::size_t second = to_read - first;

    std::memcpy(interleaved_out.data(), storage_.data() + offset * channels,
                first * channels * sizeof(float));
    if (second > 0) {
      std::memcpy(interleaved_out.data() + first * channels, storage_.data(),
                  second * channels * sizeof(float));
    }
    read_pos_.store(r + to_read, std::memory_order_release);
    played_frames_.fetch_add(to_read, std::memory_order_release);
  }

  if (to_read < out_frames) {
    std::fill(interleaved_out.begin() + static_cast<std::ptrdiff_t>(to_read * channels),
              interleaved_out.end(), 0.0F);
    underruns_.fetch_add(1, std::memory_order_relaxed);
  }
  return to_read;
}

void SpscAudioRingBuffer::set_epoch(std::uint64_t epoch) noexcept {
  epoch_.store(epoch, std::memory_order_release);
}

void SpscAudioRingBuffer::reset(std::uint64_t epoch) noexcept {
  resetting_.store(true, std::memory_order_seq_cst);
  epoch_.store(epoch, std::memory_order_release);
  // 等待在途的单次读写拷贝退出，确保清零后不会被旧线程把历史高位 read_pos_/write_pos_ 写回。
  while (active_readers_.load(std::memory_order_seq_cst) > 0 ||
         active_writers_.load(std::memory_order_seq_cst) > 0) {
    std::this_thread::yield();
  }
  write_pos_.store(0, std::memory_order_release);
  read_pos_.store(0, std::memory_order_release);
  played_frames_.store(0, std::memory_order_release);
  resetting_.store(false, std::memory_order_release);
}

}  // namespace yacut::core
