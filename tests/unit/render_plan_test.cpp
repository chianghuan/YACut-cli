// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/executor/inline_executor.hpp"
#include "yacut/core/executor/serial_executor.hpp"
#include "yacut/core/executor/thread_pool_executor.hpp"
#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/core/runtime/epoch_source.hpp"
#include "yacut/core/runtime/render_plan_executor.hpp"
#include "yacut/core/runtime/render_plan.hpp"
#include "support/test_framework.hpp"

namespace {

using namespace yacut::core;

Timestamp ms(std::int64_t v) { return std::chrono::milliseconds(v); }

Clip make_clip(ClipId id, TrackId track, AssetId src, std::int64_t start_ms,
               std::int64_t dur_ms, std::uint32_t layer = 0, bool is_image = false) {
  Clip c;
  c.id = id;
  c.track = track;
  c.asset_id = src;
  c.layer = layer;
  c.timeline_start = ms(start_ms);
  c.source_in = Timestamp{0};
  c.source_out = ms(dur_ms);
  c.speed = 1.0;
  c.is_image = is_image;
  return c;
}

FrameRef make_tagged_frame(FrameBufferPool& pool, std::uint32_t tag) {
  BufferHandle h = pool.acquire();
  *static_cast<std::uint32_t*>(h.data()) = tag;
  return FrameRef(std::move(h));
}

std::uint32_t read_tag(const FrameRef& frame) {
  if (!frame.valid()) return 0;
  return *static_cast<const std::uint32_t*>(frame.payload());
}

}  // namespace

TEST(RenderPlan, PrunesInactiveTracksCompletely) {
  Timeline tl;
  ASSERT_TRUE(tl.add_clip(make_clip(1, 0, 101, 0, 3000)).ok());
  ASSERT_TRUE(tl.add_clip(make_clip(2, 1, 102, 5000, 3000)).ok());
  ASSERT_TRUE(tl.add_clip(make_clip(3, 2, 103, 10000, 3000)).ok());

  SequenceSpec spec;
  spec.timeline = std::make_shared<const Timeline>(tl);

  // t = 1s：只有 Track 0 活跃，Track 1/2 绝不进入 RenderPlan。
  const RenderPlan p1 = build_render_plan(spec, ms(1000));
  ASSERT_TRUE(validate_render_plan(p1));
  const auto targets1 = extract_decode_targets(p1);
  ASSERT_EQ(targets1.size(), std::size_t{1});
  EXPECT_EQ(targets1[0].clip_id, ClipId{1});
  EXPECT_EQ(targets1[0].asset_id, AssetId{101});
  EXPECT_FALSE(targets1[0].is_overlap_transition);

  // t = 4s：空档区间，RenderPlan 为空。
  const RenderPlan p_gap = build_render_plan(spec, ms(4000));
  EXPECT_TRUE(p_gap.empty());
  EXPECT_TRUE(validate_render_plan(p_gap));
}

TEST(RenderPlan, BuildsThreeInputOverlapTransitionWithPerClipColorNorm) {
  Timeline tl;
  // Track 0: Clip 1 [0, 3s) 与 Clip 2 [2s, 5s) 交叠，交叠区间 [2s, 3s)。
  ASSERT_TRUE(tl.add_clip(make_clip(1, 0, 101, 0, 3000)).ok());
  ASSERT_TRUE(tl.add_clip(make_clip(2, 0, 102, 2000, 3000)).ok());

  SequenceSpec spec;
  spec.timeline = std::make_shared<const Timeline>(tl);
  TrackModifierSpec mod;
  mod.transition_mode = "luma_wipe";
  mod.transition_extra_clips.push_back(make_clip(99, 0, 999, 2000, 1000, 0, /*is_image=*/true));
  spec.track_modifiers.emplace(TrackId{0}, std::move(mod));

  const RenderPlan plan = build_render_plan(spec, ms(2400));
  ASSERT_TRUE(validate_render_plan(plan));

  // 查找 TransitionOp：必须有 3 个输入（A, B, Matte），且每个输入都是 ColorNormalizeOp！
  const RenderNode* trans_node = nullptr;
  for (const RenderNode& n : plan.nodes) {
    if (std::holds_alternative<TransitionOp>(n.op)) {
      trans_node = &n;
      break;
    }
  }
  ASSERT_TRUE(trans_node != nullptr);
  ASSERT_EQ(trans_node->inputs.size(), std::size_t{3});
  const auto& trans_op = std::get<TransitionOp>(trans_node->op);
  EXPECT_EQ(trans_op.mode, std::string("luma_wipe"));
  EXPECT_NEAR(trans_op.progress, 0.4, 1e-4);

  for (const PortRef& in : trans_node->inputs) {
    EXPECT_TRUE(std::holds_alternative<ColorNormalizeOp>(plan.nodes[in.node].op));
  }

  // Dry-Run 依赖提取应精准找到 Clip 1 和 Clip 2，且均标记 is_overlap_transition = true。
  const auto targets = extract_decode_targets(plan);
  ASSERT_EQ(targets.size(), std::size_t{2});
  EXPECT_TRUE(targets[0].is_overlap_transition);
  EXPECT_TRUE(targets[1].is_overlap_transition);
}

TEST(RenderPlan, AdjustmentLayerGradesBelowAndLeavesAboveUntouched) {
  Timeline tl;
  ASSERT_TRUE(tl.add_clip(make_clip(1, 0, 101, 0, 5000, 0)).ok());
  ASSERT_TRUE(tl.add_clip(make_clip(2, 1, 102, 0, 5000, 1)).ok());
  ASSERT_TRUE(tl.add_clip(make_clip(3, 2, 0, 0, 5000, 2)).ok());    // Track 2: 调节层
  ASSERT_TRUE(tl.add_clip(make_clip(4, 3, 104, 0, 5000, 3)).ok());  // Track 3: 上层字幕

  SequenceSpec spec;
  spec.timeline = std::make_shared<const Timeline>(tl);
  TrackModifierSpec adj;
  adj.is_adjustment_layer = true;
  adj.adjustment_effects.push_back(ClipEffectSpec{"lut_grade", 77, 1, 0.8});
  spec.track_modifiers.emplace(TrackId{2}, std::move(adj));

  const RenderPlan plan = build_render_plan(spec, ms(1000));
  ASSERT_TRUE(validate_render_plan(plan));

  // 应生成 2 个 CompositorOp（下方收口合图 + 最终合图）以及 1 个夹在中间的 lut_grade EffectOp。
  int compositor_count = 0;
  const RenderNode* lut_node = nullptr;
  for (const RenderNode& n : plan.nodes) {
    if (std::holds_alternative<CompositorOp>(n.op)) ++compositor_count;
    if (const auto* fx = std::get_if<EffectOp>(&n.op); fx != nullptr && fx->kind == "lut_grade") {
      lut_node = &n;
    }
  }
  EXPECT_EQ(compositor_count, 2);
  ASSERT_TRUE(lut_node != nullptr);
  ASSERT_EQ(lut_node->inputs.size(), std::size_t{1});
  EXPECT_TRUE(std::holds_alternative<CompositorOp>(plan.nodes[lut_node->inputs[0].node].op));

  // 根 Compositor 应合入「调色后底图」和「Track 3 未调色层」共 2 层。
  const auto& root_comp = std::get<CompositorOp>(plan.nodes[plan.root].op);
  ASSERT_EQ(root_comp.layers.size(), std::size_t{2});
}

TEST(RenderPlan, TrackMatteSharesUpstreamMultiOutletNodeWithoutDuplication) {
  Timeline tl;
  ASSERT_TRUE(tl.add_clip(make_clip(1, 0, 101, 0, 5000, 0)).ok());
  ASSERT_TRUE(tl.add_clip(make_clip(2, 1, 102, 0, 5000, 1)).ok());

  SequenceSpec spec;
  spec.timeline = std::make_shared<const Timeline>(tl);
  // Track 1 (Clip 2) 挂一个双输出 AIKeyer（port 0 = RGB, port 1 = AlphaMask）。
  spec.clip_effects[ClipId{2}].push_back(ClipEffectSpec{"ai_keyer", 88, /*output_count=*/2, 1.0});
  // Track 0 使用 Track 1 的 port 1 作为跨轨遮罩。
  TrackModifierSpec t0_mod;
  t0_mod.matte_source_track = TrackId{1};
  t0_mod.matte_source_port = 1;
  spec.track_modifiers.emplace(TrackId{0}, std::move(t0_mod));

  const RenderPlan plan = build_render_plan(spec, ms(1000));
  ASSERT_TRUE(validate_render_plan(plan));

  // Clip 2 只能出现 1 次 ClipDecodeOp（1-to-N 扇出共享同一个 AIKeyer NodeId！）。
  const auto targets = extract_decode_targets(plan);
  ASSERT_EQ(targets.size(), std::size_t{2});

  const RenderNode* mask_node = nullptr;
  const RenderNode* keyer_node = nullptr;
  for (const RenderNode& n : plan.nodes) {
    if (std::holds_alternative<MaskApplyOp>(n.op)) mask_node = &n;
    if (const auto* fx = std::get_if<EffectOp>(&n.op); fx != nullptr && fx->kind == "ai_keyer") {
      keyer_node = &n;
    }
  }
  ASSERT_TRUE(mask_node != nullptr && keyer_node != nullptr);
  ASSERT_EQ(mask_node->inputs.size(), std::size_t{2});
  EXPECT_EQ(mask_node->inputs[1].node, keyer_node->id);
  EXPECT_EQ(mask_node->inputs[1].port, PortIndex{1});

  // 根 Compositor 应同时引用 MaskApply(port 0) 与同一个 AIKeyer(port 0)。
  const RenderNode& root = plan.nodes[plan.root];
  ASSERT_EQ(root.inputs.size(), std::size_t{2});
  EXPECT_EQ(root.inputs[0].node, mask_node->id);
  EXPECT_EQ(root.inputs[1].node, keyer_node->id);
  EXPECT_EQ(root.inputs[1].port, PortIndex{0});
}

TEST(RenderPlan, NestedCompoundClipSpeedWarpAndDryRunExtraction) {
  Timeline sub_tl;
  ASSERT_TRUE(sub_tl.add_clip(make_clip(10, 0, 501, 0, 4000)).ok());
  auto sub_spec = std::make_shared<SequenceSpec>();
  sub_spec->timeline = std::make_shared<const Timeline>(sub_tl);

  Timeline main_tl;
  Clip compound;
  compound.id = 100;
  compound.track = 0;
  compound.asset_id = 0;
  compound.timeline_start = ms(2000);
  compound.source_in = Timestamp{0};
  compound.source_out = ms(4000);
  compound.speed = 2.0;  // 2x 变速：主时间线 2s..4s 对应子时间线 0s..4s
  ASSERT_TRUE(main_tl.add_clip(compound).ok());

  SequenceSpec main_spec;
  main_spec.timeline = std::make_shared<const Timeline>(main_tl);
  main_spec.compound_clips.emplace(ClipId{100}, sub_spec);

  // Dry-Run 提前 2 秒在主时间线 2.5s 探测：应穿透复合片段自动算出子片段 source_ts = 1.0s！
  const RenderPlan future = build_render_plan(main_spec, ms(2500));
  ASSERT_TRUE(validate_render_plan(future));
  const auto targets = extract_decode_targets(future);
  ASSERT_EQ(targets.size(), std::size_t{1});
  EXPECT_EQ(targets[0].clip_id, ClipId{10});
  EXPECT_EQ(targets[0].asset_id, AssetId{501});
  EXPECT_EQ(targets[0].source_ts.count(), ms(1000).count());
}

TEST(RenderPlan, CachedBuilderReusesTopologyWithinValidInterval) {
  Timeline tl;
  ASSERT_TRUE(tl.add_clip(make_clip(1, 0, 101, 0, 3000)).ok());
  ASSERT_TRUE(tl.add_clip(make_clip(2, 0, 102, 2000, 3000)).ok());

  auto spec = std::make_shared<SequenceSpec>();
  spec->timeline = std::make_shared<const Timeline>(tl);

  CachedRenderPlanBuilder builder;
  const RenderPlan a = builder.build(spec, ms(2100));
  const RenderPlan b = builder.build(spec, ms(2500));
  const RenderPlan c = builder.build(spec, ms(3200));

  EXPECT_EQ(builder.cache_misses(), std::uint64_t{2});
  EXPECT_EQ(builder.cache_hits(), std::uint64_t{1});

  // 命中缓存时源时间戳与转场进度必须精确更新。
  EXPECT_EQ(extract_decode_targets(a)[0].source_ts.count(), ms(2100).count());
  EXPECT_EQ(extract_decode_targets(b)[0].source_ts.count(), ms(2500).count());
  EXPECT_EQ(extract_decode_targets(c).size(), std::size_t{1});
}

TEST(RenderPlanExecutor, DeduplicatesConcurrentFanoutAndRoutesMultiOutletPorts) {
  Timeline tl;
  ASSERT_TRUE(tl.add_clip(make_clip(1, 0, 101, 0, 5000, 0)).ok());
  ASSERT_TRUE(tl.add_clip(make_clip(2, 1, 102, 0, 5000, 1)).ok());

  SequenceSpec spec;
  spec.timeline = std::make_shared<const Timeline>(tl);
  spec.clip_effects[ClipId{2}].push_back(ClipEffectSpec{"ai_keyer", 88, /*output_count=*/2, 1.0});
  TrackModifierSpec t0_mod;
  t0_mod.matte_source_track = TrackId{1};
  t0_mod.matte_source_port = 1;
  spec.track_modifiers.emplace(TrackId{0}, std::move(t0_mod));

  const RenderPlan plan = build_render_plan(spec, ms(1000));
  ASSERT_TRUE(validate_render_plan(plan));

  ThreadPoolExecutor pool(4, "fg-test");
  SerialExecutor gpu_exec(pool);
  FrameBufferPool frame_pool(byte_buffer_traits(sizeof(std::uint32_t)), 16);

  class MultiOutletTestEvaluator final : public IRenderNodeEvaluator {
   public:
    MultiOutletTestEvaluator(Executor& decode_exec, Executor& gpu_exec, FrameBufferPool& pool)
        : decode_exec_(decode_exec), gpu_exec_(gpu_exec), pool_(pool) {}

    Executor& executor_for(const RenderNode& node) noexcept override {
      if (std::holds_alternative<ClipDecodeOp>(node.op)) {
        return decode_exec_;
      }
      return gpu_exec_;
    }

    Task<NodeOutputs> evaluate(const RenderNode& node, const std::vector<EvaluatedInput>& inputs,
                               const VideoToken&) override {
      {
        std::lock_guard<std::mutex> lock(mu_);
        ++eval_counts_[node.id];
      }
      if (const auto* dec = std::get_if<ClipDecodeOp>(&node.op)) {
        // 刻意拉长一点耗时，放大两个分支并发拉取同一 AIKeyer 的竞态窗口。
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        co_return NodeOutputs::single(
            make_tagged_frame(pool_, static_cast<std::uint32_t>(dec->asset_id)));
      }
      if (std::holds_alternative<ColorNormalizeOp>(node.op)) {
        co_return NodeOutputs::single(make_tagged_frame(pool_, read_tag(inputs[0].frame) + 1000U));
      }
      if (const auto* fx = std::get_if<EffectOp>(&node.op); fx != nullptr && fx->kind == "ai_keyer") {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        // port 0 = RGB(5000), port 1 = AlphaMask(9000)
        std::vector<FrameRef> ports;
        ports.push_back(make_tagged_frame(pool_, 5000U));
        ports.push_back(make_tagged_frame(pool_, 9000U));
        co_return NodeOutputs::multi(std::move(ports));
      }
      if (std::holds_alternative<MaskApplyOp>(node.op)) {
        // 验证输入 1 收到的一定是 port 1 (9000)，而非 port 0 (5000)！
        const std::uint32_t base = read_tag(inputs[0].frame);
        const std::uint32_t mask = read_tag(inputs[1].frame);
        co_return NodeOutputs::single(make_tagged_frame(pool_, base + mask));
      }
      if (std::holds_alternative<CompositorOp>(node.op)) {
        // 验证输入 0 = MaskApply(1101 + 9000 = 10101)，输入 1 = AIKeyer port 0 (5000)！
        const std::uint32_t sum = read_tag(inputs[0].frame) + read_tag(inputs[1].frame);
        co_return NodeOutputs::single(make_tagged_frame(pool_, sum));
      }
      co_return NodeOutputs::failed();
    }

    int count(NodeId id) const {
      std::lock_guard<std::mutex> lock(mu_);
      const auto it = eval_counts_.find(id);
      return it == eval_counts_.end() ? 0 : it->second;
    }

   private:
    Executor& decode_exec_;
    Executor& gpu_exec_;
    FrameBufferPool& pool_;
    mutable std::mutex mu_;
    std::unordered_map<NodeId, int> eval_counts_;
  };

  MultiOutletTestEvaluator evaluator(pool, gpu_exec, frame_pool);
  VideoToken token;
  token.timeline_ts = ms(1000);
  const VideoResult res = sync_wait(execute_render_plan(plan, token, evaluator, gpu_exec));

  ASSERT_EQ(res.status, ExecStatus::ok);
  // 1101 (Clip1+Color) + 9000 (AIKeyer port 1) + 5000 (AIKeyer port 0) = 15101
  EXPECT_EQ(read_tag(res.frame), std::uint32_t{15101});

  // 全图每一个节点（尤其是被 1-to-N 并发扇出的 AIKeyer 与 Clip 2）必须严格只执行 1 次！
  for (const RenderNode& n : plan.nodes) {
    EXPECT_EQ(evaluator.count(n.id), 1);
  }
}

TEST(RenderPlan, CachedBuilderUpdatesClipAndAdjustmentEffectLocalTs) {
  Timeline tl;
  Clip v1 = make_clip(1, 1, 100, 0, 6000, 0);
  v1.source_in = ms(1000);
  v1.source_out = ms(6000);
  v1.speed = 2.0;  // 有效时长 2500ms：timeline 500ms -> local 2000ms；timeline 1500ms -> local 4000ms
  Clip adj = make_clip(2, 2, 200, 0, 2500, 1);
  ASSERT_TRUE(tl.add_clip(v1).ok());
  ASSERT_TRUE(tl.add_clip(adj).ok());

  auto spec = std::make_shared<SequenceSpec>();
  spec->timeline = std::make_shared<const Timeline>(tl);
  spec->clip_effects[1] = {ClipEffectSpec{"blur", 11, 1, 0.8}};
  TrackModifierSpec adj_mod;
  adj_mod.is_adjustment_layer = true;
  adj_mod.adjustment_effects = {ClipEffectSpec{"lut", 22, 1, 1.0}};
  spec->track_modifiers[2] = adj_mod;

  CachedRenderPlanBuilder builder;
  const RenderPlan p1 = builder.build(spec, ms(500));
  const RenderPlan p2 = builder.build(spec, ms(1500));
  ASSERT_TRUE(validate_render_plan(p1));
  ASSERT_TRUE(validate_render_plan(p2));
  EXPECT_EQ(builder.cache_misses(), std::uint64_t{1});
  EXPECT_EQ(builder.cache_hits(), std::uint64_t{1});

  auto find_fx_ts = [](const RenderPlan& plan, std::uint64_t instance_id) -> std::optional<Timestamp> {
    for (const RenderNode& node : plan.nodes) {
      if (const auto* fx = std::get_if<EffectOp>(&node.op)) {
        if (fx->instance_id == instance_id) {
          return fx->local_ts;
        }
      }
    }
    return std::nullopt;
  };

  const auto p1_11 = find_fx_ts(p1, 11);
  const auto p1_22 = find_fx_ts(p1, 22);
  const auto p2_11 = find_fx_ts(p2, 11);
  const auto p2_22 = find_fx_ts(p2, 22);
  ASSERT_TRUE(p1_11.has_value());
  ASSERT_TRUE(p1_22.has_value());
  ASSERT_TRUE(p2_11.has_value());
  ASSERT_TRUE(p2_22.has_value());
  EXPECT_EQ(p1_11->count(), ms(2000).count());
  EXPECT_EQ(p1_22->count(), ms(500).count());
  EXPECT_EQ(p2_11->count(), ms(4000).count());
  EXPECT_EQ(p2_22->count(), ms(1500).count());
}

TEST(RenderPlan, CachedBuilderRespectsTransitionExtraClipIntervalAndCanvasChange) {
  Timeline tl;
  ASSERT_TRUE(tl.add_clip(make_clip(1, 1, 100, 0, 3000, 0)).ok());
  ASSERT_TRUE(tl.add_clip(make_clip(2, 1, 101, 1000, 3000, 0)).ok());

  auto spec = std::make_shared<SequenceSpec>();
  spec->timeline = std::make_shared<const Timeline>(tl);
  spec->canvas_width = 1280;
  spec->canvas_height = 720;
  TrackModifierSpec mod;
  mod.transition_mode = "luma_wipe";
  mod.transition_extra_clips.push_back(make_clip(99, 1, 900, 1500, 1000, 0));
  spec->track_modifiers[1] = mod;

  CachedRenderPlanBuilder builder;
  // 1200ms 在 extra_clip 起点 1500ms 之前：valid_end 必须在 1500ms 截断，不能跨越到 3000ms。
  const RenderPlan p_before = builder.build(spec, ms(1200));
  ASSERT_TRUE(validate_render_plan(p_before));
  EXPECT_EQ(p_before.valid_start.count(), ms(1000).count());
  EXPECT_EQ(p_before.valid_end.count(), ms(1500).count());

  // 1600ms 进入 extra_clip 区间：缓存必须 miss，valid 区间精确收束在 [1500, 2500)。
  const RenderPlan p_in1 = builder.build(spec, ms(1600));
  ASSERT_TRUE(validate_render_plan(p_in1));
  EXPECT_EQ(builder.cache_misses(), std::uint64_t{2});
  EXPECT_EQ(p_in1.valid_start.count(), ms(1500).count());
  EXPECT_EQ(p_in1.valid_end.count(), ms(2500).count());

  // 2000ms 同区间命中缓存，且 extra_clip 的 source_ts 同步推进到 500ms。
  const RenderPlan p_in2 = builder.build(spec, ms(2000));
  ASSERT_TRUE(validate_render_plan(p_in2));
  EXPECT_EQ(builder.cache_hits(), std::uint64_t{1});
  std::optional<Timestamp> matte_ts;
  for (const RenderNode& node : p_in2.nodes) {
    if (const auto* dec = std::get_if<ClipDecodeOp>(&node.op); dec != nullptr && dec->clip_id == 99) {
      matte_ts = dec->source_ts;
    }
  }
  ASSERT_TRUE(matte_ts.has_value());
  EXPECT_EQ(matte_ts->count(), ms(500).count());

  // 同区间构造新快照并修改画布尺寸：必须缓存 miss 并产出新尺寸。
  auto resized_spec = std::make_shared<SequenceSpec>(*spec);
  resized_spec->canvas_width = 1920;
  resized_spec->canvas_height = 1080;
  const RenderPlan p_resized = builder.build(resized_spec, ms(2100));
  ASSERT_TRUE(validate_render_plan(p_resized));
  EXPECT_EQ(builder.cache_misses(), std::uint64_t{3});
  const auto* comp = std::get_if<CompositorOp>(&p_resized.nodes[p_resized.root].op);
  ASSERT_TRUE(comp != nullptr);
  EXPECT_EQ(comp->canvas_width, std::uint32_t{1920});
  EXPECT_EQ(comp->canvas_height, std::uint32_t{1080});
}

TEST(RenderPlan, CachedBuilderRejectsReplacedSnapshotAndIsolatesEffectParams) {
  CachedRenderPlanBuilder builder;

  // 第一代快照在作用域结束时销毁，随后新建同 version=0 快照，绝不能因地址复用(ABA)误命中。
  {
    Timeline tl1;
    ASSERT_TRUE(tl1.add_clip(make_clip(1, 0, 101, 0, 5000)).ok());
    auto snap1 = std::make_shared<SequenceSpec>();
    snap1->timeline = std::make_shared<const Timeline>(tl1);
    const RenderPlan p1 = builder.build(snap1, ms(1000));
    ASSERT_EQ(extract_decode_targets(p1).size(), std::size_t{1});
    EXPECT_EQ(extract_decode_targets(p1)[0].asset_id, AssetId{101});
  }

  Timeline tl2;
  ASSERT_TRUE(tl2.add_clip(make_clip(1, 0, 202, 0, 5000)).ok());
  auto snap2 = std::make_shared<SequenceSpec>();
  snap2->timeline = std::make_shared<const Timeline>(tl2);

  EffectParams params;
  LayerTransform custom_xf;
  custom_xf.scale_x = 0.5;
  params.set(TrackId{0}, ClipId{1}, custom_xf);

  const RenderPlan p2 = builder.build(snap2, ms(1200), &params);
  EXPECT_EQ(builder.cache_misses(), std::uint64_t{2});
  EXPECT_EQ(builder.cache_hits(), std::uint64_t{0});
  ASSERT_EQ(extract_decode_targets(p2).size(), std::size_t{1});
  EXPECT_EQ(extract_decode_targets(p2)[0].asset_id, AssetId{202});
  const auto* comp2 = std::get_if<CompositorOp>(&p2.nodes[p2.root].op);
  ASSERT_TRUE(comp2 != nullptr && comp2->layers.size() == 1);
  EXPECT_NEAR(comp2->layers[0].transform.scale_x, 0.5, 1e-6);

  // 同快照下一帧命中缓存且不传 EffectParams：不得残留上一帧的 scale_x=0.5。
  const RenderPlan p3 = builder.build(snap2, ms(1500), nullptr);
  EXPECT_EQ(builder.cache_hits(), std::uint64_t{1});
  const auto* comp3 = std::get_if<CompositorOp>(&p3.nodes[p3.root].op);
  ASSERT_TRUE(comp3 != nullptr && comp3->layers.size() == 1);
  EXPECT_NEAR(comp3->layers[0].transform.scale_x, 1.0, 1e-6);
}

TEST(RenderPlan, PropagatesClipOverflowPolicyToClipDecodeOp) {
  Timeline tl;
  Clip c1 = make_clip(1, 0, 101, 0, 3000);
  c1.overflow_policy = EdgeOverflowPolicy::freeze_edge;
  Clip c2 = make_clip(2, 0, 102, 2000, 3000);
  c2.overflow_policy = EdgeOverflowPolicy::loop;
  Clip c3 = make_clip(3, 1, 103, 0, 5000, 1);  // 默认 transparent
  ASSERT_TRUE(tl.add_clip(c1).ok());
  ASSERT_TRUE(tl.add_clip(c2).ok());
  ASSERT_TRUE(tl.add_clip(c3).ok());

  auto spec = std::make_shared<SequenceSpec>();
  spec->timeline = std::make_shared<const Timeline>(tl);

  CachedRenderPlanBuilder builder;
  const RenderPlan p1 = builder.build(spec, ms(2200));
  const RenderPlan p2 = builder.build(spec, ms(2600));
  EXPECT_EQ(builder.cache_misses(), std::uint64_t{1});
  EXPECT_EQ(builder.cache_hits(), std::uint64_t{1});

  auto check_policies = [](const RenderPlan& plan) {
    const auto targets = extract_decode_targets(plan);
    ASSERT_EQ(targets.size(), std::size_t{3});
    for (const ClipDecodeOp& dec : targets) {
      if (dec.clip_id == ClipId{1}) {
        EXPECT_EQ(dec.overflow_policy, EdgeOverflowPolicy::freeze_edge);
      } else if (dec.clip_id == ClipId{2}) {
        EXPECT_EQ(dec.overflow_policy, EdgeOverflowPolicy::loop);
      } else if (dec.clip_id == ClipId{3}) {
        EXPECT_EQ(dec.overflow_policy, EdgeOverflowPolicy::transparent);
      }
    }
  };
  check_policies(p1);
  check_policies(p2);
}

TEST(RenderPlan, MatchesMultipleTransitionBindingsAndFallsBackPerPair) {
  Timeline tl;
  // Track 0 上存在 3 个交叠区间：
  // - (1, 2): [2000, 3000) dur=1.0s -> 绑定 burn_wipe (fx=101, pkg=501)
  // - (2, 3): [4500, 6000) dur=1.5s -> 绑定 glitch (fx=102, pkg=502)
  // - (3, 4): [7500, 8000) dur=0.5s -> 未绑定，回退 transition_mode="luma_wipe"
  ASSERT_TRUE(tl.add_clip(make_clip(1, 0, 11, 0, 3000)).ok());
  ASSERT_TRUE(tl.add_clip(make_clip(2, 0, 12, 2000, 4000)).ok());
  ASSERT_TRUE(tl.add_clip(make_clip(3, 0, 13, 4500, 3500)).ok());
  ASSERT_TRUE(tl.add_clip(make_clip(4, 0, 14, 7500, 2500)).ok());

  SequenceSpec spec;
  spec.timeline = std::make_shared<const Timeline>(tl);
  TrackModifierSpec mod;
  mod.transition_mode = "luma_wipe";
  mod.transitions.push_back(TransitionBindingSpec{
      .from_clip = 1, .to_clip = 2, .instance_id = 101, .package_asset_id = 501, .mode = "burn_wipe"});
  mod.transitions.push_back(TransitionBindingSpec{
      .from_clip = 2, .to_clip = 3, .instance_id = 102, .package_asset_id = 502, .mode = "glitch"});
  spec.track_modifiers.emplace(TrackId{0}, std::move(mod));

  EffectParams params;
  AnimatedEffectParams fx1;
  fx1.args.push_back(NamedAnimParam{
      "intensity",
      AnimTrack<double>::from_keyframes({
          AnimKeyframe<double>{.t = 0.0, .value = 0.0},
          AnimKeyframe<double>{.t = 1.0, .value = 2.0},
      }),
  });
  params.set_effect(EffectId{101}, std::move(fx1));

  AnimatedEffectParams fx2;
  fx2.bypass = true;
  fx2.args.push_back(NamedAnimParam{"amount", AnimTrack<double>{0.75}});
  params.set_effect(EffectId{102}, std::move(fx2));

  auto find_trans = [](const RenderPlan& plan) -> const TransitionOp* {
    for (const RenderNode& n : plan.nodes) {
      if (const auto* t = std::get_if<TransitionOp>(&n.op)) {
        return t;
      }
    }
    return nullptr;
  };

  // 第 1 段转场 [2000, 3000) @ 2500ms -> progress=0.5, intensity=1.0
  const RenderPlan p1 = build_render_plan(spec, ms(2500), &params);
  ASSERT_TRUE(validate_render_plan(p1));
  const TransitionOp* t1 = find_trans(p1);
  ASSERT_TRUE(t1 != nullptr);
  EXPECT_EQ(t1->mode, std::string("burn_wipe"));
  EXPECT_EQ(t1->instance_id, EffectId{101});
  EXPECT_EQ(t1->package_asset_id, AssetId{501});
  EXPECT_FALSE(t1->bypass);
  EXPECT_NEAR(t1->progress, 0.5F, 1e-5F);
  EXPECT_NEAR(t1->duration_sec, 1.0, 1e-6);
  ASSERT_EQ(t1->evaluated_args.size(), std::size_t{1});
  EXPECT_EQ(t1->evaluated_args[0].name, std::string("intensity"));
  EXPECT_NEAR(std::get<double>(t1->evaluated_args[0].value), 1.0, 1e-5);

  // 第 2 段转场 [4500, 6000) @ 5250ms -> progress=0.5, duration=1.5s, bypass=true
  const RenderPlan p2 = build_render_plan(spec, ms(5250), &params);
  ASSERT_TRUE(validate_render_plan(p2));
  const TransitionOp* t2 = find_trans(p2);
  ASSERT_TRUE(t2 != nullptr);
  EXPECT_EQ(t2->mode, std::string("glitch"));
  EXPECT_EQ(t2->instance_id, EffectId{102});
  EXPECT_EQ(t2->package_asset_id, AssetId{502});
  EXPECT_TRUE(t2->bypass);
  EXPECT_NEAR(t2->progress, 0.5F, 1e-5F);
  EXPECT_NEAR(t2->duration_sec, 1.5, 1e-6);
  ASSERT_EQ(t2->evaluated_args.size(), std::size_t{1});
  EXPECT_NEAR(std::get<double>(t2->evaluated_args[0].value), 0.75, 1e-6);

  // 第 3 段转场 [7500, 8000) @ 7750ms -> 未绑定，回退 luma_wipe，无 instance_id
  const RenderPlan p3 = build_render_plan(spec, ms(7750), &params);
  ASSERT_TRUE(validate_render_plan(p3));
  const TransitionOp* t3 = find_trans(p3);
  ASSERT_TRUE(t3 != nullptr);
  EXPECT_EQ(t3->mode, std::string("luma_wipe"));
  EXPECT_EQ(t3->instance_id, EffectId{0});
  EXPECT_EQ(t3->package_asset_id, AssetId{0});
  EXPECT_FALSE(t3->bypass);
  EXPECT_NEAR(t3->progress, 0.5F, 1e-5F);
  EXPECT_NEAR(t3->duration_sec, 0.5, 1e-6);
  EXPECT_TRUE(t3->evaluated_args.empty());
}

TEST(RenderPlan, CachedBuilderRefreshesTransitionProgressBypassAndArgsCleanly) {
  Timeline tl;
  ASSERT_TRUE(tl.add_clip(make_clip(1, 0, 101, 0, 3000)).ok());
  ASSERT_TRUE(tl.add_clip(make_clip(2, 0, 102, 2000, 3000)).ok());

  auto spec = std::make_shared<SequenceSpec>();
  spec->timeline = std::make_shared<const Timeline>(tl);
  TrackModifierSpec mod;
  mod.transitions.push_back(TransitionBindingSpec{
      .from_clip = 1, .to_clip = 2, .instance_id = 77, .package_asset_id = 88, .mode = "burn_wipe"});
  spec->track_modifiers.emplace(TrackId{0}, std::move(mod));

  EffectParams params_v1;
  AnimatedEffectParams fx_v1;
  fx_v1.bypass = false;
  fx_v1.args.push_back(NamedAnimParam{
      "intensity",
      AnimTrack<double>::from_keyframes({
          AnimKeyframe<double>{.t = 0.0, .value = 0.0},
          AnimKeyframe<double>{.t = 1.0, .value = 2.0},
      }),
  });
  fx_v1.args.push_back(NamedAnimParam{
      "edge_color",
      AnimTrack<ColorRGBA>{ColorRGBA{1.0F, 0.5F, 0.25F, 1.0F}},
  });
  params_v1.set_effect(EffectId{77}, std::move(fx_v1));

  auto find_trans = [](const RenderPlan& plan) -> const TransitionOp* {
    for (const RenderNode& n : plan.nodes) {
      if (const auto* t = std::get_if<TransitionOp>(&n.op)) {
        return t;
      }
    }
    return nullptr;
  };

  CachedRenderPlanBuilder builder;

  // Frame 1 (cache miss): t = 2200ms -> progress=0.2, intensity=0.4
  const RenderPlan p1 = builder.build(spec, ms(2200), &params_v1);
  ASSERT_TRUE(validate_render_plan(p1));
  EXPECT_EQ(builder.cache_misses(), std::uint64_t{1});
  EXPECT_EQ(builder.cache_hits(), std::uint64_t{0});
  const TransitionOp* t1 = find_trans(p1);
  ASSERT_TRUE(t1 != nullptr);
  EXPECT_EQ(t1->instance_id, EffectId{77});
  EXPECT_EQ(t1->package_asset_id, AssetId{88});
  EXPECT_NEAR(t1->duration_sec, 1.0, 1e-6);
  EXPECT_NEAR(t1->progress, 0.2F, 1e-5F);
  EXPECT_FALSE(t1->bypass);
  ASSERT_EQ(t1->evaluated_args.size(), std::size_t{2});
  EXPECT_NEAR(std::get<double>(t1->evaluated_args[0].value), 0.4, 1e-5);

  // Frame 2 (cache hit): t = 2750ms -> progress=0.75, intensity=1.5
  const RenderPlan p2 = builder.build(spec, ms(2750), &params_v1);
  EXPECT_EQ(builder.cache_misses(), std::uint64_t{1});
  EXPECT_EQ(builder.cache_hits(), std::uint64_t{1});
  const TransitionOp* t2 = find_trans(p2);
  ASSERT_TRUE(t2 != nullptr);
  EXPECT_EQ(t2->instance_id, EffectId{77});
  EXPECT_EQ(t2->package_asset_id, AssetId{88});
  EXPECT_NEAR(t2->duration_sec, 1.0, 1e-6);
  EXPECT_NEAR(t2->progress, 0.75F, 1e-5F);
  EXPECT_FALSE(t2->bypass);
  ASSERT_EQ(t2->evaluated_args.size(), std::size_t{2});
  EXPECT_NEAR(std::get<double>(t2->evaluated_args[0].value), 1.5, 1e-5);

  // Frame 3 (cache hit + L1 热更): bypass=true, intensity=0.9，零 rebuild。
  EffectParams params_v2;
  AnimatedEffectParams fx_v2;
  fx_v2.bypass = true;
  fx_v2.args.push_back(NamedAnimParam{"intensity", AnimTrack<double>{0.9}});
  params_v2.set_effect(EffectId{77}, std::move(fx_v2));

  const RenderPlan p3 = builder.build(spec, ms(2800), &params_v2);
  EXPECT_EQ(builder.cache_misses(), std::uint64_t{1});
  EXPECT_EQ(builder.cache_hits(), std::uint64_t{2});
  const TransitionOp* t3 = find_trans(p3);
  ASSERT_TRUE(t3 != nullptr);
  EXPECT_EQ(t3->instance_id, EffectId{77});
  EXPECT_EQ(t3->package_asset_id, AssetId{88});
  EXPECT_NEAR(t3->duration_sec, 1.0, 1e-6);
  EXPECT_NEAR(t3->progress, 0.8F, 1e-5F);
  EXPECT_TRUE(t3->bypass);
  ASSERT_EQ(t3->evaluated_args.size(), std::size_t{1});
  EXPECT_NEAR(std::get<double>(t3->evaluated_args[0].value), 0.9, 1e-5);

  // Frame 4 (cache hit + nullptr EffectParams): 不得残留上一帧的 bypass/evaluated_args，
  // 且 instance_id / package_asset_id / duration_sec 保持完好。
  const RenderPlan p4 = builder.build(spec, ms(2900), nullptr);
  EXPECT_EQ(builder.cache_misses(), std::uint64_t{1});
  EXPECT_EQ(builder.cache_hits(), std::uint64_t{3});
  const TransitionOp* t4 = find_trans(p4);
  ASSERT_TRUE(t4 != nullptr);
  EXPECT_EQ(t4->instance_id, EffectId{77});
  EXPECT_EQ(t4->package_asset_id, AssetId{88});
  EXPECT_NEAR(t4->duration_sec, 1.0, 1e-6);
  EXPECT_NEAR(t4->progress, 0.9F, 1e-5F);
  EXPECT_FALSE(t4->bypass);
  EXPECT_TRUE(t4->evaluated_args.empty());
}

TEST(RenderPlan, MatchesTransitionBindingWhenSameTimelineStartHasInvertedClipIds) {
  // 回归测试：满时长 ripple 或 alignment==1.0 满前置 handle 导致两片段 timeline_start 相同，
  // 且因持久 DraftIdRegistry 历史发号使 from_clip.id (20) > to_clip.id (10)。
  // Timeline 按 ClipId 升序返回 [10, 20]，PlanCompiler 必须识别绑定并恢复 A=20 / B=10 顺序。
  Timeline tl;
  ASSERT_TRUE(tl.add_clip(make_clip(20, 0, 201, 0, 1000)).ok());
  ASSERT_TRUE(tl.add_clip(make_clip(10, 0, 101, 0, 3000)).ok());

  auto spec = std::make_shared<SequenceSpec>();
  spec->timeline = std::make_shared<const Timeline>(tl);
  TrackModifierSpec mod;
  mod.transitions.push_back(TransitionBindingSpec{
      .from_clip = 20, .to_clip = 10, .instance_id = 99, .package_asset_id = 555, .mode = "yafx"});
  spec->track_modifiers.emplace(TrackId{0}, std::move(mod));

  EffectParams params;
  AnimatedEffectParams fx;
  fx.args.push_back(NamedAnimParam{"intensity", AnimTrack<double>{1.25}});
  params.set_effect(EffectId{99}, std::move(fx));

  CachedRenderPlanBuilder builder;
  const RenderPlan plan = builder.build(spec, ms(400), &params);
  ASSERT_TRUE(validate_render_plan(plan));

  const RenderNode* trans_node = nullptr;
  for (const RenderNode& n : plan.nodes) {
    if (std::holds_alternative<TransitionOp>(n.op)) {
      trans_node = &n;
      break;
    }
  }
  ASSERT_TRUE(trans_node != nullptr);
  ASSERT_EQ(trans_node->inputs.size(), std::size_t{2});

  const auto& trans = std::get<TransitionOp>(trans_node->op);
  EXPECT_EQ(trans.mode, std::string("yafx"));
  EXPECT_EQ(trans.instance_id, EffectId{99});
  EXPECT_EQ(trans.package_asset_id, AssetId{555});
  EXPECT_NEAR(trans.progress, 0.4F, 1e-5F);
  EXPECT_NEAR(trans.duration_sec, 1.0, 1e-6);
  ASSERT_EQ(trans.evaluated_args.size(), std::size_t{1});
  EXPECT_NEAR(std::get<double>(trans.evaluated_args[0].value), 1.25, 1e-6);

  // 验证 input[0] 为 from_clip (20)，input[1] 为 to_clip (10)。
  const auto& norm_a = std::get<ColorNormalizeOp>(plan.nodes[trans_node->inputs[0].node].op);
  const auto& norm_b = std::get<ColorNormalizeOp>(plan.nodes[trans_node->inputs[1].node].op);
  EXPECT_EQ(norm_a.clip_id, ClipId{20});
  EXPECT_EQ(norm_b.clip_id, ClipId{10});
}

TEST(RenderPlan, ColorNormalizeStaticResolutionBucketingUsesClipMaxScale) {
  auto tl = std::make_shared<Timeline>();
  // 3 轨不同缩放场景：c1 静态画中画 0.3x；c2 关键帧 0.4->0.8x；c3 放大 1.5x（原尺寸桶 0x0）。
  ASSERT_TRUE(tl->add_clip(make_clip(1, 1, 101, 0, 2000, 0)).ok());
  ASSERT_TRUE(tl->add_clip(make_clip(2, 2, 102, 0, 2000, 1)).ok());
  ASSERT_TRUE(tl->add_clip(make_clip(3, 3, 103, 0, 2000, 2)).ok());

  EffectParams params;
  params.set(1, 1, LayerTransform{0.3, 0.3, 0.0, 0.0});
  AnimatedLayerTransform anim2;
  yacut::core::AnimKeyframe<double> kf0;
  kf0.t = 0.0;
  kf0.value = 0.4;
  yacut::core::AnimKeyframe<double> kf1;
  kf1.t = 2000.0;
  kf1.value = 0.8;
  anim2.scale_x = yacut::core::AnimTrack<double>::from_keyframes({kf0, kf1});
  anim2.scale_y = anim2.scale_x;
  params.set(2, 2, std::move(anim2));
  params.set(3, 3, LayerTransform{1.5, 1.5, 0.0, 0.0});

  SequenceSpec spec;
  spec.timeline = tl;
  spec.canvas_width = 1920;
  spec.canvas_height = 1080;

  // 在 t=100ms（c2 瞬时 scale=0.42 <= 0.5）也应按全周期 max_scale=0.8 稳定落在 1x 画布桶，不跳变！
  const RenderPlan plan = build_render_plan(spec, ms(100), &params);
  ASSERT_TRUE(validate_render_plan(plan));

  const ColorNormalizeOp* n1 = nullptr;
  const ColorNormalizeOp* n2 = nullptr;
  const ColorNormalizeOp* n3 = nullptr;
  for (const RenderNode& n : plan.nodes) {
    if (const auto* cn = std::get_if<ColorNormalizeOp>(&n.op)) {
      if (cn->clip_id == 1) n1 = cn;
      if (cn->clip_id == 2) n2 = cn;
      if (cn->clip_id == 3) n3 = cn;
    }
  }
  ASSERT_TRUE(n1 != nullptr && n2 != nullptr && n3 != nullptr);
  EXPECT_EQ(n1->max_output_width, 960U);
  EXPECT_EQ(n1->max_output_height, 540U);
  EXPECT_EQ(n2->max_output_width, 1920U);
  EXPECT_EQ(n2->max_output_height, 1080U);
  EXPECT_EQ(n3->max_output_width, 0U);
  EXPECT_EQ(n3->max_output_height, 0U);
}

TEST(RenderPlan, TextClipEmitsTextRenderOpWithLogicalCanvasAndZeroColorNormBudget) {
  auto tl = std::make_shared<Timeline>();
  Clip txt = make_clip(10, 1, 0, 0, 3000, 1);
  txt.is_text = true;
  ASSERT_TRUE(tl->add_clip(txt).ok());

  EffectParams params;
  params.set(1, 10, LayerTransform{1.5, 1.5, 0.0, 0.0});  // zoom_bucket = 2.0

  SequenceSpec spec;
  spec.timeline = tl;
  spec.logical_canvas_width = 1920;
  spec.logical_canvas_height = 1080;
  spec.canvas_width = 3840;
  spec.canvas_height = 2160;  // canvas_scale = 2.0 -> raster_scale = 4.0

  const RenderPlan plan = build_render_plan(spec, ms(1200), &params);
  ASSERT_TRUE(validate_render_plan(plan));
  EXPECT_TRUE(extract_decode_targets(plan).empty());

  const TextRenderOp* text_op = nullptr;
  const ColorNormalizeOp* norm_op = nullptr;
  for (const RenderNode& n : plan.nodes) {
    if (const auto* t = std::get_if<TextRenderOp>(&n.op)) text_op = t;
    if (const auto* cn = std::get_if<ColorNormalizeOp>(&n.op)) norm_op = cn;
  }
  ASSERT_TRUE(text_op != nullptr && norm_op != nullptr);
  EXPECT_EQ(text_op->clip_id, ClipId{10});
  EXPECT_EQ(text_op->logical_canvas_width, 1920U);
  EXPECT_EQ(text_op->logical_canvas_height, 1080U);
  EXPECT_EQ(text_op->canvas_width, 3840U);
  EXPECT_EQ(text_op->canvas_height, 2160U);
  EXPECT_NEAR(text_op->raster_scale, 4.0, 1e-6);
  EXPECT_EQ(text_op->output_count, PortIndex{1});
  EXPECT_EQ(text_op->local_ts.count(), ms(1200).count());

  EXPECT_EQ(norm_op->max_output_width, 0U);
  EXPECT_EQ(norm_op->max_output_height, 0U);
  EXPECT_NEAR(norm_op->luminance_scale, 1.0, 1e-9);

  const auto& root_comp = std::get<CompositorOp>(plan.nodes[plan.root].op);
  ASSERT_EQ(root_comp.layers.size(), std::size_t{1});
  EXPECT_EQ(root_comp.layers[0].sizing_mode, LayerSizingMode::native_size);
  EXPECT_NEAR(root_comp.layers[0].tex_scale, 2.0, 1e-6);
  EXPECT_FALSE(root_comp.clear_transparent.has_value());
}

TEST(RenderPlan, TextClipDisjointSpanEffectOutletsSubCompositorAndCachedRefresh) {
  auto tl = std::make_shared<Timeline>();
  Clip txt = make_clip(20, 1, 0, 1000, 4000, 1);
  txt.is_text = true;
  ASSERT_TRUE(tl->add_clip(txt).ok());

  auto spec = std::make_shared<SequenceSpec>();
  spec->timeline = tl;
  spec->canvas_width = 1280;
  spec->canvas_height = 720;

  // 重叠局部特效 [0,6) (fx=101) 与 [4,10) (fx=102) -> 3 个互斥桶 + port 0 = 4 出口；另挂整段特效 201。
  ClipEffectSpec fx_a{"yafx", 101, 1, 1.0, 501, 0U, 6U};
  ClipEffectSpec fx_b{"yafx", 102, 1, 1.0, 502, 4U, 10U};
  ClipEffectSpec fx_whole{"yafx", 201, 1, 1.0, 503};
  spec->clip_effects[20] = {fx_a, fx_b, fx_whole};

  CachedRenderPlanBuilder builder;
  const RenderPlan p1 = builder.build(spec, ms(1500));
  const RenderPlan p2 = builder.build(spec, ms(2500));
  ASSERT_TRUE(validate_render_plan(p1));
  ASSERT_TRUE(validate_render_plan(p2));
  EXPECT_EQ(builder.cache_misses(), std::uint64_t{1});
  EXPECT_EQ(builder.cache_hits(), std::uint64_t{1});

  const TextRenderOp* t1 = nullptr;
  const TextRenderOp* t2 = nullptr;
  const CompositorOp* sub_comp = nullptr;
  const EffectOp* whole_fx2 = nullptr;
  for (const RenderNode& n : p1.nodes) {
    if (const auto* t = std::get_if<TextRenderOp>(&n.op)) t1 = t;
    if (const auto* c = std::get_if<CompositorOp>(&n.op);
        c != nullptr && c->clear_transparent.value_or(false)) {
      sub_comp = c;
    }
  }
  for (const RenderNode& n : p2.nodes) {
    if (const auto* t = std::get_if<TextRenderOp>(&n.op)) t2 = t;
    if (const auto* fx = std::get_if<EffectOp>(&n.op); fx != nullptr && fx->instance_id == 201) {
      whole_fx2 = fx;
    }
  }
  ASSERT_TRUE(t1 != nullptr && t2 != nullptr && sub_comp != nullptr && whole_fx2 != nullptr);
  EXPECT_EQ(t1->output_count, PortIndex{4});
  ASSERT_EQ(t1->span_effect_outlets.size(), std::size_t{3});
  EXPECT_EQ(t1->span_effect_outlets[0].effect_ids, (std::vector<EffectId>{101}));
  EXPECT_EQ(t1->span_effect_outlets[1].effect_ids, (std::vector<EffectId>{101, 102}));
  EXPECT_EQ(t1->span_effect_outlets[2].effect_ids, (std::vector<EffectId>{102}));
  EXPECT_EQ(sub_comp->layers.size(), std::size_t{4});
  EXPECT_EQ(sub_comp->canvas_width, 0U);
  EXPECT_EQ(sub_comp->canvas_height, 0U);

  // 缓存命中后 TextRenderOp::local_ts 与穿透子 CompositorOp 的整段 EffectOp::local_ts 均原地刷新。
  EXPECT_EQ(t1->local_ts.count(), ms(500).count());
  EXPECT_EQ(t2->local_ts.count(), ms(1500).count());
  EXPECT_EQ(whole_fx2->local_ts.count(), ms(1500).count());

  // 超过 kMaxSpanEffectOutlets (16) 时强制上限保护。
  auto cap_spec = std::make_shared<SequenceSpec>();
  cap_spec->timeline = tl;
  for (std::uint32_t i = 0; i < 20U; ++i) {
    cap_spec->clip_effects[20].push_back(
        ClipEffectSpec{"yafx", EffectId{300 + i}, 1, 1.0, 600 + i, i * 2U, i * 2U + 1U});
  }
  const RenderPlan capped = build_render_plan(*cap_spec, ms(1500));
  ASSERT_TRUE(validate_render_plan(capped));
  for (const RenderNode& n : capped.nodes) {
    if (const auto* t = std::get_if<TextRenderOp>(&n.op)) {
      EXPECT_EQ(t->output_count, kMaxSpanEffectOutlets);
    }
  }
}

TEST(RenderPlan, CompoundClipCycleDetectionDepthLimitAndLogicalCanvasInheritance) {
  // 1) 循环引用 A -> B -> A 安全中止，不栈溢出。
  auto tl_a = std::make_shared<Timeline>();
  ASSERT_TRUE(tl_a->add_clip(make_clip(1, 0, 0, 0, 2000)).ok());
  auto tl_b = std::make_shared<Timeline>();
  ASSERT_TRUE(tl_b->add_clip(make_clip(2, 0, 0, 0, 2000)).ok());
  auto spec_a = std::make_shared<SequenceSpec>();
  auto spec_b = std::make_shared<SequenceSpec>();
  spec_a->timeline = tl_a;
  spec_b->timeline = tl_b;
  spec_a->compound_clips[1] = spec_b;
  spec_b->compound_clips[2] = spec_a;

  const RenderPlan cyclic = build_render_plan(*spec_a, ms(500));
  EXPECT_TRUE(cyclic.empty());
  EXPECT_TRUE(validate_render_plan(cyclic));
  spec_b->compound_clips.clear();  // 断开 shared_ptr 环防止内存泄漏

  // 2) 深度超过 kMaxCompoundDepth (8) 的嵌套安全截断。
  auto leaf_tl = std::make_shared<Timeline>();
  ASSERT_TRUE(leaf_tl->add_clip(make_clip(99, 0, 500, 0, 2000)).ok());
  auto cur = std::make_shared<SequenceSpec>();
  cur->timeline = leaf_tl;
  for (std::uint32_t d = 0; d < kMaxCompoundDepth + 2U; ++d) {
    auto parent_tl = std::make_shared<Timeline>();
    ASSERT_TRUE(parent_tl->add_clip(make_clip(100 + d, 0, 0, 0, 2000)).ok());
    auto parent = std::make_shared<SequenceSpec>();
    parent->timeline = parent_tl;
    parent->compound_clips[100 + d] = cur;
    cur = parent;
  }
  const RenderPlan too_deep = build_render_plan(*cur, ms(500));
  EXPECT_TRUE(too_deep.empty());
  EXPECT_TRUE(validate_render_plan(too_deep));

  // 3) 复合片段 logical_canvas_width/height == 0 时继承父序列逻辑画布尺寸。
  auto child_tl = std::make_shared<Timeline>();
  Clip child_txt = make_clip(50, 0, 0, 0, 2000);
  child_txt.is_text = true;
  ASSERT_TRUE(child_tl->add_clip(child_txt).ok());
  auto child_spec = std::make_shared<SequenceSpec>();
  child_spec->timeline = child_tl;
  child_spec->canvas_width = 3840;
  child_spec->canvas_height = 2160;

  auto root_tl = std::make_shared<Timeline>();
  ASSERT_TRUE(root_tl->add_clip(make_clip(51, 0, 0, 0, 2000)).ok());
  SequenceSpec root_spec;
  root_spec.timeline = root_tl;
  root_spec.logical_canvas_width = 1920;
  root_spec.logical_canvas_height = 1080;
  root_spec.canvas_width = 3840;
  root_spec.canvas_height = 2160;
  root_spec.compound_clips[51] = child_spec;

  const RenderPlan inherited = build_render_plan(root_spec, ms(500));
  ASSERT_TRUE(validate_render_plan(inherited));
  const TextRenderOp* inner_txt = nullptr;
  for (const RenderNode& n : inherited.nodes) {
    if (const auto* t = std::get_if<TextRenderOp>(&n.op)) inner_txt = t;
  }
  ASSERT_TRUE(inner_txt != nullptr);
  EXPECT_EQ(inner_txt->logical_canvas_width, 1920U);
  EXPECT_EQ(inner_txt->logical_canvas_height, 1080U);
  EXPECT_NEAR(inner_txt->raster_scale, 2.0, 1e-6);
}

TEST(RenderPlan, TransitionCarriesPerInputLayerParamsAndOuterCompositorIsIdentity) {
  auto tl = std::make_shared<Timeline>();
  ASSERT_TRUE(tl->add_clip(make_clip(1, 0, 0, 0, 2000)).ok());
  ASSERT_TRUE(tl->add_clip(make_clip(2, 0, 0, 1400, 3400)).ok());

  auto spec = std::make_shared<SequenceSpec>();
  spec->timeline = tl;
  spec->canvas_width = 1080;
  spec->canvas_height = 1920;

  EffectParams params;
  AnimatedLayerTransform lp_a =
      AnimatedLayerTransform::from_static(LayerTransform{1.0, 1.0, 0.0, 0.0});
  lp_a.opacity.constant = 0.9;
  params.set(TrackId{0}, ClipId{1}, std::move(lp_a));

  AnimatedLayerTransform lp_b =
      AnimatedLayerTransform::from_static(LayerTransform{1.34, 1.34, -0.17, -0.17});
  lp_b.crop_top.constant = 0.128;
  lp_b.crop_bottom.constant = 0.128;
  params.set(TrackId{0}, ClipId{2}, std::move(lp_b));

  auto verify_plan = [&](const RenderPlan& plan) {
    ASSERT_TRUE(validate_render_plan(plan));
    const TransitionOp* trans = nullptr;
    const CompositorOp* comp = nullptr;
    for (const RenderNode& n : plan.nodes) {
      if (const auto* t = std::get_if<TransitionOp>(&n.op)) trans = t;
      if (const auto* c = std::get_if<CompositorOp>(&n.op)) comp = c;
    }
    ASSERT_TRUE(trans != nullptr);
    ASSERT_TRUE(comp != nullptr);
    ASSERT_EQ(trans->input_layers.size(), 2U);
    EXPECT_EQ(trans->input_layers[0].clip, ClipId{1});
    EXPECT_NEAR(trans->input_layers[0].transform.scale_x, 1.0, 1e-6);
    EXPECT_NEAR(trans->input_layers[0].opacity, 0.9, 1e-6);
    EXPECT_EQ(trans->input_layers[1].clip, ClipId{2});
    EXPECT_NEAR(trans->input_layers[1].transform.scale_x, 1.34, 1e-6);
    EXPECT_NEAR(trans->input_layers[1].transform.translate_x, -0.17, 1e-6);
    EXPECT_NEAR(trans->input_layers[1].crop.top, 0.128, 1e-6);
    EXPECT_NEAR(trans->input_layers[1].crop.bottom, 0.128, 1e-6);

    ASSERT_EQ(comp->layers.size(), 1U);
    EXPECT_TRUE(comp->layers[0].is_transition_output);
    EXPECT_EQ(comp->layers[0].transform, LayerTransform{});
    EXPECT_EQ(comp->layers[0].crop, LayerCrop{});
    EXPECT_NEAR(comp->layers[0].opacity, 1.0, 1e-6);
  };

  // 1) 直接编译路径。
  verify_plan(build_render_plan(*spec, ms(1700), &params));

  // 2) CachedRenderPlanBuilder 缓存命中 + L1 热更新路径。
  CachedRenderPlanBuilder cache;
  verify_plan(cache.build(spec, ms(1600), &params));
  verify_plan(cache.build(spec, ms(1800), &params));
  EXPECT_EQ(cache.cache_hits(), 1U);
}
