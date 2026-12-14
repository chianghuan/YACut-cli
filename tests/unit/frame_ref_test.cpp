// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <atomic>
#include <limits>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/core/runtime/frame_ref.hpp"
#include "support/test_framework.hpp"

namespace {

using yacut::core::BufferHandle;
using yacut::core::BufferTraits;
using yacut::core::FrameBufferPool;
using yacut::core::FrameRef;
using yacut::core::byte_buffer_traits;

// 计数型工厂：跟踪真实创建/销毁次数，用于验证池的复用与上限销毁。
struct CountedTraits {
  BufferTraits traits;
  std::atomic<int> created{0};
  std::atomic<int> destroyed{0};

  CountedTraits() {
    traits.create = [this] {
      created.fetch_add(1, std::memory_order_relaxed);
      return new int(0);
    };
    traits.destroy = [this](void* memory) {
      delete static_cast<int*>(memory);
      destroyed.fetch_add(1, std::memory_order_relaxed);
    };
    traits.payload_size = sizeof(int);
  }
};

TEST(FrameRef, ReleasedHandleReturnsBufferToPool) {
  CountedTraits counted;
  FrameBufferPool pool(counted.traits, 4);

  void* first_payload = nullptr;
  {
    BufferHandle handle = pool.acquire();
    ASSERT_TRUE(handle.valid());
    first_payload = handle.data();
    EXPECT_EQ(counted.created.load(), 1);
    EXPECT_EQ(pool.live_count(), static_cast<std::size_t>(1));
    EXPECT_EQ(pool.retained_count(), static_cast<std::size_t>(0));
  }
  // 最后一个引用释放：缓冲应归还池，且未真实销毁。
  EXPECT_EQ(pool.retained_count(), static_cast<std::size_t>(1));
  EXPECT_EQ(pool.live_count(), static_cast<std::size_t>(0));
  EXPECT_EQ(pool.recycled_count(), static_cast<std::size_t>(1));
  EXPECT_EQ(counted.destroyed.load(), 0);

  // 再次获取：复用同一缓冲，不再真实创建。
  {
    BufferHandle handle = pool.acquire();
    ASSERT_TRUE(handle.valid());
    EXPECT_EQ(handle.data(), first_payload);
    EXPECT_EQ(pool.fabricated_count(), static_cast<std::size_t>(1));
    EXPECT_EQ(pool.acquired_count(), static_cast<std::size_t>(2));
  }
  EXPECT_EQ(counted.created.load(), 1);
}

TEST(FrameRef, CopiedHandleKeepsBufferAliveUntilLastRelease) {
  CountedTraits counted;
  FrameBufferPool pool(counted.traits, 4);

  BufferHandle first = pool.acquire();
  BufferHandle second = first;  // 拷贝：引用计数 +1

  EXPECT_EQ(pool.live_count(), static_cast<std::size_t>(1));
  EXPECT_EQ(second.data(), first.data());

  first.reset();
  EXPECT_TRUE(second.valid());
  EXPECT_EQ(pool.retained_count(), static_cast<std::size_t>(0));  // 仍有引用，未归还
  EXPECT_EQ(pool.live_count(), static_cast<std::size_t>(1));

  second.reset();
  EXPECT_EQ(pool.retained_count(), static_cast<std::size_t>(1));  // 归零归还
  EXPECT_EQ(pool.recycled_count(), static_cast<std::size_t>(1));
}

TEST(FrameRef, MoveTransfersOwnershipWithoutExtraRefs) {
  CountedTraits counted;
  FrameBufferPool pool(counted.traits, 4);

  BufferHandle source = pool.acquire();
  void* payload = source.data();
  BufferHandle target = std::move(source);

  EXPECT_FALSE(source.valid());
  EXPECT_TRUE(target.valid());
  EXPECT_EQ(target.data(), payload);
  EXPECT_EQ(pool.live_count(), static_cast<std::size_t>(1));

  target = std::move(source);  // 移动赋值：先释放旧引用，再接管空句柄
  EXPECT_FALSE(target.valid());
  EXPECT_EQ(pool.live_count(), static_cast<std::size_t>(0));
  EXPECT_EQ(pool.retained_count(), static_cast<std::size_t>(1));
}

TEST(FrameRef, MaxRetainedDestroysExcessBuffers) {
  CountedTraits counted;
  FrameBufferPool pool(counted.traits, /*max_retained=*/1);

  std::vector<BufferHandle> handles;
  for (int i = 0; i < 3; ++i) {
    handles.push_back(pool.acquire());
  }
  EXPECT_EQ(pool.fabricated_count(), static_cast<std::size_t>(3));

  // 依次释放：第一个进入保留槽；其后每个都超出上限被真实销毁。
  handles.erase(handles.begin());
  EXPECT_EQ(pool.retained_count(), static_cast<std::size_t>(1));
  EXPECT_EQ(pool.destroyed_count(), static_cast<std::size_t>(0));

  handles.erase(handles.begin());
  EXPECT_EQ(pool.destroyed_count(), static_cast<std::size_t>(1));
  EXPECT_EQ(counted.destroyed.load(), 1);

  handles.clear();
  EXPECT_EQ(pool.retained_count(), static_cast<std::size_t>(1));
  EXPECT_EQ(pool.live_count(), static_cast<std::size_t>(0));
  EXPECT_EQ(pool.destroyed_count(), static_cast<std::size_t>(2));
  EXPECT_EQ(counted.destroyed.load(), 2);
}

TEST(FrameRef, FactoryFailureYieldsInvalidHandle) {
  BufferTraits failing;
  failing.create = [] { return static_cast<void*>(nullptr); };
  failing.destroy = [](void*) {};
  FrameBufferPool pool(failing, 4);

  BufferHandle handle = pool.acquire();
  EXPECT_FALSE(handle.valid());
  EXPECT_EQ(pool.acquired_count(), static_cast<std::size_t>(1));
  EXPECT_EQ(pool.fabricated_count(), static_cast<std::size_t>(0));
  EXPECT_EQ(pool.live_count(), static_cast<std::size_t>(0));
}

TEST(FrameRef, CrossThreadReleaseRecyclesBuffer) {
  // 帧常在创建它的执行器之外销毁（design D15）：跨线程释放必须能安全归还。
  CountedTraits counted;
  FrameBufferPool pool(counted.traits, 4);

  {
    BufferHandle handle = pool.acquire();
    std::thread releaser([&handle] { handle.reset(); });
    releaser.join();
  }

  EXPECT_EQ(pool.retained_count(), static_cast<std::size_t>(1));
  EXPECT_EQ(pool.recycled_count(), static_cast<std::size_t>(1));
  EXPECT_EQ(counted.destroyed.load(), 0);
}

TEST(FrameRef, ConcurrentAcquireReleaseStaysConsistent) {
  CountedTraits counted;
  FrameBufferPool pool(counted.traits, 4);

  constexpr int kThreads = 4;
  constexpr int kRounds = 200;
  std::vector<std::thread> workers;
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([&pool] {
      for (int i = 0; i < kRounds; ++i) {
        BufferHandle handle = pool.acquire();
        *handle.as<int>() = i;
        (void)handle.data();
      }
    });
  }
  for (auto& worker : workers) {
    worker.join();
  }

  EXPECT_EQ(pool.acquired_count(), static_cast<std::size_t>(kThreads * kRounds));
  EXPECT_EQ(pool.live_count(), static_cast<std::size_t>(0));
  EXPECT_EQ(pool.retained_count() + pool.destroyed_count(),
            pool.fabricated_count());
  // 池内保留的缓冲从未被销毁，销毁的都是超上限的。
  EXPECT_TRUE(pool.retained_count() <= static_cast<std::size_t>(4));
}

TEST(FrameRef, PublishesImmutablePayloadAndRecyclesViaFrameRef) {
  FrameBufferPool pool(byte_buffer_traits(sizeof(int)), 4);

  FrameRef published;
  EXPECT_FALSE(published.valid());
  EXPECT_EQ(published.payload(), nullptr);
  EXPECT_EQ(published.size(), static_cast<std::size_t>(0));

  {
    // 生产者：先拿可变句柄填充，再发布为 FrameRef。
    BufferHandle handle = pool.acquire();
    *handle.as<int>() = 42;

    FrameRef frame(std::move(handle));
    EXPECT_TRUE(frame.valid());
    EXPECT_EQ(frame.size(), sizeof(int));

    FrameRef view = frame;  // 下游拷贝共享同一载荷
    EXPECT_EQ(view.payload(), frame.payload());
    EXPECT_EQ(*view.as<int>(), 42);

    published = view;
  }

  // 生产者与中间副本都销毁后，published 仍持有载荷。
  EXPECT_TRUE(published.valid());
  EXPECT_EQ(*published.as<int>(), 42);
  EXPECT_EQ(pool.retained_count(), static_cast<std::size_t>(0));

  published.reset();
  EXPECT_FALSE(published.valid());
  EXPECT_EQ(pool.retained_count(), static_cast<std::size_t>(1));  // 归还帧池
  EXPECT_EQ(pool.recycled_count(), static_cast<std::size_t>(1));
}

TEST(FrameRef, ByteTraitsReportsSizeAndStoresBytes) {
  FrameBufferPool pool(byte_buffer_traits(64), 2);

  BufferHandle handle = pool.acquire();
  ASSERT_TRUE(handle.valid());
  EXPECT_EQ(handle.size(), static_cast<std::size_t>(64));

  auto* bytes = static_cast<unsigned char*>(handle.data());
  for (int i = 0; i < 64; ++i) {
    bytes[i] = static_cast<unsigned char>(i);
  }

  FrameRef frame(std::move(handle));
  const unsigned char* view = static_cast<const unsigned char*>(frame.payload());
  EXPECT_EQ(view[0], 0);
  EXPECT_EQ(view[63], 63);
}

TEST(FrameRef, HandleOutlivingPoolReleasesPayloadSafelyWithoutLeak) {
  CountedTraits counted;
  std::atomic<int> reset_calls{0};
  counted.traits.reset = [&reset_calls](void*) {
    reset_calls.fetch_add(1, std::memory_order_relaxed);
  };

  BufferHandle kept;
  {
    FrameBufferPool pool(counted.traits, 4);
    kept = pool.acquire();
    ASSERT_TRUE(kept.valid());
    *kept.as<int>() = 12345;

    BufferHandle returned = pool.acquire();
    ASSERT_TRUE(returned.valid());
    returned.reset();

    EXPECT_EQ(counted.created.load(), 2);
    EXPECT_EQ(pool.retained_count(), static_cast<std::size_t>(1));
    EXPECT_EQ(pool.live_count(), static_cast<std::size_t>(1));
  }

  // 池已析构：空闲槽位必须已立即销毁，但在外借出的 kept 仍完整存活且可读。
  EXPECT_EQ(counted.destroyed.load(), 1);
  EXPECT_TRUE(kept.valid());
  EXPECT_EQ(kept.size(), sizeof(int));
  EXPECT_EQ(*kept.as<int>(), 12345);

  // 池析构后再释放最后一个句柄：无 UAF，且正确调用 reset 与 destroy，无泄漏。
  kept.reset();
  EXPECT_EQ(reset_calls.load(), 2);
  EXPECT_EQ(counted.destroyed.load(), 2);
}

TEST(FrameRef, PoolDestroyedConcurrentlyWithCrossThreadHandleRelease) {
  CountedTraits counted;
  constexpr int kRounds = 128;
  for (int r = 0; r < kRounds; ++r) {
    auto pool = std::make_unique<FrameBufferPool>(counted.traits, 4);
    std::vector<BufferHandle> handles;
    handles.reserve(4);
    for (int i = 0; i < 4; ++i) {
      BufferHandle h = pool->acquire();
      ASSERT_TRUE(h.valid());
      *h.as<int>() = r * 10 + i;
      handles.push_back(std::move(h));
    }

    std::thread releaser([released = std::move(handles)]() mutable { released.clear(); });
    pool.reset();
    releaser.join();
  }

  EXPECT_EQ(counted.created.load(), counted.destroyed.load());
}

TEST(FrameRef, ByteTraitsHandlesZeroAndOomWithoutThrowing) {
  {
    FrameBufferPool zero_pool(byte_buffer_traits(0), 1);
    BufferHandle handle = zero_pool.acquire();
    EXPECT_TRUE(handle.valid());
    EXPECT_EQ(handle.size(), static_cast<std::size_t>(0));
  }

  {
    const std::size_t impossible_bytes = std::numeric_limits<std::size_t>::max();
    FrameBufferPool oom_pool(byte_buffer_traits(impossible_bytes), 1);
    BufferHandle handle = oom_pool.acquire();
    EXPECT_FALSE(handle.valid());
    EXPECT_EQ(oom_pool.fabricated_count(), static_cast<std::size_t>(0));
    EXPECT_EQ(oom_pool.live_count(), static_cast<std::size_t>(0));
  }
}

}  // namespace
