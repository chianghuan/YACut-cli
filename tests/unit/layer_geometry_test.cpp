// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

#include "support/test_framework.hpp"
#include "yacut/core/layer_geometry.hpp"
#include "yacut/editor/editor.hpp"

namespace {

using yacut::core::LayerBounds;
using yacut::core::LayerCrop;
using yacut::core::LayerTransform;
using yacut::core::Status;
using yacut::core::Timestamp;
using yacut::core::Vec2;
using yacut::draft::AssetOpener;
using yacut::editor::ClipBounds;
using yacut::editor::EditorConfig;
using yacut::editor::YACutEditor;

class StubOpener final : public AssetOpener {
 public:
  Status open(std::string_view, std::string_view) override { return {}; }
};

}  // namespace

TEST(LayerGeometry, ComputeBoundsWithLetterboxCropAndRotation) {
  // 1) 等比适配：1000x1000 源图放进 1000x500 画布 -> fit=0.5, 居中 [250, 750] x [0, 500]
  const LayerBounds fitted =
      yacut::core::compute_layer_bounds(1000, 1000, 1000, 500, LayerTransform{});
  EXPECT_FALSE(fitted.clipped_empty);
  EXPECT_NEAR(fitted.min_x, 250.0, 1e-6);
  EXPECT_NEAR(fitted.max_x, 750.0, 1e-6);
  EXPECT_NEAR(fitted.min_y, 0.0, 1e-6);
  EXPECT_NEAR(fitted.max_y, 500.0, 1e-6);
  EXPECT_TRUE(yacut::core::point_in_obb(fitted, Vec2{500.0, 250.0}));
  EXPECT_FALSE(yacut::core::point_in_obb(fitted, Vec2{100.0, 250.0}));

  // 2) 四边裁剪：各裁 25% -> 中心一半区域
  const LayerBounds cropped = yacut::core::compute_layer_bounds(
      1000, 500, 1000, 500, LayerTransform{}, LayerCrop{0.25, 0.25, 0.25, 0.25});
  EXPECT_FALSE(cropped.clipped_empty);
  EXPECT_NEAR(cropped.min_x, 250.0, 1e-6);
  EXPECT_NEAR(cropped.max_x, 750.0, 1e-6);
  EXPECT_NEAR(cropped.min_y, 125.0, 1e-6);
  EXPECT_NEAR(cropped.max_y, 375.0, 1e-6);

  // 3) 45° 旋转后的 OBB 精确点选：角落空白处应在 AABB 内但不在 OBB 内
  const LayerBounds rotated = yacut::core::compute_layer_bounds(
      200, 200, 200, 200, LayerTransform{}, LayerCrop{}, 45.0, Vec2{0.5, 0.5});
  EXPECT_FALSE(rotated.clipped_empty);
  EXPECT_TRUE(yacut::core::point_in_obb(rotated, Vec2{100.0, 100.0}));
  // AABB 左上角在中心外侧，不在旋转后的菱形 OBB 内
  EXPECT_FALSE(yacut::core::point_in_obb(rotated, Vec2{rotated.min_x + 2.0, rotated.min_y + 2.0}));
}

TEST(LayerGeometry, EditorQueryClipBoundsHitTestAndAllLayersWithKeyframes) {
  auto opener = std::make_shared<StubOpener>();
  EditorConfig cfg;
  cfg.resource_root = "/project";
  cfg.asset_opener = opener;
  cfg.prefer_gpu = false;
  auto created = YACutEditor::create(cfg);
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();

  // 底图 v_bg (layer=0) 铺满 1000x500；画中画 v_pip (layer=1) 0.5x 缩放，x 从 0.0 -> 0.5 线性移动。
  constexpr std::string_view kDraft = R"json({
    "version": 2,
    "canvas": {"width": 1000, "height": 500},
    "assets": {"a1": "media/bg.mp4", "a2": "media/pip.mp4"},
    "tracks": [
      {"id": "v_bg", "kind": "video", "clips": [
        {"id": "bg", "type": "video", "asset": "a1", "layer": 0,
         "timeline": {"start": 0, "end": 4000}, "source": {"in": 0}}
      ]},
      {"id": "v_pip", "kind": "video", "clips": [
        {"id": "pip", "type": "video", "asset": "a2", "layer": 1,
         "timeline": {"start": 1000, "end": 3000}, "source": {"in": 0}}
      ]}
    ],
    "params": {
      "clips": {
        "pip": {
          "scale": 0.5,
          "x": {"keyframes": [{"t": 0, "v": 0.0}, {"t": 2000, "v": 0.5}]},
          "y": 0.0
        }
      }
    }
  })json";

  ASSERT_TRUE(editor.load(kDraft).ok());

  // t = 500ms：pip 尚未出现 -> 单查返回 nullopt，全层仅 1 个 bg，点击 (0.1, 0.1) 命中 bg。
  EXPECT_FALSE(editor.query_clip_bounds("pip", Timestamp{std::chrono::milliseconds(500)}).has_value());
  const auto layers_500 = editor.query_layer_bounds(Timestamp{std::chrono::milliseconds(500)});
  ASSERT_EQ(layers_500.size(), std::size_t{1});
  EXPECT_EQ(layers_500[0].clip_id, std::string("bg"));

  // t = 1000ms（pip local_t=0ms）：pip 在 [0, 500] x [0, 250]
  const auto pip_1000 =
      editor.query_clip_bounds("v_pip", "pip", Timestamp{std::chrono::milliseconds(1000)});
  ASSERT_TRUE(pip_1000.has_value());
  EXPECT_NEAR(pip_1000->bounds.min_x, 0.0, 1e-6);
  EXPECT_NEAR(pip_1000->bounds.max_x, 500.0, 1e-6);
  EXPECT_NEAR(pip_1000->bounds.min_y, 0.0, 1e-6);
  EXPECT_NEAR(pip_1000->bounds.max_y, 250.0, 1e-6);

  // t = 2000ms（pip local_t=1000ms）：x=0.25 -> 平移 250px -> pip 在 [250, 750] x [0, 250]
  const auto pip_2000 = editor.query_clip_bounds("pip", Timestamp{std::chrono::milliseconds(2000)});
  ASSERT_TRUE(pip_2000.has_value());
  EXPECT_NEAR(pip_2000->bounds.min_x, 250.0, 1e-6);
  EXPECT_NEAR(pip_2000->bounds.max_x, 750.0, 1e-6);

  // 点击拾取：t=2000ms 时 (0.5, 0.2) 命中顶层 pip，(0.1, 0.2) 穿透命中底层 bg
  const auto hit_pip = editor.hit_test(Timestamp{std::chrono::milliseconds(2000)}, 0.5, 0.2);
  ASSERT_TRUE(hit_pip.has_value());
  EXPECT_EQ(hit_pip->clip_id, std::string("pip"));

  const auto hit_bg = editor.hit_test(Timestamp{std::chrono::milliseconds(2000)}, 0.1, 0.2);
  ASSERT_TRUE(hit_bg.has_value());
  EXPECT_EQ(hit_bg->clip_id, std::string("bg"));

  // 全层查询按 layer 从顶到底排序：[pip, bg]
  const auto all_2000 = editor.query_layer_bounds(Timestamp{std::chrono::milliseconds(2000)});
  ASSERT_EQ(all_2000.size(), std::size_t{2});
  EXPECT_EQ(all_2000[0].clip_id, std::string("pip"));
  EXPECT_EQ(all_2000[1].clip_id, std::string("bg"));

  // 并发线程安全验证：工作线程持续查询包围盒，主线程高频热更 L1 params，无竞态无崩溃。
  std::atomic<bool> stop{false};
  std::thread reader([&]() {
    while (!stop.load(std::memory_order_relaxed)) {
      const auto b = editor.query_clip_bounds("pip", Timestamp{std::chrono::milliseconds(2000)});
      EXPECT_TRUE(b.has_value());
      static_cast<void>(editor.hit_test(Timestamp{std::chrono::milliseconds(2000)}, 0.5, 0.2));
    }
  });
  for (int i = 0; i < 60; ++i) {
    const double x = static_cast<double>(i % 10) * 0.05;
    ASSERT_TRUE(editor
                    .update_params(std::string(R"json({"clips":{"pip":{"x":)json") +
                                   std::to_string(x) + R"json(}}})json")
                    .ok());
  }
  stop.store(true, std::memory_order_relaxed);
  reader.join();
}
