// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 条目数 + 近似字节数双预算有界 LRU 缓存（非线程安全，由调用方持锁保护）。
// 所有淘汰或清空的 Value 统一移入调用方提供的 evicted 容器，便于在释放锁后再析构重资源（如 FrameRef）。

#include <algorithm>
#include <cstddef>
#include <functional>
#include <list>
#include <unordered_map>
#include <utility>
#include <vector>

namespace yacut::core {

template <typename Key, typename Value, typename Hash = std::hash<Key>>
class BoundedLruCache {
 public:
  BoundedLruCache(std::size_t max_entries, std::size_t max_bytes) noexcept
      : max_entries_(std::max<std::size_t>(1U, max_entries)), max_bytes_(max_bytes) {}

  Value* find(const Key& key) {
    const auto it = index_.find(key);
    if (it == index_.end()) {
      return nullptr;
    }
    lru_.splice(lru_.begin(), lru_, it->second);
    return &it->second->value;
  }

  void put(Key key, Value value, std::size_t approx_bytes, std::vector<Value>& evicted) {
    if (const auto it = index_.find(key); it != index_.end()) {
      bytes_ -= it->second->approx_bytes;
      evicted.push_back(std::move(it->second->value));
      it->second->value = std::move(value);
      it->second->approx_bytes = approx_bytes;
      bytes_ += approx_bytes;
      lru_.splice(lru_.begin(), lru_, it->second);
    } else {
      lru_.push_front(Entry{std::move(key), std::move(value), approx_bytes});
      index_.emplace(lru_.front().key, lru_.begin());
      bytes_ += approx_bytes;
    }
    evict_overflow(evicted);
  }

  void set_budget(std::size_t max_entries, std::size_t max_bytes,
                  std::vector<Value>& evicted) noexcept {
    max_entries_ = std::max<std::size_t>(1U, max_entries);
    max_bytes_ = max_bytes;
    evict_overflow(evicted);
  }

  void clear(std::vector<Value>& evicted) noexcept {
    evicted.reserve(evicted.size() + lru_.size());
    for (auto& entry : lru_) {
      evicted.push_back(std::move(entry.value));
    }
    index_.clear();
    lru_.clear();
    bytes_ = 0;
  }

  std::size_t size() const noexcept { return lru_.size(); }
  std::size_t bytes() const noexcept { return bytes_; }

 private:
  struct Entry {
    Key key;
    Value value;
    std::size_t approx_bytes = 0;
  };

  void evict_overflow(std::vector<Value>& evicted) noexcept {
    const std::size_t limit = std::max<std::size_t>(1U, max_entries_);
    while (lru_.size() > limit || (bytes_ > max_bytes_ && lru_.size() > 1U)) {
      Entry& tail = lru_.back();
      bytes_ -= tail.approx_bytes;
      evicted.push_back(std::move(tail.value));
      index_.erase(tail.key);
      lru_.pop_back();
    }
  }

  std::list<Entry> lru_;
  std::unordered_map<Key, typename std::list<Entry>::iterator, Hash> index_;
  std::size_t bytes_ = 0;
  std::size_t max_entries_ = 1;
  std::size_t max_bytes_ = 0;
};

}  // namespace yacut::core
