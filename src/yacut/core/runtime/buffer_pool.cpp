// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/runtime/buffer_pool.hpp"

#include <atomic>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <new>
#include <utility>

namespace yacut::core {

namespace detail {

// 池内槽位：一次真实创建对应一个槽位，复用时整体复用（含载荷）。
// owner 仅在借出态（live）非空，归还至空闲链表前必须置空，杜绝 PoolState <-> BufferSlot 循环引用。
struct BufferSlot {
  std::shared_ptr<PoolState> owner;
  std::atomic<std::uint32_t> refs{0};
  void* payload = nullptr;
  std::size_t payload_size = 0;
  BufferSlot* next = nullptr;  // 空闲态时串入池的 free list
};

struct PoolState {
  BufferTraits traits;
  std::size_t max_retained = 0;

  mutable std::mutex mutex;
  BufferSlot* free_head = nullptr;  // 空闲槽位单链表
  std::size_t retained = 0;
  bool closed = false;

  std::size_t acquired = 0;
  std::size_t fabricated = 0;
  std::size_t recycled = 0;
  std::size_t destroyed = 0;
  std::size_t live = 0;

  PoolState(BufferTraits t, std::size_t max_ret) noexcept
      : traits(std::move(t)), max_retained(max_ret) {}

  ~PoolState() {
    destroy_free_list(free_head);
    free_head = nullptr;
    retained = 0;
  }

  void destroy_slot(BufferSlot* slot) noexcept {
    if (slot == nullptr) {
      return;
    }
    if (slot->payload != nullptr && traits.destroy) {
      traits.destroy(slot->payload);
      slot->payload = nullptr;
    }
    delete slot;
  }

  void destroy_free_list(BufferSlot* head) noexcept {
    while (head != nullptr) {
      BufferSlot* next = head->next;
      head->next = nullptr;
      destroy_slot(head);
      head = next;
    }
  }

  void clear_retained() noexcept {
    BufferSlot* to_destroy = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex);
      to_destroy = std::exchange(free_head, nullptr);
      retained = 0;
    }
    // 锁外销毁空闲槽位，避免 traits.destroy 触发嵌套回调死锁。
    destroy_free_list(to_destroy);
  }

  void close() noexcept {
    BufferSlot* to_destroy = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex);
      closed = true;
      to_destroy = std::exchange(free_head, nullptr);
      retained = 0;
    }
    // 锁外销毁空闲槽位，避免 traits.destroy 触发嵌套回调死锁。
    destroy_free_list(to_destroy);
  }

  // 引用归零后的唯一归还入口；可从任意线程调用。
  void release(BufferSlot& slot) noexcept {
    // 归还前在锁外清理载荷持有的上游引用，防止空闲槽位滞留内存或反向钉住上游帧池。
    if (slot.payload != nullptr && traits.reset) {
      traits.reset(slot.payload);
    }

    bool retained_in_pool = false;
    {
      std::lock_guard<std::mutex> lock(mutex);
      ++recycled;
      --live;
      if (!closed && retained < max_retained) {
        slot.next = free_head;
        free_head = &slot;
        ++retained;
        retained_in_pool = true;
      } else {
        ++destroyed;
      }
    }

    if (!retained_in_pool) {
      // 超出保留上限或所属池已析构：真实销毁载荷与槽位，内存峰值有界且无泄漏。
      destroy_slot(&slot);
    }
  }
};

}  // namespace detail

namespace {

void* allocate_bytes_nothrow(std::size_t bytes) noexcept {
  if (bytes == 0) {
    bytes = 1;
  }
  return std::malloc(bytes);
}

}  // namespace

BufferTraits byte_buffer_traits(std::size_t bytes) {
  BufferTraits traits;
  traits.payload_size = bytes;
  traits.create = [bytes]() noexcept { return allocate_bytes_nothrow(bytes); };
  traits.destroy = [](void* memory) noexcept { std::free(memory); };
  return traits;
}

BufferHandle::BufferHandle(detail::BufferSlot* slot) noexcept : slot_(slot) {
  if (slot_ != nullptr) {
    // 取得一个新引用：空闲槽位 refs==0，抬到 1；与拷贝路径共用同一条加法路径。
    slot_->refs.fetch_add(1, std::memory_order_relaxed);
  }
}

BufferHandle::BufferHandle(const BufferHandle& other) noexcept : slot_(other.slot_) {
  if (slot_ != nullptr) {
    slot_->refs.fetch_add(1, std::memory_order_relaxed);
  }
}

BufferHandle& BufferHandle::operator=(const BufferHandle& other) noexcept {
  if (this != &other) {
    if (other.slot_ != nullptr) {
      other.slot_->refs.fetch_add(1, std::memory_order_relaxed);
    }
    release_current();
    slot_ = other.slot_;
  }
  return *this;
}

BufferHandle::BufferHandle(BufferHandle&& other) noexcept
    : slot_(std::exchange(other.slot_, nullptr)) {}

BufferHandle& BufferHandle::operator=(BufferHandle&& other) noexcept {
  if (this != &other) {
    release_current();
    slot_ = std::exchange(other.slot_, nullptr);
  }
  return *this;
}

BufferHandle::~BufferHandle() noexcept {
  release_current();
}

void* BufferHandle::data() const noexcept {
  return slot_ != nullptr ? slot_->payload : nullptr;
}

std::size_t BufferHandle::size() const noexcept {
  return slot_ != nullptr ? slot_->payload_size : 0;
}

void BufferHandle::reset() noexcept {
  release_current();
}

void BufferHandle::release_current() noexcept {
  detail::BufferSlot* slot = std::exchange(slot_, nullptr);
  if (slot == nullptr) {
    return;
  }
  // acq_rel：释放侧保证先前的载荷写入对下一个复用者可见。
  if (slot->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    // 先把 owner 转移至栈局部变量，确保 release 及 delete slot 期间 PoolState 存活，
    // 且归还到 free_head 的空闲槽位不再持有 shared_ptr，杜绝循环引用。
    std::shared_ptr<detail::PoolState> owner = std::move(slot->owner);
    if (owner != nullptr) {
      owner->release(*slot);
    } else {
      delete slot;
    }
  }
}

FrameBufferPool::FrameBufferPool(BufferTraits traits, std::size_t max_retained)
    : state_(std::make_shared<detail::PoolState>(std::move(traits), max_retained)) {}

FrameBufferPool::~FrameBufferPool() {
  if (state_ != nullptr) {
    state_->close();
  }
}

BufferHandle FrameBufferPool::acquire() {
  if (state_ == nullptr) {
    return BufferHandle();
  }

  detail::BufferSlot* slot = nullptr;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    ++state_->acquired;
    if (state_->closed) {
      return BufferHandle();
    }
    if (state_->free_head != nullptr) {
      slot = state_->free_head;
      state_->free_head = slot->next;
      slot->next = nullptr;
      --state_->retained;
      ++state_->live;
    }
  }

  if (slot != nullptr) {
    // 命中池：零堆分配。释放侧 fetch_sub==1 已保证此槽位无其他引用（refs==0），
    // 由句柄构造抬回 1。锁序保证载荷写入对复用者可见。
    slot->owner = state_;
    return BufferHandle(slot);
  }

  // 未命中：真实创建载荷与槽位（慢路径），失败按契约返回无效句柄而非抛 std::bad_alloc。
  void* payload = state_->traits.create ? state_->traits.create() : nullptr;
  if (payload == nullptr) {
    return BufferHandle();
  }

  auto* new_slot = new (std::nothrow) detail::BufferSlot{};
  if (new_slot == nullptr) {
    if (state_->traits.destroy) {
      state_->traits.destroy(payload);
    }
    return BufferHandle();
  }

  new_slot->owner = state_;
  new_slot->payload = payload;
  new_slot->payload_size = state_->traits.payload_size;

  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    ++state_->fabricated;
    ++state_->live;
  }
  return BufferHandle(new_slot);
}

void FrameBufferPool::clear_retained() noexcept {
  if (state_ != nullptr) {
    state_->clear_retained();
  }
}

std::size_t FrameBufferPool::retained_count() const noexcept {
  if (state_ == nullptr) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->retained;
}

std::size_t FrameBufferPool::live_count() const noexcept {
  if (state_ == nullptr) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->live;
}

std::size_t FrameBufferPool::acquired_count() const noexcept {
  if (state_ == nullptr) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->acquired;
}

std::size_t FrameBufferPool::fabricated_count() const noexcept {
  if (state_ == nullptr) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->fabricated;
}

std::size_t FrameBufferPool::recycled_count() const noexcept {
  if (state_ == nullptr) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->recycled;
}

std::size_t FrameBufferPool::destroyed_count() const noexcept {
  if (state_ == nullptr) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->destroyed;
}

}  // namespace yacut::core
