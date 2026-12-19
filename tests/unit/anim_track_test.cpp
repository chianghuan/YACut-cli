// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "support/test_framework.hpp"
#include "yacut/core/animation/anim_track.hpp"
#include "yacut/core/runtime/render_plan.hpp"
#include "yacut/draft/draft_loader.hpp"

namespace {

using yacut::core::AnimTrack;
using yacut::core::AnimValue;
using yacut::core::AnimValueType;
using yacut::core::BigNumber;
using yacut::core::CachedRenderPlanBuilder;
using yacut::core::ColorInterpMode;
using yacut::core::ColorRGBA;
using yacut::core::CompositorOp;
using yacut::core::EasingKind;
using yacut::core::EvaluatedValue;
using yacut::core::AnimKeyframe;
using yacut::core::RenderPlan;
using yacut::core::SequenceSpec;
using yacut::core::StringInterpMode;
using yacut::core::Timestamp;
using yacut::core::Vec2;
using yacut::core::Vec3;
using yacut::core::Vec4;
using yacut::draft::AssetOpener;
using yacut::draft::PathResolver;

class OkOpener final : public AssetOpener {
 public:
  yacut::core::Status open(std::string_view, std::string_view) override { return {}; }
};

}  // namespace

TEST(AnimTrack, ConstantAndCanonicalNormalization) {
  AnimTrack<double> c(0.5);
  EXPECT_TRUE(c.is_constant());
  EXPECT_NEAR(c.eval(-100.0), 0.5, 1e-12);
  EXPECT_NEAR(c.eval(5000.0), 0.5, 1e-12);

  // 单关键帧折叠为常量
  AnimTrack<double> single = AnimTrack<double>::from_keyframes({AnimKeyframe<double>{.t = 200.0, .value = 0.5}});
  EXPECT_TRUE(single.is_constant());
  EXPECT_TRUE(single == c);

  // 两帧值相同：保留编辑意图，不折叠
  AnimTrack<double> two_same = AnimTrack<double>::from_keyframes({
      AnimKeyframe<double>{.t = 1000.0, .value = 0.5},
      AnimKeyframe<double>{.t = 0.0, .value = 0.5},
  });
  EXPECT_FALSE(two_same.is_constant());
  ASSERT_EQ(two_same.keyframes.size(), std::size_t{2});
  EXPECT_NEAR(two_same.keyframes[0].t, 0.0, 1e-12);
  EXPECT_NEAR(two_same.keyframes[1].t, 1000.0, 1e-12);

  // 同一 t 保留最后一条
  AnimTrack<double> dup = AnimTrack<double>::from_keyframes({
      AnimKeyframe<double>{.t = 0.0, .value = 1.0},
      AnimKeyframe<double>{.t = 0.0, .value = 2.0},
      AnimKeyframe<double>{.t = 100.0, .value = 4.0},
  });
  ASSERT_EQ(dup.keyframes.size(), std::size_t{2});
  EXPECT_NEAR(dup.eval(0.0), 2.0, 1e-12);
  EXPECT_NEAR(dup.eval(50.0), 3.0, 1e-12);
}

TEST(AnimTrack, EasingModesAndBezierOvershoot) {
  // linear + hold + ease_in_out + bezier overshoot
  AnimTrack<double> track = AnimTrack<double>::from_keyframes({
      AnimKeyframe<double>{.t = 0.0, .value = 0.0, .easing = EasingKind::linear},
      AnimKeyframe<double>{.t = 100.0, .value = 10.0, .easing = EasingKind::hold},
      AnimKeyframe<double>{.t = 200.0, .value = 20.0, .easing = EasingKind::ease_in_out},
      AnimKeyframe<double>{.t = 300.0, .value = 30.0, .easing = EasingKind::bezier, .ease = {0.2F, 1.5F, 0.8F, 1.5F}},
      AnimKeyframe<double>{.t = 400.0, .value = 40.0},
  });

  // 首尾 clamp
  EXPECT_NEAR(track.eval(-50.0), 0.0, 1e-9);
  EXPECT_NEAR(track.eval(500.0), 40.0, 1e-9);
  // linear
  EXPECT_NEAR(track.eval(50.0), 5.0, 1e-9);
  // hold
  EXPECT_NEAR(track.eval(199.9), 10.0, 1e-9);
  EXPECT_NEAR(track.eval(200.0), 20.0, 1e-9);
  // ease_in_out 对称中点
  EXPECT_NEAR(track.eval(250.0), 25.0, 1e-4);
  // ease_in_out 早期比线性慢
  EXPECT_TRUE(track.eval(225.0) < 22.5);
  // bezier 过冲（y1=y2=1.5 -> 中点超过目标值 40）
  EXPECT_TRUE(track.eval(350.0) > 40.0);
}

TEST(AnimTrack, ValueGraphHandlesSupportEqualEndpointsArchCurve) {
  // v0 == v1 == 0.0，但控制柄向上抬起 dv = +1.0 -> 中点明显拱起，这是归一化 ease 无法表达的。
  AnimKeyframe<double> k0;
  k0.t = 0.0;
  k0.value = 0.0;
  k0.easing = EasingKind::handles;
  k0.out_dt = 300.0;
  k0.out_dv = 1.0;

  AnimKeyframe<double> k1;
  k1.t = 1000.0;
  k1.value = 0.0;
  k1.in_dt = -300.0;
  k1.in_dv = 1.0;

  AnimTrack<double> arch = AnimTrack<double>::from_keyframes({k0, k1});
  EXPECT_NEAR(arch.eval(0.0), 0.0, 1e-9);
  EXPECT_NEAR(arch.eval(1000.0), 0.0, 1e-9);
  // 对称三次贝塞尔中点 s=0.5 时 B(0.5) = 0.75 * 1.0 = 0.75
  EXPECT_NEAR(arch.eval(500.0), 0.75, 1e-5);
}

TEST(AnimTrack, Int64BigNumberAndBoolInterpolators) {
  // int64 连续量化
  AnimTrack<std::int64_t> counter = AnimTrack<std::int64_t>::from_keyframes({
      AnimKeyframe<std::int64_t>{.t = 0.0, .value = 0},
      AnimKeyframe<std::int64_t>{.t = 1000.0, .value = 100},
  });
  EXPECT_EQ(counter.eval(254.0), std::int64_t{25});
  EXPECT_EQ(counter.eval(256.0), std::int64_t{26});

  // BigNumber 超过 double 53-bit 精度的大数精确插值
  const auto big_a = BigNumber::from_string("100000000000000000000000000");  // 10^26
  const auto big_b = BigNumber::from_string("100000000000000000000000100");  // 10^26 + 100
  ASSERT_TRUE(big_a.has_value());
  ASSERT_TRUE(big_b.has_value());
  AnimTrack<BigNumber> big_track = AnimTrack<BigNumber>::from_keyframes({
      AnimKeyframe<BigNumber>{.t = 0.0, .value = *big_a},
      AnimKeyframe<BigNumber>{.t = 1000.0, .value = *big_b},
  });
  EXPECT_EQ(big_track.eval(500.0).to_string(), std::string("100000000000000000000000050"));
  EXPECT_EQ(big_track.eval(250.0).to_string(), std::string("100000000000000000000000025"));

  // bool
  AnimTrack<bool> flag = AnimTrack<bool>::from_keyframes({
      AnimKeyframe<bool>{.t = 0.0, .value = false},
      AnimKeyframe<bool>{.t = 500.0, .value = true},
  });
  EXPECT_FALSE(flag.eval(499.0));
  EXPECT_TRUE(flag.eval(500.0));
}

TEST(AnimTrack, VecSpatialPathAndColorSpaces) {
  // Vec2 空间弧线 + 弧长参数化
  AnimKeyframe<Vec2> p0;
  p0.t = 0.0;
  p0.value = Vec2{0.0, 0.0};
  p0.has_spatial = true;
  p0.out_spatial = Vec2{0.0, 100.0};

  AnimKeyframe<Vec2> p1;
  p1.t = 1000.0;
  p1.value = Vec2{100.0, 0.0};
  p1.has_spatial = true;
  p1.in_spatial = Vec2{0.0, 100.0};

  AnimTrack<Vec2> path = AnimTrack<Vec2>::from_keyframes({p0, p1});
  const Vec2 mid = path.eval(500.0);
  EXPECT_NEAR(mid.x, 50.0, 0.5);
  EXPECT_NEAR(mid.y, 75.0, 0.5);

  // ColorRGBA: linear_rgba vs srgb vs oklab vs hsv
  const ColorRGBA red{1.0F, 0.0F, 0.0F, 1.0F};
  const ColorRGBA green{0.0F, 1.0F, 0.0F, 1.0F};

  AnimTrack<ColorRGBA> c_lin = AnimTrack<ColorRGBA>::from_keyframes({
      AnimKeyframe<ColorRGBA>{.t = 0.0, .value = red, .mode = static_cast<std::uint8_t>(ColorInterpMode::linear_rgba)},
      AnimKeyframe<ColorRGBA>{.t = 1000.0, .value = green},
  });
  const ColorRGBA mid_lin = c_lin.eval(500.0);
  // Linear RGB 中点转换回 sRGB 应明显亮于 0.5（约 0.735）
  EXPECT_TRUE(mid_lin.r > 0.7F && mid_lin.g > 0.7F);

  AnimTrack<ColorRGBA> c_hsv = AnimTrack<ColorRGBA>::from_keyframes({
      AnimKeyframe<ColorRGBA>{.t = 0.0, .value = red, .mode = static_cast<std::uint8_t>(ColorInterpMode::hsv)},
      AnimKeyframe<ColorRGBA>{.t = 1000.0, .value = green},
  });
  const ColorRGBA mid_hsv = c_hsv.eval(500.0);
  // HSV 红->绿中点为纯黄 (1, 1, 0)
  EXPECT_NEAR(mid_hsv.r, 1.0F, 1e-4F);
  EXPECT_NEAR(mid_hsv.g, 1.0F, 1e-4F);
  EXPECT_NEAR(mid_hsv.b, 0.0F, 1e-4F);

  AnimTrack<ColorRGBA> c_oklab = AnimTrack<ColorRGBA>::from_keyframes({
      AnimKeyframe<ColorRGBA>{.t = 0.0, .value = red, .mode = static_cast<std::uint8_t>(ColorInterpMode::oklab)},
      AnimKeyframe<ColorRGBA>{.t = 1000.0, .value = green},
  });
  const ColorRGBA mid_ok = c_oklab.eval(500.0);
  EXPECT_TRUE(mid_ok.r > 0.5F && mid_ok.g > 0.5F && mid_ok.b < 0.2F);
}

TEST(AnimTrack, StringInterpolatorsHoldPrefixEditLex) {
  // prefix（UTF-8 中文打字机）
  AnimTrack<std::string> typewriter = AnimTrack<std::string>::from_keyframes({
      AnimKeyframe<std::string>{.t = 0.0, .value = "", .mode = static_cast<std::uint8_t>(StringInterpMode::prefix)},
      AnimKeyframe<std::string>{.t = 1000.0, .value = "你好世界"},
  });
  EXPECT_EQ(typewriter.eval(0.0), std::string(""));
  EXPECT_EQ(typewriter.eval(500.0), std::string("你好"));
  EXPECT_EQ(typewriter.eval(1000.0), std::string("你好世界"));

  // edit（Levenshtein 编辑步进：cat -> dog 需要 3 步）
  AnimTrack<std::string> edit_track = AnimTrack<std::string>::from_keyframes({
      AnimKeyframe<std::string>{.t = 0.0, .value = "cat", .mode = static_cast<std::uint8_t>(StringInterpMode::edit)},
      AnimKeyframe<std::string>{.t = 300.0, .value = "dog"},
  });
  EXPECT_EQ(edit_track.eval(0.0), std::string("cat"));
  EXPECT_EQ(edit_track.eval(100.0), std::string("dat"));
  EXPECT_EQ(edit_track.eval(200.0), std::string("dot"));
  EXPECT_EQ(edit_track.eval(300.0), std::string("dog"));

  // lex（ASCII 字符滚动：A -> E 中点为 C）
  AnimTrack<std::string> lex_track = AnimTrack<std::string>::from_keyframes({
      AnimKeyframe<std::string>{.t = 0.0, .value = "A", .mode = static_cast<std::uint8_t>(StringInterpMode::lex)},
      AnimKeyframe<std::string>{.t = 1000.0, .value = "E"},
  });
  EXPECT_EQ(lex_track.eval(500.0), std::string("C"));
}

TEST(AnimTrack, ExplicitAnimValueTypeAndEvaluation) {
  AnimValue v_color = AnimTrack<ColorRGBA>(ColorRGBA{0.2F, 0.4F, 0.6F, 1.0F});
  EXPECT_EQ(yacut::core::anim_value_type(v_color), AnimValueType::color_rgba);
  EXPECT_EQ(yacut::core::anim_value_type_name(AnimValueType::color_rgba), std::string_view("rgba"));
  EXPECT_EQ(yacut::core::parse_anim_value_type("bignumber"), AnimValueType::big_number);

  const EvaluatedValue ev = yacut::core::eval_anim_value(v_color, 100.0);
  EXPECT_EQ(yacut::core::evaluated_value_type(ev), AnimValueType::color_rgba);
  EXPECT_NEAR(std::get<ColorRGBA>(ev).b, 0.6F, 1e-6F);
}

TEST(AnimTrack, DraftJsonAnimKeyframesRoundTripAndRenderPlanEvaluation) {
  constexpr std::string_view kDraft = R"json({
    "version": 1,
    "canvas": {"width": 1000, "height": 500},
    "assets": {"a1": "media/a.mp4"},
    "tracks": [
      {"id": "v1", "kind": "video", "clips": [
        {"id": "c1", "type": "video", "asset": "a1",
         "timeline": {"start": 1000, "end": 3000},
         "source": {"in": 0}}
      ]}
    ],
    "params": {
      "clips": {
        "c1": {
          "x": {
            "keyframes": [
              {"t": 0,    "v": 0.0, "easing": "linear"},
              {"t": 2000, "v": 0.5}
            ]
          },
          "scale": {
            "keyframes": [
              {"t": 0,    "v": 1.0, "easing": "handles", "out_handle": [600, 0.5]},
              {"t": 2000, "v": 1.0, "in_handle": [-600, 0.5]}
            ]
          }
        }
      }
    }
  })json";

  const auto parsed = yacut::draft::parse_draft(kDraft);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(parsed.value().warnings.empty());

  // 序列化往返无损，且常量字段仍输出标量、关键帧字段输出 keyframes 对象。
  const std::string encoded = yacut::draft::serialize_draft(parsed.value().document);
  const auto reparsed = yacut::draft::parse_draft(encoded);
  ASSERT_TRUE(reparsed.has_value());
  EXPECT_TRUE(reparsed.value().document == parsed.value().document);

  // 编译并驱动 CachedRenderPlanBuilder 在不同 pts 下求值（验证局部时间 pts - timeline_start）。
  PathResolver paths{"/project"};
  OkOpener opener;
  const auto compiled = yacut::draft::compile_draft(parsed.value().document, paths, opener);
  ASSERT_TRUE(compiled.has_value());

  auto spec = std::make_shared<SequenceSpec>();
  spec->timeline = std::make_shared<yacut::core::Timeline>(compiled.value().timeline);
  spec->canvas_width = 1000;
  spec->canvas_height = 500;

  CachedRenderPlanBuilder builder;
  // pts = 1000ms -> clip local_t = 0ms -> x = 0px, scale = 1.0
  const RenderPlan p0 =
      builder.build(spec, Timestamp{std::chrono::milliseconds(1000)}, &compiled.value().effect_params);
  // pts = 2000ms -> clip local_t = 1000ms（缓存命中路径！）-> x = 0.25 * 1000 = 250px, scale = 1.375
  const RenderPlan p1 =
      builder.build(spec, Timestamp{std::chrono::milliseconds(2000)}, &compiled.value().effect_params);
  // pts = 2999ms -> clip local_t = 1999ms -> x ≈ 500px
  const RenderPlan p2 =
      builder.build(spec, Timestamp{std::chrono::milliseconds(2999)}, &compiled.value().effect_params);

  EXPECT_EQ(builder.cache_hits(), std::uint64_t{2});

  auto extract_xf = [](const RenderPlan& plan) {
    const auto& comp = std::get<CompositorOp>(plan.nodes[plan.root].op);
    return comp.layers.front().transform;
  };
  EXPECT_NEAR(extract_xf(p0).translate_x, 0.0, 1e-6);
  EXPECT_NEAR(extract_xf(p0).scale_x, 1.0, 1e-6);
  EXPECT_NEAR(extract_xf(p1).translate_x, 250.0, 1e-6);
  EXPECT_NEAR(extract_xf(p1).scale_x, 1.375, 1e-5);
  EXPECT_NEAR(extract_xf(p2).translate_x, 499.75, 1e-3);
}
