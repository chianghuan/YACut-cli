// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <chrono>
#include <cstdint>
#include <memory>
#include <vector>

#include "yacut/core/runtime/epoch_source.hpp"
#include "yacut/core/runtime/render_plan.hpp"
#include "yacut/core/runtime/token_admission.hpp"
#include "yacut/pipeline/clip_session_manager.hpp"
#include "support/test_framework.hpp"

namespace {

using yacut::core::Clip;
using yacut::core::ClipId;
using yacut::core::SequenceSpec;
using yacut::core::SourceId;
using yacut::core::Status;
using yacut::core::Timeline;
using yacut::core::TrackId;
using yacut::pipeline::ClipPrewarmTarget;
using yacut::pipeline::ClipSessionManager;
using yacut::pipeline::ClipSessionManagerConfig;
using yacut::pipeline::ClipSessionState;
using yacut::pipeline::IClipDecodeSession;

std::chrono::nanoseconds ms(std::int64_t v) { return std::chrono::milliseconds(v); }

struct FakeCounters {
  ClipId created_clip = 0;
  SourceId source = 0;
  int open_calls = 0;
  int configure_calls = 0;
  int handoff_calls = 0;
  int close_calls = 0;
};

class FakeClipSession final : public IClipDecodeSession {
 public:
  explicit FakeClipSession(FakeCounters& c) : c_(c) {}
  Status open_container() override {
    ++c_.open_calls;
    return {};
  }
  Status configure_decoder() override {
    ++c_.configure_calls;
    return {};
  }
  void on_handoff_to_clip(ClipId) noexcept override { ++c_.handoff_calls; }
  void close() noexcept override { ++c_.close_calls; }

 private:
  FakeCounters& c_;
};

struct SessionRecorder {
  std::vector<std::unique_ptr<FakeCounters>> log;

  ClipSessionManager::SessionFactory factory() {
    return [this](ClipId clip_id, SourceId source_id) -> std::unique_ptr<IClipDecodeSession> {
      auto c = std::make_unique<FakeCounters>();
      c->created_clip = clip_id;
      c->source = source_id;
      FakeCounters& ref = *c;
      log.push_back(std::move(c));
      return std::make_unique<FakeClipSession>(ref);
    };
  }
};

}  // namespace

TEST(ClipSessionManager, SameSourceOverlapGetsTwoIndependentSessionsNoThrashing) {
  SessionRecorder rec;
  ClipSessionManagerConfig cfg;
  cfg.soft_max_decoders = 1;  // 故意压成 1 路验证交叠转场必发超发
  ClipSessionManager mgr(cfg, rec.factory());

  const auto now = ClipSessionManager::WallClock::now();
  // Clip 1 和 Clip 2 指向同一个 SourceId(77) 但同时活跃（同源交叠转场）：
  // 必须各自拿到独立解码会话，绝不复刻 Olive 的同源共享 seek thrashing 缺陷！
  auto g1 = mgr.acquire_active(ClipId{1}, SourceId{77}, now);
  auto g2 = mgr.acquire_active(ClipId{2}, SourceId{77}, now);
  ASSERT_TRUE(g1.has_value() && g2.has_value());
  EXPECT_NE(g1.value().get(), g2.value().get());
  EXPECT_EQ(rec.log.size(), std::size_t{2});
  EXPECT_EQ(mgr.stats().active_decoders, std::size_t{2});
  EXPECT_EQ(mgr.stats().same_source_handoffs, std::uint64_t{0});

  g1.value().release();
  EXPECT_EQ(mgr.state_of(ClipId{1}), ClipSessionState::cooldown);
  EXPECT_EQ(mgr.state_of(ClipId{2}), ClipSessionState::active);

  g2.value().release();
  EXPECT_EQ(mgr.state_of(ClipId{2}), ClipSessionState::cooldown);
  EXPECT_EQ(mgr.stats().active_decoders, std::size_t{0});
  EXPECT_EQ(mgr.stats().cooldown_decoders, std::size_t{2});
}

TEST(ClipSessionManager, SameSourceHardCutHandsOffCooldownSessionWithZeroReopen) {
  SessionRecorder rec;
  ClipSessionManagerConfig cfg;
  cfg.soft_max_decoders = 4;
  ClipSessionManager mgr(cfg, rec.factory());

  const auto t0 = ClipSessionManager::WallClock::now();
  IClipDecodeSession* raw_first = nullptr;
  {
    auto g1 = mgr.acquire_active(ClipId{1}, SourceId{55}, t0);
    ASSERT_TRUE(g1.has_value());
    raw_first = g1.value().get();
  }
  // Clip 1 播完离开进入 cooldown。
  EXPECT_EQ(mgr.state_of(ClipId{1}), ClipSessionState::cooldown);

  // 同源硬切到 Clip 2（同 SourceId 55）：应直接把 Clip 1 的热会话原地过户给 Clip 2，
  // 零重开、零重配！
  auto g2 = mgr.acquire_active(ClipId{2}, SourceId{55}, t0 + std::chrono::milliseconds(50));
  ASSERT_TRUE(g2.has_value());
  EXPECT_EQ(g2.value().get(), raw_first);
  EXPECT_EQ(rec.log.size(), std::size_t{1});
  EXPECT_EQ(rec.log[0]->open_calls, 1);
  EXPECT_EQ(rec.log[0]->configure_calls, 1);
  EXPECT_EQ(rec.log[0]->handoff_calls, 1);
  EXPECT_EQ(mgr.stats().same_source_handoffs, std::uint64_t{1});
  EXPECT_EQ(mgr.state_of(ClipId{1}), ClipSessionState::cold);
  EXPECT_EQ(mgr.state_of(ClipId{2}), ClipSessionState::active);
}

TEST(ClipSessionManager, OverlapTwoStagePrewarmL0ThenCommitWindowL1AndZeroRebuildActivate) {
  SessionRecorder rec;
  ClipSessionManagerConfig cfg;
  cfg.soft_max_decoders = 1;
  cfg.overlap_commit_window = std::chrono::milliseconds(400);
  ClipSessionManager mgr(cfg, rec.factory());

  const auto t0 = ClipSessionManager::WallClock::now();
  // 先占满 1 路 active。
  auto g_active = mgr.acquire_active(ClipId{1}, SourceId{10}, t0);
  ASSERT_TRUE(g_active.has_value());

  // 1. 远期窗口（dist = 1500ms > 400ms）：交叠转场只开 L0 容器，绝不占解码器防抖动浪费。
  ClipPrewarmTarget target{ClipId{2}, SourceId{20}, ms(1500), /*is_overlap_transition=*/true};
  mgr.sync_window(t0, ms(0), +1, {target}, /*keyframe_scrub_mode=*/false);
  EXPECT_EQ(mgr.state_of(ClipId{2}), ClipSessionState::warm_l0);
  EXPECT_EQ(mgr.stats().warm_l0_containers, std::size_t{1});
  EXPECT_EQ(mgr.stats().warm_l1_decoders, std::size_t{0});
  ASSERT_EQ(rec.log.size(), std::size_t{2});
  EXPECT_EQ(rec.log[1]->open_calls, 1);
  EXPECT_EQ(rec.log[1]->configure_calls, 0);

  // 2. 进入必达窗口（dist = 300ms <= 400ms）：原地保留已打开容器，升级到受保护 L1（允许超发）。
  mgr.sync_window(t0, ms(1200), +1, {target}, /*keyframe_scrub_mode=*/false);
  EXPECT_EQ(mgr.state_of(ClipId{2}), ClipSessionState::warm_l1);
  EXPECT_EQ(rec.log[1]->open_calls, 1);
  EXPECT_EQ(rec.log[1]->configure_calls, 1);

  // 3. 真正跨入转场激活：命中预热，零重开零重配！
  auto g2 = mgr.acquire_active(ClipId{2}, SourceId{20}, t0);
  ASSERT_TRUE(g2.has_value());
  EXPECT_EQ(rec.log[1]->open_calls, 1);
  EXPECT_EQ(rec.log[1]->configure_calls, 1);
  EXPECT_EQ(mgr.stats().prewarm_hits, std::uint64_t{1});
}

TEST(ClipSessionManager, SuppressesPrewarmDuringFastScrubAndEvictsByLruAndTtl) {
  SessionRecorder rec;
  ClipSessionManagerConfig cfg;
  cfg.soft_max_decoders = 2;
  cfg.cooldown_ttl = std::chrono::milliseconds(1000);
  ClipSessionManager mgr(cfg, rec.factory());

  const auto t0 = ClipSessionManager::WallClock::now();
  // 高速 keyframe Scrub：抑制投机预热，不得产生预热风暴。
  mgr.sync_window(t0, ms(0), +1,
                  {ClipPrewarmTarget{ClipId{10}, SourceId{100}, ms(500), false}},
                  /*keyframe_scrub_mode=*/true);
  EXPECT_EQ(mgr.state_of(ClipId{10}), ClipSessionState::cold);
  EXPECT_TRUE(rec.log.empty());

  // 正常打开 2 个会话进入 cooldown 后再开第 3 个：按 LRU 驱逐最老的 Clip 1。
  {
    auto g1 = mgr.acquire_active(ClipId{1}, SourceId{101}, t0);
    ASSERT_TRUE(g1.has_value());
  }
  {
    auto g2 = mgr.acquire_active(ClipId{2}, SourceId{102}, t0 + std::chrono::milliseconds(100));
    ASSERT_TRUE(g2.has_value());
  }
  // 刷新 Clip 2 使其比 Clip 1 更新。
  {
    auto g2_again = mgr.acquire_active(ClipId{2}, SourceId{102}, t0 + std::chrono::milliseconds(200));
    ASSERT_TRUE(g2_again.has_value());
  }
  auto g3 = mgr.acquire_active(ClipId{3}, SourceId{103}, t0 + std::chrono::milliseconds(300));
  ASSERT_TRUE(g3.has_value());
  EXPECT_EQ(mgr.state_of(ClipId{1}), ClipSessionState::cold);
  EXPECT_EQ(rec.log[0]->close_calls, 1);
  EXPECT_EQ(mgr.stats().evictions, std::uint64_t{1});
  g3.value().release();

  // 超过 cooldown_ttl（1000ms）后 gc_expired 自动回收所有空闲会话。
  const std::size_t closed = mgr.gc_expired(ClipSessionManager::WallClock::now() +
                                            std::chrono::milliseconds(2000));
  EXPECT_EQ(closed, std::size_t{2});
  EXPECT_EQ(mgr.stats().total_open_decoders(), std::size_t{0});
}

TEST(ClipSessionManager, DryRunRenderPlanFeedsPrewarmEndToEnd) {
  Timeline tl;
  Clip c1;
  c1.id = 1;
  c1.track = 0;
  c1.source = 101;
  c1.timeline_start = ms(0);
  c1.source_out = ms(3000);
  ASSERT_TRUE(tl.add_clip(c1).ok());

  Clip c2;
  c2.id = 2;
  c2.track = 1;
  c2.source = 202;
  c2.timeline_start = ms(4000);
  c2.source_out = ms(3000);
  ASSERT_TRUE(tl.add_clip(c2).ok());

  SequenceSpec spec;
  spec.timeline = &tl;

  SessionRecorder rec;
  ClipSessionManagerConfig cfg;
  cfg.soft_max_decoders = 4;
  ClipSessionManager mgr(cfg, rec.factory());

  // 模拟播放头在 2.5s：用 5 行 Dry-Run 代码在 2.5s + 2.0s = 4.5s 跑一次 build_render_plan，
  // 精准发现前方 Track 1 的 Clip 2 并提前推入 warm_l1！
  const auto future = yacut::core::build_render_plan(spec, ms(4500));
  std::vector<ClipPrewarmTarget> targets;
  for (const auto& dec : yacut::core::extract_decode_targets(future)) {
    targets.push_back(ClipPrewarmTarget{dec.clip_id, dec.source_id, ms(4000),
                                        dec.is_overlap_transition});
  }
  mgr.sync_window(ClipSessionManager::WallClock::now(), ms(2500), +1, targets, false);

  EXPECT_EQ(mgr.state_of(ClipId{1}), ClipSessionState::cold);
  EXPECT_EQ(mgr.state_of(ClipId{2}), ClipSessionState::warm_l1);
  EXPECT_EQ(mgr.stats().warm_l1_decoders, std::size_t{1});
}

TEST(ClipSessionManager, IdleCooldownCapProtectsActiveNowAndEvictsOldestIdle) {
  SessionRecorder rec;
  ClipSessionManagerConfig cfg;
  cfg.soft_max_decoders = 12;
  cfg.max_idle_cooldown_sessions = 1;
  cfg.cooldown_ttl = std::chrono::milliseconds(10000);
  ClipSessionManager mgr(cfg, rec.factory());

  const auto t0 = ClipSessionManager::WallClock::now();
  // 激活 3 个异源片段后释放进入 cooldown（模拟当前帧仅 Clip 3 在播，Clip 1/2 已离开播放头）。
  {
    auto g1 = mgr.acquire_active(ClipId{1}, SourceId{101}, t0);
    ASSERT_TRUE(g1.has_value());
  }
  {
    auto g2 = mgr.acquire_active(ClipId{2}, SourceId{102}, t0 + std::chrono::milliseconds(10));
    ASSERT_TRUE(g2.has_value());
  }
  {
    auto g3 = mgr.acquire_active(ClipId{3}, SourceId{103}, t0 + std::chrono::milliseconds(20));
    ASSERT_TRUE(g3.has_value());
  }
  EXPECT_EQ(mgr.stats().cooldown_decoders, std::size_t{3});

  // 传入 active_now_clips = {3}：Clip 3 受保护不计入闲置槽，
  // 其余 2 个闲置 cooldown（Clip 1 / Clip 2）超过 max_idle_cooldown_sessions=1，
  // 最老的 Clip 1 被立即回收，Clip 2（保留 1 个闲置备用槽）与 Clip 3（当前帧活跃）保留！
  mgr.sync_window(t0 + std::chrono::milliseconds(50), ms(5000), +1, {}, false, {ClipId{3}});
  EXPECT_EQ(mgr.state_of(ClipId{1}), ClipSessionState::cold);
  EXPECT_EQ(mgr.state_of(ClipId{2}), ClipSessionState::cooldown);
  EXPECT_EQ(mgr.state_of(ClipId{3}), ClipSessionState::cooldown);
  EXPECT_EQ(mgr.stats().cooldown_decoders, std::size_t{2});
}

TEST(ClipSessionManager, SyncWindowRespectsCancelViewAndDiscardsStaleSession) {
  yacut::core::EpochSource epochs;
  yacut::core::TokenAdmission admission(1);
  const std::uint64_t start_epoch = epochs.current();
  int opened = 0;
  int closed = 0;

  class CancellingSession final : public IClipDecodeSession {
   public:
    CancellingSession(yacut::core::EpochSource& ep, yacut::core::TokenAdmission& adm,
                      int& open_cnt, int& close_cnt)
        : ep_(ep), adm_(adm), open_cnt_(open_cnt), close_cnt_(close_cnt) {}
    Status open_container() override {
      ++open_cnt_;
      // 模拟打开容器期间发生 stop / 换草稿推进硬取消代次。
      static_cast<void>(ep_.seek(adm_));
      return {};
    }
    Status configure_decoder() override { return {}; }
    void close() noexcept override { ++close_cnt_; }

   private:
    yacut::core::EpochSource& ep_;
    yacut::core::TokenAdmission& adm_;
    int& open_cnt_;
    int& close_cnt_;
  };

  ClipSessionManagerConfig cfg;
  ClipSessionManager mgr(cfg, [&](ClipId, SourceId) -> std::unique_ptr<IClipDecodeSession> {
    return std::make_unique<CancellingSession>(epochs, admission, opened, closed);
  });

  ClipPrewarmTarget target{ClipId{1}, SourceId{10}, ms(500), false};
  mgr.sync_window(ClipSessionManager::WallClock::now(), ms(0), +1, {target}, false, {},
                  epochs.view(), start_epoch);

  // 打开中途被 CancelView 取消：新建会话必须被关闭丢弃，不得写入会话池。
  EXPECT_EQ(opened, 1);
  EXPECT_EQ(closed, 1);
  EXPECT_EQ(mgr.state_of(ClipId{1}), ClipSessionState::cold);
}

TEST(ClipSessionManager, AcquireActiveAndRetainMatchingPreventDraftSwapStaleReuse) {
  std::vector<std::unique_ptr<FakeCounters>> log;
  ClipSessionManagerConfig cfg;
  ClipSessionManager mgr(cfg, [&](ClipId cid, SourceId sid) -> std::unique_ptr<IClipDecodeSession> {
    auto c = std::make_unique<FakeCounters>();
    c->created_clip = cid;
    c->source = sid;
    FakeCounters* raw = c.get();
    log.push_back(std::move(c));
    return std::make_unique<FakeClipSession>(*raw);
  });

  const auto t0 = ClipSessionManager::WallClock::now();
  // 旧草稿：Clip 1 -> Source 100，Clip 2 -> Source 200。
  {
    auto g1 = mgr.acquire_active(ClipId{1}, SourceId{100}, t0);
    ASSERT_TRUE(g1.has_value());
    auto g2 = mgr.acquire_active(ClipId{2}, SourceId{200}, t0);
    ASSERT_TRUE(g2.has_value());
  }
  EXPECT_EQ(mgr.state_of(ClipId{1}), ClipSessionState::cooldown);
  EXPECT_EQ(mgr.state_of(ClipId{2}), ClipSessionState::cooldown);

  // 换草稿：Clip 1 保持同源保留，Clip 2 不匹配被立即清理。
  mgr.retain_matching_sessions([](ClipId cid, SourceId sid) {
    return cid == ClipId{1} && sid == SourceId{100};
  });
  EXPECT_EQ(mgr.state_of(ClipId{1}), ClipSessionState::cooldown);
  EXPECT_EQ(mgr.state_of(ClipId{2}), ClipSessionState::cold);
  EXPECT_EQ(log[1]->close_calls, 1);

  // 若直接用不同 SourceId 请求同 ClipId=1，acquire_active 必须淘汰旧会话重开，绝不串画。
  {
    auto g1_new = mgr.acquire_active(ClipId{1}, SourceId{999}, t0);
    ASSERT_TRUE(g1_new.has_value());
  }
  ASSERT_EQ(log.size(), std::size_t{3});
  EXPECT_EQ(log[0]->close_calls, 1);
  EXPECT_EQ(log[2]->source, SourceId{999});
}

TEST(ClipSessionManager, RetainAndRebindReusesSessionWhenSourceIdChangesForSamePath) {
  std::vector<std::unique_ptr<FakeCounters>> log;
  ClipSessionManagerConfig cfg;
  cfg.soft_max_decoders = 4;
  ClipSessionManager mgr(cfg, [&](ClipId cid, SourceId sid) -> std::unique_ptr<IClipDecodeSession> {
    auto c = std::make_unique<FakeCounters>();
    c->created_clip = cid;
    c->source = sid;
    FakeCounters* raw = c.get();
    log.push_back(std::move(c));
    return std::make_unique<FakeClipSession>(*raw);
  });

  const auto t0 = ClipSessionManager::WallClock::now();
  {
    auto g1 = mgr.acquire_active(ClipId{42}, SourceId{100}, t0);
    ASSERT_TRUE(g1.has_value());
    auto g2 = mgr.acquire_active(ClipId{99}, SourceId{200}, t0);
    ASSERT_TRUE(g2.has_value());
  }

  // 同 clip_id=42 对应同路径但宿主分配了新 SourceId=500：保留并重绑；clip_id=99 淘汰。
  mgr.retain_and_rebind_sessions([](ClipId cid, SourceId /*old_sid*/) -> std::optional<SourceId> {
    if (cid == ClipId{42}) {
      return SourceId{500};
    }
    return std::nullopt;
  });
  EXPECT_EQ(mgr.state_of(ClipId{42}), ClipSessionState::cooldown);
  EXPECT_EQ(mgr.state_of(ClipId{99}), ClipSessionState::cold);
  EXPECT_EQ(log[0]->close_calls, 0);
  EXPECT_EQ(log[1]->close_calls, 1);

  // 使用新 SourceId=500 再次获取 clip_id=42：必须直接命中热会话，零重开。
  {
    auto g1_reused = mgr.acquire_active(ClipId{42}, SourceId{500}, t0);
    ASSERT_TRUE(g1_reused.has_value());
  }
  EXPECT_EQ(log.size(), std::size_t{2});
  EXPECT_EQ(log[0]->close_calls, 0);
  EXPECT_EQ(mgr.stats().cooldown_hits, std::uint64_t{1});
}

TEST(ClipSessionManager, SyncWindowNeverEvictsCloserWarmForFartherTargetAndSkipsWhenFull) {
  SessionRecorder rec;
  ClipSessionManagerConfig cfg;
  cfg.soft_max_decoders = 2;
  ClipSessionManager mgr(cfg, rec.factory());

  const auto t0 = ClipSessionManager::WallClock::now();
  const std::vector<ClipPrewarmTarget> targets{
      ClipPrewarmTarget{ClipId{1}, SourceId{101}, ms(200), false, ms(200), ms(500)},
      ClipPrewarmTarget{ClipId{2}, SourceId{102}, ms(500), false, ms(500), ms(800)},
      ClipPrewarmTarget{ClipId{3}, SourceId{103}, ms(900), false, ms(900), ms(1200)},
  };
  mgr.sync_window(t0, ms(0), +1, targets, false);

  // 只预热最近的 2 个；第 3 个更远目标不得踢掉已热好的近目标，且不产生无意义 open。
  EXPECT_EQ(mgr.state_of(ClipId{1}), ClipSessionState::warm_l1);
  EXPECT_EQ(mgr.state_of(ClipId{2}), ClipSessionState::warm_l1);
  EXPECT_EQ(mgr.state_of(ClipId{3}), ClipSessionState::cold);
  EXPECT_EQ(rec.log.size(), std::size_t{2});
  EXPECT_EQ(mgr.stats().evictions, std::uint64_t{0});
}

TEST(ClipSessionManager, SyncWindowPurgesPassedWarmSessionsIncludingOverlapCommitted) {
  SessionRecorder rec;
  ClipSessionManagerConfig cfg;
  cfg.overlap_commit_window = std::chrono::milliseconds(400);
  ClipSessionManager mgr(cfg, rec.factory());

  const auto t0 = ClipSessionManager::WallClock::now();
  const ClipPrewarmTarget overlap_target{
      ClipId{5}, SourceId{505}, ms(200), /*is_overlap_transition=*/true, ms(200), ms(500)};
  mgr.sync_window(t0, ms(0), +1, {overlap_target}, false);
  EXPECT_EQ(mgr.state_of(ClipId{5}), ClipSessionState::warm_l1);

  // 模拟过载追帧 skip_to 直接跳过 [200ms, 500ms) 来到 600ms：
  // 即使是 overlap_committed 的过站 warm_l1 也必须立刻回收，不得留成僵尸会话。
  mgr.sync_window(t0 + std::chrono::milliseconds(80), ms(600), +1, {}, false);
  EXPECT_EQ(mgr.state_of(ClipId{5}), ClipSessionState::cold);
  ASSERT_EQ(rec.log.size(), std::size_t{1});
  EXPECT_EQ(rec.log[0]->close_calls, 1);
}
