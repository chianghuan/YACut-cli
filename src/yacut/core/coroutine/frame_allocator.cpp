// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/coroutine/frame_allocator.hpp"

#include <new>

namespace yacut::core {

namespace detail {

struct FramePoolState {
  struct SizeClass {
    mutable std::mutex mutex;
    void* blocks[CoroutineFramePool::kMaxRetainedPerClass]{};
    std::size_t count = 0;
    bool closed = false;
  };

  explicit FramePoolState(std::size_t max_blocks) noexcept : max_blocks_per_class(max_blocks) {}

  void add_ref() noexcept { refs.fetch_add(1, std::memory_order_relaxed); }

  void release_ref() noexcept {
    if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      delete this;
    }
  }

  void close() noexcept {
    for (SizeClass& size_class : classes) {
      void* to_free[CoroutineFramePool::kMaxRetainedPerClass]{};
      std::size_t free_count = 0;
      {
        std::lock_guard<std::mutex> lock(size_class.mutex);
        size_class.closed = true;
        free_count = size_class.count;
        for (std::size_t index = 0; index < free_count; ++index) {
          to_free[index] = size_class.blocks[index];
        }
        size_class.count = 0;
      }
      for (std::size_t index = 0; index < free_count; ++index) {
        ::operator delete(to_free[index]);
      }
    }
  }

  SizeClass classes[CoroutineFramePool::kClassCount];
  std::size_t max_blocks_per_class = CoroutineFramePool::kMaxRetainedPerClass;
  std::atomic<std::size_t> refs{1};
  std::atomic<std::size_t> heap_allocations{0};
  std::atomic<std::size_t> pooled_allocations{0};
};

}  // namespace detail

namespace {

// 每个块前面的内部头：记录来源 FramePoolState 与块大小；
// state 仅在借出态非空（持有 1 次引用计数），归还前必须置空并 release_ref，杜绝循环引用。
// 显式按默认 new 对齐，保证返回的协程帧地址（block + sizeof(BlockHeader)）始终满足默认对齐要求。
struct alignas(__STDCPP_DEFAULT_NEW_ALIGNMENT__) BlockHeader {
  detail::FramePoolState* state = nullptr;
  std::size_t block_size = 0;
};
static_assert(sizeof(BlockHeader) % __STDCPP_DEFAULT_NEW_ALIGNMENT__ == 0,
              "BlockHeader size must preserve default new alignment");

thread_local CoroutineFramePool* current_pool = nullptr;
std::atomic<std::size_t> g_live_coroutine_frames{0};

std::size_t round_up_block(std::size_t needed) noexcept {
  if (needed > CoroutineFramePool::kMaxBlockSize) {
    return needed;
  }
  std::size_t size = CoroutineFramePool::kMinBlockSize;
  while (size < needed) {
    size *= 2;
  }
  return size;
}

void return_block_to_state(detail::FramePoolState* state, void* block,
                           std::size_t block_size) noexcept {
  if (state == nullptr || block == nullptr) {
    ::operator delete(block);
    return;
  }
  if (block_size >= CoroutineFramePool::kMinBlockSize &&
      block_size <= CoroutineFramePool::kMaxBlockSize) {
    std::size_t index = 0;
    std::size_t size = CoroutineFramePool::kMinBlockSize;
    while (size < block_size) {
      size *= 2;
      ++index;
    }
    if (index < CoroutineFramePool::kClassCount) {
      auto& size_class = state->classes[index];
      std::lock_guard<std::mutex> lock(size_class.mutex);
      if (!size_class.closed && size_class.count < state->max_blocks_per_class) {
        size_class.blocks[size_class.count] = block;
        ++size_class.count;
        return;
      }
    }
  }
  ::operator delete(block);
}

}  // namespace

CoroutineFramePool::CoroutineFramePool(std::size_t max_blocks_per_class) noexcept
    : state_(new (std::nothrow) detail::FramePoolState(max_blocks_per_class < kMaxRetainedPerClass
                                                           ? max_blocks_per_class
                                                           : kMaxRetainedPerClass)) {}

CoroutineFramePool::~CoroutineFramePool() {
  if (state_ != nullptr) {
    state_->close();
    state_->release_ref();
    state_ = nullptr;
  }
}

std::size_t CoroutineFramePool::class_index(std::size_t block_size) noexcept {
  if (block_size < kMinBlockSize || block_size > kMaxBlockSize) {
    return kClassCount;
  }
  std::size_t index = 0;
  std::size_t size = kMinBlockSize;
  while (size < block_size) {
    size *= 2;
    ++index;
  }
  return index < kClassCount ? index : kClassCount;
}

void* CoroutineFramePool::allocate(std::size_t frame_size) {
  const std::size_t needed = sizeof(BlockHeader) + frame_size;
  if (state_ == nullptr) {
    void* block = ::operator new(needed);
    auto* header = static_cast<BlockHeader*>(block);
    header->state = nullptr;
    header->block_size = needed;
    return static_cast<char*>(block) + sizeof(BlockHeader);
  }
  const std::size_t block_size = round_up_block(needed);
  const std::size_t index = class_index(block_size);

  void* block = nullptr;
  if (index < kClassCount) {
    auto& size_class = state_->classes[index];
    std::lock_guard<std::mutex> lock(size_class.mutex);
    if (!size_class.closed && size_class.count > 0) {
      --size_class.count;
      block = size_class.blocks[size_class.count];
    }
  }

  if (block != nullptr) {
    state_->pooled_allocations.fetch_add(1, std::memory_order_relaxed);
  } else {
    block = ::operator new(block_size);
    state_->heap_allocations.fetch_add(1, std::memory_order_relaxed);
  }

  state_->add_ref();
  auto* header = static_cast<BlockHeader*>(block);
  header->state = state_;
  header->block_size = block_size;
  return static_cast<char*>(block) + sizeof(BlockHeader);
}

std::size_t CoroutineFramePool::heap_allocation_count() const noexcept {
  return state_ != nullptr ? state_->heap_allocations.load(std::memory_order_relaxed) : 0;
}

std::size_t CoroutineFramePool::pooled_allocation_count() const noexcept {
  return state_ != nullptr ? state_->pooled_allocations.load(std::memory_order_relaxed) : 0;
}

std::size_t CoroutineFramePool::retained_block_count() const {
  if (state_ == nullptr) {
    return 0;
  }
  std::size_t total = 0;
  for (const auto& size_class : state_->classes) {
    std::lock_guard<std::mutex> lock(size_class.mutex);
    total += size_class.count;
  }
  return total;
}

FramePoolScope::FramePoolScope(CoroutineFramePool& pool) noexcept : previous_(current_pool) {
  current_pool = &pool;
}

FramePoolScope::~FramePoolScope() {
  current_pool = previous_;
}

namespace detail {

void* allocate_coroutine_frame(std::size_t frame_size) {
  void* frame = nullptr;
  if (CoroutineFramePool* pool = current_pool) {
    frame = pool->allocate(frame_size);
  } else {
    // 无池：仍然带头分配，释放路径统一。
    const std::size_t block_size = sizeof(BlockHeader) + frame_size;
    void* block = ::operator new(block_size);
    auto* header = static_cast<BlockHeader*>(block);
    header->state = nullptr;
    header->block_size = block_size;
    frame = static_cast<char*>(block) + sizeof(BlockHeader);
  }

  g_live_coroutine_frames.fetch_add(1, std::memory_order_relaxed);
  return frame;
}

void deallocate_coroutine_frame(void* frame) noexcept {
  if (frame == nullptr) {
    return;
  }
  g_live_coroutine_frames.fetch_sub(1, std::memory_order_relaxed);
  auto* block = static_cast<void*>(static_cast<char*>(frame) - sizeof(BlockHeader));
  auto* header = static_cast<BlockHeader*>(block);
  detail::FramePoolState* state = header->state;
  const std::size_t block_size = header->block_size;
  header->state = nullptr;
  if (state != nullptr) {
    return_block_to_state(state, block, block_size);
    state->release_ref();
    return;
  }
  ::operator delete(block);
}

std::size_t live_coroutine_frames() noexcept {
  return g_live_coroutine_frames.load(std::memory_order_relaxed);
}

}  // namespace detail

}  // namespace yacut::core
