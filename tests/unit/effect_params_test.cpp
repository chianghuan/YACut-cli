// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <memory>
#include <string>

#include "yacut/core/runtime/effect_params.hpp"
#include "support/test_framework.hpp"

namespace {

using yacut::core::AnimatedEffectParams;
using yacut::core::AnimKeyframe;
using yacut::core::AnimTrack;
using yacut::core::ColorRGBA;
using yacut::core::EffectId;
using yacut::core::EffectParams;
using yacut::core::EffectParamsVersion;
using yacut::core::EvaluatedEffectParams;
using yacut::core::LayerTransform;
using yacut::core::NamedAnimParam;
using yacut::core::NamedEvaluatedParam;

LayerTransform transform_of(double scale, double x, double y) {
  return LayerTransform{scale, scale, x, y};
}

}  // namespace

TEST(EffectParams, FindsEntryByTrackAndClip) {
  EffectParams params;
  params.set(1, 100, transform_of(2.0, 10.0, 20.0));
  params.set(1, 101, transform_of(0.5, 0.0, 0.0));

  EXPECT_EQ(params.size(), static_cast<std::size_t>(2));

  const LayerTransform* first = params.find(1, 100);
  ASSERT_TRUE(first != nullptr);
  EXPECT_NEAR(first->scale_x, 2.0, 1e-9);
  EXPECT_NEAR(first->translate_x, 10.0, 1e-9);
  EXPECT_NEAR(first->translate_y, 20.0, 1e-9);

  // 同一轨道不同片段各自独立。
  const LayerTransform* second = params.find(1, 101);
  ASSERT_TRUE(second != nullptr);
  EXPECT_NEAR(second->scale_x, 0.5, 1e-9);
}

TEST(EffectParams, ReturnsNullForUncoveredKey) {
  EffectParams params;
  params.set(1, 100, transform_of(1.0, 0.0, 0.0));

  EXPECT_TRUE(params.find(2, 100) == nullptr);
  EXPECT_TRUE(params.find(1, 999) == nullptr);
}

TEST(EffectParamsVersion, ReplacesVersionAndKeepsOldSnapshotAlive) {
  EffectParamsVersion version;
  // 未发布：等价于全部单位变换。
  EXPECT_TRUE(version.acquire() == nullptr);

  auto first = std::make_shared<EffectParams>();
  first->set(1, 100, transform_of(2.0, 10.0, 20.0));
  version.publish(first);

  const EffectParamsVersion::Snapshot before = version.acquire();
  ASSERT_TRUE(before != nullptr);
  EXPECT_NEAR(before->find(1, 100)->scale_x, 2.0, 1e-9);

  auto second = std::make_shared<EffectParams>();
  second->set(1, 100, transform_of(0.5, 30.0, 40.0));
  version.publish(second);

  // 新读取拿到新版本；旧快照仍完整可用（在途 token 继续持有它）。
  EXPECT_NEAR(version.acquire()->find(1, 100)->scale_x, 0.5, 1e-9);
  EXPECT_NEAR(before->find(1, 100)->scale_x, 2.0, 1e-9);

  // 发布空版本恢复「无参数」。
  version.publish(nullptr);
  EXPECT_TRUE(version.acquire() == nullptr);
}

TEST(EffectParams, SetFindAndEvalEffectWithKeyframesAndBypass) {
  EffectParams params;
  EXPECT_TRUE(params.find_effect(EffectId{10}) == nullptr);
  EXPECT_FALSE(params.eval_effect(EffectId{10}, 0.5).has_value());

  AnimatedEffectParams fx;
  fx.bypass = false;
  fx.args.push_back(NamedAnimParam{
      "intensity",
      AnimTrack<double>::from_keyframes({
          AnimKeyframe<double>{.t = 0.0, .value = 0.2},
          AnimKeyframe<double>{.t = 0.5, .value = 1.2},
          AnimKeyframe<double>{.t = 1.0, .value = 0.0},
      }),
  });
  fx.args.push_back(NamedAnimParam{
      "edge_color",
      AnimTrack<ColorRGBA>{ColorRGBA{1.0F, 0.45F, 0.1F, 1.0F}},
  });
  EXPECT_FALSE(fx.is_constant());

  params.set_effect(EffectId{10}, fx);
  EXPECT_EQ(params.effect_count(), std::size_t{1});
  ASSERT_TRUE(params.find_effect(EffectId{10}) != nullptr);
  EXPECT_TRUE(*params.find_effect(EffectId{10}) == fx);

  const auto eval_quarter = params.eval_effect(EffectId{10}, 0.25);
  ASSERT_TRUE(eval_quarter.has_value());
  EXPECT_FALSE(eval_quarter->bypass);
  ASSERT_EQ(eval_quarter->args.size(), std::size_t{2});
  EXPECT_EQ(eval_quarter->args[0].name, std::string("intensity"));
  ASSERT_TRUE(std::holds_alternative<double>(eval_quarter->args[0].value));
  EXPECT_NEAR(std::get<double>(eval_quarter->args[0].value), 0.7, 1e-6);
  EXPECT_EQ(eval_quarter->args[1].name, std::string("edge_color"));
  ASSERT_TRUE(std::holds_alternative<ColorRGBA>(eval_quarter->args[1].value));
  EXPECT_NEAR(std::get<ColorRGBA>(eval_quarter->args[1].value).g, 0.45F, 1e-6F);

  const auto eval_three_quarter = params.eval_effect(EffectId{10}, 0.75);
  ASSERT_TRUE(eval_three_quarter.has_value());
  EXPECT_NEAR(std::get<double>(eval_three_quarter->args[0].value), 0.6, 1e-6);

  // 覆盖同一 EffectId：原地更新，支持 bypass 切换与静态参数检测。
  AnimatedEffectParams updated;
  updated.bypass = true;
  updated.args.push_back(NamedAnimParam{"intensity", AnimTrack<double>{0.5}});
  EXPECT_TRUE(updated.is_constant());
  params.set_effect(EffectId{10}, updated);
  EXPECT_EQ(params.effect_count(), std::size_t{1});

  const auto eval_updated = params.eval_effect(EffectId{10}, 0.5);
  ASSERT_TRUE(eval_updated.has_value());
  EXPECT_TRUE(eval_updated->bypass);
  ASSERT_EQ(eval_updated->args.size(), std::size_t{1});
  EXPECT_NEAR(std::get<double>(eval_updated->args[0].value), 0.5, 1e-6);

  // 值语义相等性。
  EffectParams copy = params;
  EXPECT_TRUE(copy == params);
  EvaluatedEffectParams expected_eval;
  expected_eval.bypass = true;
  expected_eval.args.push_back(NamedEvaluatedParam{"intensity", 0.5});
  EXPECT_TRUE(*eval_updated == expected_eval);
}
