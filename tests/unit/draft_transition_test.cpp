// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

#include "support/test_framework.hpp"
#include "yacut/core/animation/anim_track.hpp"
#include "yacut/core/runtime/render_plan.hpp"
#include "yacut/draft/draft_loader.hpp"

namespace {

using namespace yacut::core;
using namespace yacut::draft;

class FakeAssetOpener final : public AssetOpener {
 public:
  std::unordered_set<std::string> fail_ids;

  Status open(std::string_view asset_id, std::string_view /*path*/) override {
    if (fail_ids.count(std::string(asset_id)) > 0U) {
      return ErrorCode::container_open_failed;
    }
    return {};
  }
};

Timestamp ms(std::int64_t v) { return std::chrono::milliseconds(v); }

const Clip* find_clip_by_id(const Timeline& tl, ClipId id) {
  for (const Clip& c : tl.clips()) {
    if (c.id == id) {
      return &c;
    }
  }
  return nullptr;
}

}  // namespace

TEST(DraftTransition, ParseSerializeRoundTripAllAnimTypesAndCanonicalDiff) {
  const std::string json_text = R"({
    "version": 1,
    "canvas": { "width": 1920, "height": 1080 },
    "assets": {
      "a1": { "path": "media/a.mp4" },
      "a2": { "path": "media/b.mp4" },
      "a3": { "path": "media/c.mp4" },
      "fx_burn": { "path": "packages/burn_wipe.yafx" }
    },
    "tracks": [
      {
        "id": "v1",
        "kind": "video",
        "clips": [
          { "id": "c1", "type": "video", "asset": "a1", "timeline": { "start": 0, "end": 3000 }, "source": { "in": 0 } },
          { "id": "c2", "type": "video", "asset": "a2", "timeline": { "start": 3000, "end": 6000 }, "source": { "in": 0 } },
          { "id": "c3", "type": "video", "asset": "a3", "timeline": { "start": 6000, "end": 9000 }, "source": { "in": 0 } }
        ],
        "transitions": [
          {
            "id": "tr_2",
            "from_clip": "c2",
            "to_clip": "c3",
            "asset": "com.yacut.transition.glitch",
            "duration": 800,
            "layout": "ripple",
            "overflow": "loop"
          },
          {
            "id": "tr_1",
            "from_clip": "c1",
            "to_clip": "c2",
            "asset": "fx_burn",
            "duration": 1200,
            "alignment": 0.25,
            "layout": "handle",
            "overflow": "freeze_edge"
          }
        ]
      }
    ],
    "params": {
      "effects": {
        "tr_1": {
          "bypass": false,
          "args": {
            "p_f64": {
              "type": "f64",
              "keyframes": [
                { "t": 0.0, "v": 0.2, "easing": "ease_in_out" },
                { "t": 0.5, "v": 1.2, "easing": "bezier", "ease": [0.25, 0.1, 0.25, 1.0] },
                { "t": 1.0, "v": 0.0 }
              ]
            },
            "p_i64": { "type": "i64", "value": 42 },
            "p_big": { "type": "bignumber", "value": "98765432109876543210.25" },
            "p_bool": { "type": "bool", "value": true },
            "p_vec2": {
              "type": "vec2",
              "keyframes": [
                { "t": 0.0, "v": [0.0, 0.0], "out_spatial": [0.2, 0.5] },
                { "t": 1.0, "v": [1.0, 2.0], "in_spatial": [-0.2, 0.0] }
              ]
            },
            "p_vec3": { "type": "vec3", "value": [1.0, 2.0, 3.0] },
            "p_vec4": { "type": "vec4", "value": [1.0, 2.0, 3.0, 4.0] },
            "p_rgba": {
              "type": "rgba",
              "keyframes": [
                { "t": 0.0, "v": [1.0, 0.5, 0.0, 1.0], "mode": "oklab" },
                { "t": 1.0, "v": [0.0, 0.25, 1.0, 0.5] }
              ]
            },
            "p_str": {
              "type": "string",
              "keyframes": [
                { "t": 0.0, "v": "hi", "mode": "prefix" },
                { "t": 1.0, "v": "hello" }
              ]
            },
            "bare_num": 0.75,
            "bare_bool": false,
            "bare_str": "world",
            "bare_vec2": [3.0, 4.0],
            "bare_vec3": [5.0, 6.0, 7.0],
            "bare_vec4": [8.0, 9.0, 10.0, 11.0],
            "bare_kfs": {
              "keyframes": [
                { "t": 0.0, "v": 1.0 },
                { "t": 1.0, "v": 3.0 }
              ]
            }
          }
        },
        "tr_2": {
          "bypass": true
        },
        "orphan_tr": {
          "bypass": true
        }
      }
    }
  })";

  const auto parsed = parse_draft(json_text);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(parsed.value().warnings.empty());

  const DraftDocument& doc = parsed.value().document;
  ASSERT_EQ(doc.topology->tracks.size(), std::size_t{1});
  const DraftTrack& track = doc.topology->tracks[0];
  // normalize_transitions() 按 (from_clip, to_clip, id) 排序：tr_1 在 tr_2 前。
  ASSERT_EQ(track.transitions.size(), std::size_t{2});
  EXPECT_EQ(track.transitions[0].id, std::string("tr_1"));
  EXPECT_EQ(track.transitions[0].alignment, 0.25);
  EXPECT_EQ(track.transitions[0].layout, TransitionLayout::handle);
  EXPECT_EQ(track.transitions[0].overflow, EdgeOverflowPolicy::freeze_edge);
  EXPECT_EQ(track.transitions[1].id, std::string("tr_2"));
  EXPECT_EQ(track.transitions[1].layout, TransitionLayout::ripple);
  EXPECT_EQ(track.transitions[1].overflow, EdgeOverflowPolicy::loop);

  // 孤儿 effect 被静默忽略；tr_1/tr_2 全部保留。
  EXPECT_EQ(doc.params->effects.size(), std::size_t{2});
  const DraftEffectParams& ep1 = doc.params->effect_params("tr_1");
  EXPECT_FALSE(ep1.bypass);
  EXPECT_EQ(ep1.args.size(), std::size_t{16});
  EXPECT_EQ(anim_value_type(ep1.args.at("p_f64")), AnimValueType::f64);
  EXPECT_EQ(anim_value_type(ep1.args.at("p_i64")), AnimValueType::i64);
  EXPECT_EQ(anim_value_type(ep1.args.at("p_big")), AnimValueType::big_number);
  EXPECT_EQ(anim_value_type(ep1.args.at("p_bool")), AnimValueType::boolean);
  EXPECT_EQ(anim_value_type(ep1.args.at("p_vec2")), AnimValueType::vec2);
  EXPECT_EQ(anim_value_type(ep1.args.at("p_vec3")), AnimValueType::vec3);
  EXPECT_EQ(anim_value_type(ep1.args.at("p_vec4")), AnimValueType::vec4);
  EXPECT_EQ(anim_value_type(ep1.args.at("p_rgba")), AnimValueType::color_rgba);
  EXPECT_EQ(anim_value_type(ep1.args.at("p_str")), AnimValueType::string);
  EXPECT_EQ(anim_value_type(ep1.args.at("bare_num")), AnimValueType::f64);
  EXPECT_EQ(anim_value_type(ep1.args.at("bare_bool")), AnimValueType::boolean);
  EXPECT_EQ(anim_value_type(ep1.args.at("bare_str")), AnimValueType::string);
  EXPECT_EQ(anim_value_type(ep1.args.at("bare_vec2")), AnimValueType::vec2);
  EXPECT_EQ(anim_value_type(ep1.args.at("bare_vec3")), AnimValueType::vec3);
  EXPECT_EQ(anim_value_type(ep1.args.at("bare_vec4")), AnimValueType::vec4);
  EXPECT_EQ(anim_value_type(ep1.args.at("bare_kfs")), AnimValueType::f64);

  // 无损序列化 -> 回读严格相等。
  const std::string serialized = serialize_draft(doc, 2);
  const auto reparsed = parse_draft(serialized);
  ASSERT_TRUE(reparsed.has_value());
  EXPECT_TRUE(reparsed.value().warnings.empty());
  EXPECT_TRUE(reparsed.value().document == doc);
  EXPECT_EQ(diff_draft_level(doc, reparsed.value().document), DraftChangeLevel::none);

  // 仅修改 params.effects -> L1 级变更且音频参数不变（零 rebuild 热更条件）。
  DraftDocument l1_doc = doc;
  auto next_params = std::make_shared<DraftParams>(*doc.params);
  DraftEffectParams ep2 = next_params->effect_params("tr_2");
  ep2.bypass = false;  // 恢复默认 -> canonical 自动擦除
  next_params->set_effect_params("tr_2", ep2);
  EXPECT_EQ(next_params->effects.count("tr_2"), std::size_t{0});
  l1_doc.params = next_params;
  EXPECT_EQ(diff_draft_level(doc, l1_doc), DraftChangeLevel::l1_params);
  EXPECT_TRUE(draft_audio_params_equal(doc, l1_doc));

  // 修改转场时长 -> L2 级拓扑变更。
  DraftDocument l2_doc = doc;
  auto next_topo = std::make_shared<DraftTopology>(*doc.topology);
  next_topo->tracks[0].transitions[0].duration_ms = 1500;
  l2_doc.topology = next_topo;
  EXPECT_EQ(diff_draft_level(doc, l2_doc), DraftChangeLevel::l2_topology);
}

TEST(DraftTransition, ApplyParamsPatchEffectsRfc7396) {
  DraftTopology topo;
  DraftTrack v1;
  v1.id = "v1";
  v1.kind = TrackKind::video;
  DraftTransition tr;
  tr.id = "tr_1";
  tr.from_clip = "c1";
  tr.to_clip = "c2";
  tr.duration_ms = 1000;
  v1.transitions.push_back(std::move(tr));
  topo.tracks.push_back(std::move(v1));

  DraftParams params;
  std::vector<std::string> warnings;

  // 1. 首次写入 bypass + 两个参数。
  ASSERT_TRUE(apply_params_patch(
                  params, topo,
                  R"({"effects":{"tr_1":{"bypass":false,"args":{"intensity":0.8,"edge_color":{"type":"rgba","value":[1,0.5,0,1]}}},"ghost":{"bypass":true}}})",
                  &warnings)
                  .ok());
  EXPECT_TRUE(warnings.empty());
  EXPECT_EQ(params.effects.size(), std::size_t{1});
  EXPECT_EQ(params.effect_params("tr_1").args.size(), std::size_t{2});

  // 2. 增量只改 bypass，原有 args 完整保留。
  ASSERT_TRUE(apply_params_patch(params, topo, R"({"effects":{"tr_1":{"bypass":true}}})", &warnings).ok());
  EXPECT_TRUE(params.effect_params("tr_1").bypass);
  EXPECT_EQ(params.effect_params("tr_1").args.size(), std::size_t{2});

  // 3. null 删除单个 arg，另一 arg 保留。
  ASSERT_TRUE(apply_params_patch(params, topo, R"({"effects":{"tr_1":{"args":{"intensity":null}}}})", &warnings).ok());
  EXPECT_EQ(params.effect_params("tr_1").args.size(), std::size_t{1});
  EXPECT_EQ(params.effect_params("tr_1").args.count("edge_color"), std::size_t{1});

  // 4. null 重置整条 effect -> canonical 擦除。
  ASSERT_TRUE(apply_params_patch(params, topo, R"({"effects":{"tr_1":null}})", &warnings).ok());
  EXPECT_TRUE(params.effects.empty());
}

TEST(DraftTransition, HandleExpansionAlignmentSpeedReversedAndRenderPlan) {
  auto run_alignment = [](double alignment, double speed_a, bool rev_a, double speed_b, bool rev_b,
                          EdgeOverflowPolicy overflow) {
    DraftDocument doc;
    auto media = std::make_shared<DraftMediaSpec>();
    media->canvas = DraftCanvas{1280, 720};
    media->assets.emplace("a1", DraftAsset{"a1", "a.mp4", std::nullopt});
    media->assets.emplace("a2", DraftAsset{"a2", "b.mp4", std::nullopt});
    media->assets.emplace("fx", DraftAsset{"fx", "packages/burn_wipe.yafx", std::nullopt});
    doc.media = media;

    auto topo = std::make_shared<DraftTopology>();
    DraftTrack v1;
    v1.id = "v1";
    v1.kind = TrackKind::video;
    v1.clips.push_back(DraftClip{
        .id = "c1", .kind = ClipKind::video, .asset_id = "a1", .layer = 0,
        .timeline_start_ms = 0, .timeline_end_ms = 3000,
        .source_in_ms = rev_a ? 8000 : 1000, .speed = speed_a, .reversed = rev_a, .has_audio = true,
        .effects = {}});
    v1.clips.push_back(DraftClip{
        .id = "c2", .kind = ClipKind::video, .asset_id = "a2", .layer = 0,
        .timeline_start_ms = 3000, .timeline_end_ms = 6000,
        .source_in_ms = rev_b ? 7000 : 500, .speed = speed_b, .reversed = rev_b, .has_audio = true,
        .effects = {}});
    v1.transitions.push_back(DraftTransition{
        .id = "tr_1", .from_clip = "c1", .to_clip = "c2", .asset_id = "fx",
        .duration_ms = 1200, .alignment = alignment, .layout = TransitionLayout::handle,
        .overflow = overflow});
    topo->tracks.push_back(std::move(v1));
    doc.topology = topo;

    auto params = std::make_shared<DraftParams>();
    DraftEffectParams dep;
    dep.args.emplace("intensity",
                     AnimTrack<double>::from_keyframes({
                         AnimKeyframe<double>{.t = 0.0, .value = 0.0},
                         AnimKeyframe<double>{.t = 1.0, .value = 2.0},
                     }));
    params->set_effect_params("tr_1", dep);
    doc.params = params;

    PathResolver paths("/tmp/yacut_test_root");
    FakeAssetOpener opener;
    DraftIdRegistry reg;
    auto compiled = compile_draft(doc, paths, opener, &reg);
    return std::make_pair(std::move(compiled), reg);
  };

  // 1. alignment = 0.5, speed_a = 2.0 正放, speed_b = 2.0 倒放 -> pre=600, post=600
  {
    auto [compiled, reg] = run_alignment(0.5, 2.0, false, 2.0, true, EdgeOverflowPolicy::freeze_edge);
    ASSERT_TRUE(compiled.has_value());
    const LoadResult& res = compiled.value();
    EXPECT_TRUE(res.warnings.empty());
    const ClipId c1_id = *reg.find_clip(DraftIdRegistry::make_clip_key({}, "v1", "c1"));
    const ClipId c2_id = *reg.find_clip(DraftIdRegistry::make_clip_key({}, "v1", "c2"));
    const Clip* c1 = find_clip_by_id(res.timeline, c1_id);
    const Clip* c2 = find_clip_by_id(res.timeline, c2_id);
    ASSERT_TRUE(c1 != nullptr && c2 != nullptr);

    // 总时长保持 6000ms，交叠窗 [2400, 3600)
    EXPECT_EQ(res.timeline.duration().count(), ms(6000).count());
    EXPECT_EQ(c1->timeline_start.count(), ms(0).count());
    EXPECT_EQ(clip_end(*c1).count(), ms(3600).count());
    EXPECT_EQ(c2->timeline_start.count(), ms(2400).count());
    EXPECT_EQ(clip_end(*c2).count(), ms(6000).count());

    // 外推后的源时刻与原剪辑点（3000ms）严格对齐：
    // c1: orig [1000, 7000) + post 600*2 = [1000, 8200) -> warp(3000) == 7000ms
    // c2: orig [7000, 1000) - pre 600*(-2) -> source_in = 8200ms -> warp(3000) == 7000ms
    EXPECT_EQ(c1->source_in.count(), ms(1000).count());
    EXPECT_EQ(c1->source_out.count(), ms(8200).count());
    EXPECT_EQ(warp(*c1, ms(3000)).count(), ms(7000).count());
    EXPECT_EQ(c2->source_in.count(), ms(8200).count());
    EXPECT_EQ(c2->source_out.count(), ms(1000).count());
    EXPECT_EQ(warp(*c2, ms(3000)).count(), ms(7000).count());
    EXPECT_EQ(c1->overflow_policy, EdgeOverflowPolicy::freeze_edge);
    EXPECT_EQ(c2->overflow_policy, EdgeOverflowPolicy::freeze_edge);

    // 与 RenderPlan 端到端衔接验证：在 t=3000ms (progress=0.5) 应产出精确的 TransitionOp。
    SequenceSpec spec;
    spec.timeline = std::make_shared<const Timeline>(res.timeline);
    spec.canvas_width = res.canvas_width;
    spec.canvas_height = res.canvas_height;
    spec.track_modifiers = res.track_modifiers;
    const RenderPlan plan = build_render_plan(spec, ms(3000), &res.effect_params);
    ASSERT_TRUE(validate_render_plan(plan));
    const TransitionOp* trans = nullptr;
    for (const RenderNode& n : plan.nodes) {
      if (const auto* t = std::get_if<TransitionOp>(&n.op)) {
        trans = t;
      }
    }
    ASSERT_TRUE(trans != nullptr);
    EXPECT_EQ(trans->mode, std::string("yafx"));
    EXPECT_EQ(trans->instance_id, res.effect_ids.at("tr_1"));
    EXPECT_EQ(trans->package_asset_id, res.assets.at("fx"));
    EXPECT_NEAR(trans->progress, 0.5F, 1e-5F);
    EXPECT_NEAR(trans->duration_sec, 1.2, 1e-6);
    ASSERT_EQ(trans->evaluated_args.size(), std::size_t{1});
    EXPECT_NEAR(std::get<double>(trans->evaluated_args[0].value), 1.0, 1e-5);
  }

  // 2. alignment = 0.0 (Start at Cut: pre=0, post=1200) -> 交叠窗 [3000, 4200)
  {
    auto [compiled, reg] = run_alignment(0.0, 1.0, false, 1.0, false, EdgeOverflowPolicy::loop);
    ASSERT_TRUE(compiled.has_value());
    const LoadResult& res = compiled.value();
    const Clip* c1 = find_clip_by_id(res.timeline, *reg.find_clip(DraftIdRegistry::make_clip_key({}, "v1", "c1")));
    const Clip* c2 = find_clip_by_id(res.timeline, *reg.find_clip(DraftIdRegistry::make_clip_key({}, "v1", "c2")));
    ASSERT_TRUE(c1 != nullptr && c2 != nullptr);
    EXPECT_EQ(clip_end(*c1).count(), ms(4200).count());
    EXPECT_EQ(c2->timeline_start.count(), ms(3000).count());
    EXPECT_EQ(c1->overflow_policy, EdgeOverflowPolicy::loop);
    EXPECT_EQ(c2->overflow_policy, EdgeOverflowPolicy::transparent);
  }

  // 3. alignment = 1.0 (End at Cut: pre=1200, post=0) -> 交叠窗 [1800, 3000)
  {
    auto [compiled, reg] = run_alignment(1.0, 1.0, false, 1.0, false, EdgeOverflowPolicy::freeze_edge);
    ASSERT_TRUE(compiled.has_value());
    const LoadResult& res = compiled.value();
    const Clip* c1 = find_clip_by_id(res.timeline, *reg.find_clip(DraftIdRegistry::make_clip_key({}, "v1", "c1")));
    const Clip* c2 = find_clip_by_id(res.timeline, *reg.find_clip(DraftIdRegistry::make_clip_key({}, "v1", "c2")));
    ASSERT_TRUE(c1 != nullptr && c2 != nullptr);
    EXPECT_EQ(clip_end(*c1).count(), ms(3000).count());
    EXPECT_EQ(c2->timeline_start.count(), ms(1800).count());
    EXPECT_EQ(c2->source_in.count(), ms(-700).count());  // 500 - 1200 = -700ms
    EXPECT_EQ(c1->overflow_policy, EdgeOverflowPolicy::transparent);
    EXPECT_EQ(c2->overflow_policy, EdgeOverflowPolicy::freeze_edge);
  }
}

TEST(DraftTransition, HandlePreventsThreeWayOverlapWithWarning) {
  const std::string json_text = R"({
    "version": 1,
    "canvas": { "width": 1280, "height": 720 },
    "assets": { "a": "a.mp4" },
    "tracks": [{
      "id": "v1",
      "kind": "video",
      "clips": [
        { "id": "c1", "type": "video", "asset": "a", "timeline": { "start": 0, "end": 2000 }, "source": { "in": 0 } },
        { "id": "c2", "type": "video", "asset": "a", "timeline": { "start": 2000, "end": 3000 }, "source": { "in": 0 } },
        { "id": "c3", "type": "video", "asset": "a", "timeline": { "start": 3000, "end": 5000 }, "source": { "in": 0 } }
      ],
      "transitions": [
        { "id": "tr_1", "from_clip": "c1", "to_clip": "c2", "duration": 1600, "alignment": 0.5 },
        { "id": "tr_2", "from_clip": "c2", "to_clip": "c3", "duration": 1600, "alignment": 0.5 }
      ]
    }]
  })";

  PathResolver paths("/tmp/yacut_test_root");
  FakeAssetOpener opener;
  DraftIdRegistry reg;
  const auto loaded = load_draft(json_text, paths, opener, &reg);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_FALSE(loaded.value().warnings.empty());

  const TrackId track = loaded.value().track_ids.at("v1");
  // 全程任意时刻同轨最多 2 路活动片段，绝不出现 3 路同时交叠。
  for (std::int64_t t = 0; t < 5000; t += 50) {
    const TrackQuery q = loaded.value().timeline.query_track(track, ms(t));
    EXPECT_TRUE(q.clips.size() <= std::size_t{2});
  }

  // 对称比例裁剪：c1 延展至 2500ms，c3 前伸至 2500ms，在 2500ms 处无缝切换。
  const Clip* c1 = find_clip_by_id(loaded.value().timeline, *reg.find_clip(DraftIdRegistry::make_clip_key({}, "v1", "c1")));
  const Clip* c3 = find_clip_by_id(loaded.value().timeline, *reg.find_clip(DraftIdRegistry::make_clip_key({}, "v1", "c3")));
  ASSERT_TRUE(c1 != nullptr && c3 != nullptr);
  EXPECT_EQ(clip_end(*c1).count(), ms(2500).count());
  EXPECT_EQ(c3->timeline_start.count(), ms(2500).count());
}

TEST(DraftTransition, RippleExpansionShiftsSubsequentClipsAndClampsExcessDuration) {
  const std::string json_text = R"({
    "version": 1,
    "canvas": { "width": 1280, "height": 720 },
    "assets": { "a": "a.mp4" },
    "tracks": [{
      "id": "v1",
      "kind": "video",
      "clips": [
        { "id": "c1", "type": "video", "asset": "a", "timeline": { "start": 0, "end": 3000 }, "source": { "in": 100 } },
        { "id": "c2", "type": "video", "asset": "a", "timeline": { "start": 3000, "end": 6000 }, "source": { "in": 200 } },
        { "id": "c3", "type": "video", "asset": "a", "timeline": { "start": 7000, "end": 9000 }, "source": { "in": 300 } }
      ],
      "transitions": [
        { "id": "tr_1", "from_clip": "c1", "to_clip": "c2", "duration": 1200, "layout": "ripple" }
      ]
    }]
  })";

  PathResolver paths("/tmp/yacut_test_root");
  FakeAssetOpener opener;
  DraftIdRegistry reg;
  const auto loaded = load_draft(json_text, paths, opener, &reg);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_TRUE(loaded.value().warnings.empty());

  const Clip* c1 = find_clip_by_id(loaded.value().timeline, *reg.find_clip(DraftIdRegistry::make_clip_key({}, "v1", "c1")));
  const Clip* c2 = find_clip_by_id(loaded.value().timeline, *reg.find_clip(DraftIdRegistry::make_clip_key({}, "v1", "c2")));
  const Clip* c3 = find_clip_by_id(loaded.value().timeline, *reg.find_clip(DraftIdRegistry::make_clip_key({}, "v1", "c3")));
  ASSERT_TRUE(c1 != nullptr && c2 != nullptr && c3 != nullptr);

  // 总时长由 9000ms 缩为 7800ms；c2 与 c3 整体左移 1200ms，源区间原封不动。
  EXPECT_EQ(loaded.value().timeline.duration().count(), ms(7800).count());
  EXPECT_EQ(c1->timeline_start.count(), ms(0).count());
  EXPECT_EQ(clip_end(*c1).count(), ms(3000).count());
  EXPECT_EQ(c2->timeline_start.count(), ms(1800).count());
  EXPECT_EQ(clip_end(*c2).count(), ms(4800).count());
  EXPECT_EQ(c3->timeline_start.count(), ms(5800).count());
  EXPECT_EQ(clip_end(*c3).count(), ms(7800).count());
  EXPECT_EQ(c1->source_in.count(), ms(100).count());
  EXPECT_EQ(c1->source_out.count(), ms(3100).count());
  EXPECT_EQ(c2->source_in.count(), ms(200).count());
  EXPECT_EQ(c2->source_out.count(), ms(3200).count());

  // ripple 超出相邻片段最短时长时必须 clamp 并产出 warning。
  const std::string excess_json = R"({
    "version": 1,
    "canvas": { "width": 1280, "height": 720 },
    "assets": { "a": "a.mp4" },
    "tracks": [{
      "id": "v1",
      "kind": "video",
      "clips": [
        { "id": "c1", "type": "video", "asset": "a", "timeline": { "start": 0, "end": 1000 }, "source": { "in": 0 } },
        { "id": "c2", "type": "video", "asset": "a", "timeline": { "start": 1000, "end": 3000 }, "source": { "in": 0 } }
      ],
      "transitions": [
        { "id": "tr_big", "from_clip": "c1", "to_clip": "c2", "duration": 2500, "layout": "ripple" }
      ]
    }]
  })";
  DraftIdRegistry reg2;
  const auto clamped = load_draft(excess_json, paths, opener, &reg2);
  ASSERT_TRUE(clamped.has_value());
  EXPECT_FALSE(clamped.value().warnings.empty());
  const Clip* b2 = find_clip_by_id(clamped.value().timeline, *reg2.find_clip(DraftIdRegistry::make_clip_key({}, "v1", "c2")));
  ASSERT_TRUE(b2 != nullptr);
  EXPECT_EQ(b2->timeline_start.count(), ms(0).count());
  EXPECT_EQ(clamped.value().timeline.duration().count(), ms(2000).count());
}

TEST(DraftTransition, CompanionAudioSyncAndCrossfadeFloorPreservedOnL1Update) {
  const std::string json_text = R"({
    "version": 1,
    "canvas": { "width": 1280, "height": 720 },
    "assets": { "a": "a.mp4", "fx": "packages/burn_wipe.yafx" },
    "tracks": [{
      "id": "v1",
      "kind": "video",
      "clips": [
        { "id": "c1", "type": "video", "asset": "a", "timeline": { "start": 0, "end": 3000 }, "source": { "in": 0 } },
        { "id": "c2", "type": "video", "asset": "a", "timeline": { "start": 3000, "end": 6000 }, "source": { "in": 0 } },
        { "id": "c3", "type": "video", "asset": "a", "timeline": { "start": 6000, "end": 9000 }, "source": { "in": 0 }, "has_audio": false }
      ],
      "transitions": [
        { "id": "tr_1", "from_clip": "c1", "to_clip": "c2", "asset": "fx", "duration": 1200, "alignment": 0.5 },
        { "id": "tr_2", "from_clip": "c2", "to_clip": "c3", "duration": 600, "alignment": 0.5 }
      ]
    }],
    "params": {
      "clips": {
        "c1": { "fade_out": 300 },
        "c2": { "fade_in": 2000 }
      },
      "effects": {
        "tr_1": { "args": { "intensity": 0.5 } }
      }
    }
  })";

  PathResolver paths("/tmp/yacut_test_root");
  FakeAssetOpener opener;
  DraftIdRegistry reg;
  const auto loaded = load_draft(json_text, paths, opener, &reg);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_TRUE(loaded.value().warnings.empty());

  const TrackId t_id = loaded.value().track_ids.at("v1");
  const ClipId c1_id = *reg.find_clip(DraftIdRegistry::make_clip_key({}, "v1", "c1"));
  const ClipId c2_id = *reg.find_clip(DraftIdRegistry::make_clip_key({}, "v1", "c2"));
  const ClipId c3_id = *reg.find_clip(DraftIdRegistry::make_clip_key({}, "v1", "c3"));
  const Clip* c1 = find_clip_by_id(loaded.value().timeline, c1_id);
  const Clip* c2 = find_clip_by_id(loaded.value().timeline, c2_id);
  const Clip* c3 = find_clip_by_id(loaded.value().timeline, c3_id);
  ASSERT_TRUE(c1 != nullptr && c2 != nullptr && c3 != nullptr);

  // c1 原 fade_out=300 < 1200 -> 自动抬升至 1200ms；c2 原 fade_in=2000 > 1200 -> 保留 2000ms，
  // 且 c2 右侧接 tr_2(600ms) -> fade_out=600ms；c3 has_audio=false -> 不施加伴随音频淡入。
  EXPECT_EQ(c1->fade_out.count(), ms(1200).count());
  EXPECT_EQ(c2->fade_in.count(), ms(2000).count());
  EXPECT_EQ(c2->fade_out.count(), ms(600).count());
  EXPECT_EQ(c3->fade_in.count(), ms(0).count());

  const auto* ca1 = loaded.value().effect_params.find_clip_audio(t_id, c1_id);
  const auto* ca2 = loaded.value().effect_params.find_clip_audio(t_id, c2_id);
  ASSERT_TRUE(ca1 != nullptr && ca2 != nullptr);
  EXPECT_EQ(ca1->fade_out_ms, std::int64_t{1200});
  EXPECT_EQ(ca2->fade_in_ms, std::int64_t{2000});
  EXPECT_EQ(ca2->fade_out_ms, std::int64_t{600});
  EXPECT_TRUE(loaded.value().effect_params.find_clip_audio(t_id, c3_id) == nullptr);

  // L1 热更（调用 build_effect_params）后：新特效参数生效，且伴随音频转场交叉淡化底线完整保留！
  DraftDocument next_doc = loaded.value().document;
  auto next_params = std::make_shared<DraftParams>(*next_doc.params);
  DraftEffectParams next_fx;
  next_fx.bypass = true;
  next_fx.args.emplace("intensity", AnimTrack<double>{1.75});
  next_params->set_effect_params("tr_1", next_fx);
  next_doc.params = next_params;

  const EffectParams rebuilt_l1 = build_effect_params(next_doc, reg);
  const auto* l1_ca1 = rebuilt_l1.find_clip_audio(t_id, c1_id);
  ASSERT_TRUE(l1_ca1 != nullptr);
  EXPECT_EQ(l1_ca1->fade_out_ms, std::int64_t{1200});
  const EffectId tr1_id = loaded.value().effect_ids.at("tr_1");
  const auto eval = rebuilt_l1.eval_effect(tr1_id, 0.5);
  ASSERT_TRUE(eval.has_value());
  EXPECT_TRUE(eval->bypass);
  ASSERT_EQ(eval->args.size(), std::size_t{1});
  EXPECT_NEAR(std::get<double>(eval->args[0].value), 1.75, 1e-6);
}

TEST(DraftTransition, AssetBindingsPathBackedLogicalPackageIdAndFallback) {
  const std::string json_text = R"({
    "version": 1,
    "canvas": { "width": 1280, "height": 720 },
    "assets": {
      "a": "a.mp4",
      "fx_local": { "path": "packages/burn_wipe.yafx" },
      "fx_broken": { "path": "packages/missing.yafx" }
    },
    "tracks": [{
      "id": "v1",
      "kind": "video",
      "clips": [
        { "id": "c1", "type": "video", "asset": "a", "timeline": { "start": 0, "end": 2000 }, "source": { "in": 0 } },
        { "id": "c2", "type": "video", "asset": "a", "timeline": { "start": 2000, "end": 4000 }, "source": { "in": 0 } },
        { "id": "c3", "type": "video", "asset": "a", "timeline": { "start": 4000, "end": 6000 }, "source": { "in": 0 } },
        { "id": "c4", "type": "video", "asset": "a", "timeline": { "start": 6000, "end": 8000 }, "source": { "in": 0 } },
        { "id": "c5", "type": "video", "asset": "a", "timeline": { "start": 8000, "end": 10000 }, "source": { "in": 0 } }
      ],
      "transitions": [
        { "id": "tr_local", "from_clip": "c1", "to_clip": "c2", "asset": "fx_local", "duration": 600 },
        { "id": "tr_logical", "from_clip": "c2", "to_clip": "c3", "asset": "com.yacut.transition.burn_wipe", "duration": 600 },
        { "id": "tr_broken", "from_clip": "c3", "to_clip": "c4", "asset": "fx_broken", "duration": 600 },
        { "id": "tr_builtin", "from_clip": "c4", "to_clip": "c5", "duration": 600 }
      ]
    }]
  })";

  PathResolver paths("/tmp/yacut_test_root");
  FakeAssetOpener opener;
  opener.fail_ids.insert("fx_broken");
  DraftIdRegistry reg;
  const auto loaded = load_draft(json_text, paths, opener, &reg);
  ASSERT_TRUE(loaded.has_value());
  const LoadResult& res = loaded.value();

  const TrackId t_id = res.track_ids.at("v1");
  ASSERT_EQ(res.track_modifiers.count(t_id), std::size_t{1});
  const auto& bindings = res.track_modifiers.at(t_id).transitions;
  ASSERT_EQ(bindings.size(), std::size_t{4});

  // 1. L3 路径型资源包
  EXPECT_EQ(bindings[0].mode, std::string("yafx"));
  EXPECT_EQ(bindings[0].package_asset_id, res.assets.at("fx_local"));
  const DraftAssetBinding& local_bind = res.asset_bindings.at(bindings[0].package_asset_id);
  EXPECT_FALSE(local_bind.is_logical_effect_package);
  EXPECT_EQ(local_bind.draft_id, std::string("fx_local"));
  EXPECT_FALSE(local_bind.resolved_path.empty());

  // 2. 逻辑注册 package_id（不在 assets{} 中，也不污染 asset_paths）
  EXPECT_EQ(bindings[1].mode, std::string("yafx"));
  ASSERT_TRUE(bindings[1].package_asset_id != AssetId{0});
  EXPECT_EQ(res.asset_paths.count(bindings[1].package_asset_id), std::size_t{0});
  const DraftAssetBinding& logical_bind = res.asset_bindings.at(bindings[1].package_asset_id);
  EXPECT_TRUE(logical_bind.is_logical_effect_package);
  EXPECT_EQ(logical_bind.logical_id, std::string("com.yacut.transition.burn_wipe"));
  EXPECT_EQ(res.logical_effect_packages.at(bindings[1].package_asset_id),
            std::string("com.yacut.transition.burn_wipe"));

  // 3. L3 声明但打开失败的包 -> 降级 cross_dissolve 并产生 warning
  EXPECT_EQ(bindings[2].mode, std::string("cross_dissolve"));
  EXPECT_EQ(bindings[2].package_asset_id, AssetId{0});
  EXPECT_FALSE(res.warnings.empty());

  // 4. 空 asset -> 内置 cross_dissolve，但仍分配稳定 EffectId（支持 bypass）
  EXPECT_EQ(bindings[3].mode, std::string("cross_dissolve"));
  EXPECT_EQ(bindings[3].package_asset_id, AssetId{0});
  EXPECT_TRUE(bindings[3].instance_id != EffectId{0});

  // 跨次编译保持 EffectId 与逻辑 package AssetId 稳定。
  const auto reloaded = compile_draft(res.document, paths, opener, &reg);
  ASSERT_TRUE(reloaded.has_value());
  EXPECT_EQ(reloaded.value().effect_ids.at("tr_logical"), res.effect_ids.at("tr_logical"));
  EXPECT_EQ(reloaded.value().track_modifiers.at(t_id).transitions[1].package_asset_id,
            bindings[1].package_asset_id);
}

TEST(DraftTransition, BigNumberUnsignedAboveInt64MaxAndOverflowPolicyPreference) {
  // 1. JSON 裸无符号整数 > INT64_MAX 解析为 BigNumber 不得回绕为负数。
  // 2. 同一片段左侧 freeze_edge、右侧 transparent 时保留非 transparent 策略。
  const std::string json_text = R"({
    "version": 1,
    "canvas": { "width": 1280, "height": 720 },
    "assets": { "a": "a.mp4" },
    "tracks": [{
      "id": "v1",
      "kind": "video",
      "clips": [
        { "id": "c1", "type": "video", "asset": "a", "timeline": { "start": 0, "end": 3000 }, "source": { "in": 0 } },
        { "id": "c2", "type": "video", "asset": "a", "timeline": { "start": 3000, "end": 6000 }, "source": { "in": 0 } },
        { "id": "c3", "type": "video", "asset": "a", "timeline": { "start": 6000, "end": 9000 }, "source": { "in": 0 } }
      ],
      "transitions": [
        { "id": "tr_1", "from_clip": "c1", "to_clip": "c2", "duration": 600, "overflow": "freeze_edge" },
        { "id": "tr_2", "from_clip": "c2", "to_clip": "c3", "duration": 600, "overflow": "transparent" }
      ]
    }],
    "params": {
      "effects": {
        "tr_1": {
          "args": {
            "huge_u64": { "type": "bignumber", "value": 18446744073709551615 }
          }
        }
      }
    }
  })";

  PathResolver paths("/tmp/yacut_test_root");
  FakeAssetOpener opener;
  DraftIdRegistry reg;
  const auto loaded = load_draft(json_text, paths, opener, &reg);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_TRUE(loaded.value().warnings.empty());

  const EffectId tr1_id = loaded.value().effect_ids.at("tr_1");
  const auto eval = loaded.value().effect_params.eval_effect(tr1_id, 0.5);
  ASSERT_TRUE(eval.has_value());
  ASSERT_EQ(eval->args.size(), std::size_t{1});
  ASSERT_TRUE(std::holds_alternative<BigNumber>(eval->args[0].value));
  const BigNumber& bn = std::get<BigNumber>(eval->args[0].value);
  EXPECT_FALSE(bn.negative);
  EXPECT_EQ(bn.to_string(), std::string("18446744073709551615"));

  const Clip* c2 = find_clip_by_id(
      loaded.value().timeline, *reg.find_clip(DraftIdRegistry::make_clip_key({}, "v1", "c2")));
  ASSERT_TRUE(c2 != nullptr);
  EXPECT_EQ(c2->overflow_policy, EdgeOverflowPolicy::freeze_edge);
}

TEST(DraftTransition, ExtremeUntrustedTimestampsAndFloatOverflowAreSafe) {
  const std::string json_text = R"({
    "version": 1,
    "canvas": { "width": 640, "height": 360 },
    "assets": { "a": { "path": "a.mp4" } },
    "tracks": [
      {
        "id": "v1",
        "kind": "video",
        "clips": [
          {
            "id": "c1",
            "type": "video",
            "asset": "a",
            "timeline": { "start": 0, "end": 9223372036854775807 },
            "source": { "in": 9223372036854775807, "speed": 100.0 }
          },
          {
            "id": "c2",
            "type": "video",
            "asset": "a",
            "timeline": { "start": 0, "end": 1000 },
            "source": { "in": 0 }
          },
          {
            "id": "c3",
            "type": "video",
            "asset": "a",
            "timeline": { "start": 1000, "end": 2000 },
            "source": { "in": 0 }
          }
        ],
        "transitions": [
          {
            "id": "tr_huge",
            "from_clip": "c2",
            "to_clip": "c3",
            "duration": 9223372036854775807,
            "alignment": 0.5,
            "layout": "handle",
            "overflow": "freeze_edge"
          }
        ]
      }
    ],
    "params": {
      "effects": {
        "tr_huge": {
          "args": {
            "bad_color": { "type": "rgba", "value": [1e300, 0.5, 0.5, 1.0] },
            "bad_ease": {
              "type": "f64",
              "keyframes": [
                { "t": 0.0, "v": 0.0, "easing": "bezier", "ease": [1e300, 0.0, 1.0, 1.0] },
                { "t": 1.0, "v": 1.0 }
              ]
            }
          }
        }
      }
    }
  })";

  PathResolver paths("/tmp/yacut_test_root");
  FakeAssetOpener opener;
  DraftIdRegistry reg;
  const auto loaded = load_draft(json_text, paths, opener, &reg);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_FALSE(loaded.value().warnings.empty());
  const EffectId tr_id = loaded.value().effect_ids.at("tr_huge");
  const auto eval = loaded.value().effect_params.eval_effect(tr_id, 0.5);
  ASSERT_TRUE(eval.has_value());
  // bad_color 因超出 float 范围被拒绝，仅保留合法的 bad_ease。
  EXPECT_EQ(eval->args.size(), std::size_t{1});
  EXPECT_EQ(eval->args[0].name, std::string("bad_ease"));
}
