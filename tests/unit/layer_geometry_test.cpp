// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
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
    "version": 1,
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

  // t = 1000ms（pip local_t=0ms，默认中心锚点 0.5, 0.5）：pip 居中在 [250, 750] x [125, 375]
  const auto pip_1000 =
      editor.query_clip_bounds("v_pip", "pip", Timestamp{std::chrono::milliseconds(1000)});
  ASSERT_TRUE(pip_1000.has_value());
  EXPECT_NEAR(pip_1000->bounds.min_x, 250.0, 1e-6);
  EXPECT_NEAR(pip_1000->bounds.max_x, 750.0, 1e-6);
  EXPECT_NEAR(pip_1000->bounds.min_y, 125.0, 1e-6);
  EXPECT_NEAR(pip_1000->bounds.max_y, 375.0, 1e-6);

  // t = 2000ms（pip local_t=1000ms）：x=0.25 -> 平移 +250px -> pip 在 [500, 1000] x [125, 375]
  const auto pip_2000 = editor.query_clip_bounds("pip", Timestamp{std::chrono::milliseconds(2000)});
  ASSERT_TRUE(pip_2000.has_value());
  EXPECT_NEAR(pip_2000->bounds.min_x, 500.0, 1e-6);
  EXPECT_NEAR(pip_2000->bounds.max_x, 1000.0, 1e-6);
  EXPECT_NEAR(pip_2000->bounds.min_y, 125.0, 1e-6);
  EXPECT_NEAR(pip_2000->bounds.max_y, 375.0, 1e-6);

  // 点击拾取：t=2000ms 时 (0.75, 0.5) 命中顶层 pip，(0.2, 0.5) 穿透命中底层 bg
  const auto hit_pip = editor.hit_test(Timestamp{std::chrono::milliseconds(2000)}, 0.75, 0.5);
  ASSERT_TRUE(hit_pip.has_value());
  EXPECT_EQ(hit_pip->clip_id, std::string("pip"));

  const auto hit_bg = editor.hit_test(Timestamp{std::chrono::milliseconds(2000)}, 0.2, 0.5);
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

TEST(LayerGeometry, PhaseBFieldsRoundTripDefaultLayerHasAudioAndPreviewDrafts) {
  // 1) 验证 has_audio=false、默认轨道下标 layer 继承、rotation/anchor/opacity/crop 往返与 L1 音频热更。
  constexpr std::string_view kPhaseBDraft = R"json({
    "version": 1,
    "canvas": {"width": 640, "height": 360},
    "assets": {"a1": "media/a.mp4", "a2": "media/b.mp4", "bgm": "media/bgm.m4a"},
    "tracks": [
      {"id": "v0", "kind": "video", "clips": [
        {"id": "c0", "type": "video", "asset": "a1", "has_audio": false,
         "timeline": {"start": 0, "end": 3000}, "source": {"in": 0}}
      ]},
      {"id": "v1", "kind": "video", "clips": [
        {"id": "c1", "type": "video", "asset": "a2",
         "timeline": {"start": 0, "end": 3000}, "source": {"in": 0}}
      ]},
      {"id": "au", "kind": "audio", "clips": [
        {"id": "m1", "type": "audio", "asset": "bgm",
         "timeline": {"start": 0, "end": 3000}, "source": {"in": 0}}
      ]}
    ],
    "params": {
      "tracks": {
        "au": {"volume": {"keyframes": [{"t": 0, "v": 1.0}, {"t": 2000, "v": 0.2}]}}
      },
      "clips": {
        "c1": {
          "scale": 0.5,
          "rotation": {"keyframes": [{"t": 0, "v": 0.0}, {"t": 1000, "v": 90.0}]},
          "anchor_x": 0.25,
          "anchor_y": 0.75,
          "opacity": {"keyframes": [{"t": 0, "v": 0.2}, {"t": 1000, "v": 1.0}]},
          "crop_left": 0.1,
          "crop_right": 0.2,
          "crop_top": 0.05,
          "crop_bottom": 0.15
        }
      }
    }
  })json";

  const auto parsed = yacut::draft::parse_draft(kPhaseBDraft);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(parsed.value().warnings.empty());
  const auto& tracks = parsed.value().document.topology->tracks;
  ASSERT_EQ(tracks.size(), std::size_t{3});
  // 默认 layer 继承轨道下标：v0 -> 0, v1 -> 1
  EXPECT_EQ(tracks[0].clips[0].layer, std::uint32_t{0});
  EXPECT_FALSE(tracks[0].clips[0].has_audio);
  EXPECT_EQ(tracks[1].clips[0].layer, std::uint32_t{1});
  EXPECT_TRUE(tracks[1].clips[0].has_audio);

  // 序列化往返无损
  const std::string encoded = yacut::draft::serialize_draft(parsed.value().document);
  const auto reparsed = yacut::draft::parse_draft(encoded);
  ASSERT_TRUE(reparsed.has_value());
  EXPECT_TRUE(reparsed.value().document == parsed.value().document);

  // 加载到 Editor：验证 L1 音频音量/静音热更直接命中 l1_params（不重建），且 EffectParams 求值精确。
  auto opener = std::make_shared<StubOpener>();
  EditorConfig cfg;
  cfg.resource_root = "/project";
  cfg.asset_opener = opener;
  cfg.prefer_gpu = false;
  auto created = YACutEditor::create(cfg);
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(kPhaseBDraft).ok());

  const auto ep = editor.effect_params().acquire();
  ASSERT_TRUE(ep != nullptr);
  const auto au_track = editor.id_registry().find_track("au");
  const auto m1_clip = editor.id_registry().find_clip(
      yacut::draft::DraftIdRegistry::make_clip_key({}, "au", "m1"));
  ASSERT_TRUE(au_track.has_value() && m1_clip.has_value());
  EXPECT_TRUE(ep->is_audio_animated(*au_track, *m1_clip));
  const auto g_mid = ep->eval_audio_gain(*au_track, *m1_clip, 1000.0, 1000.0);
  ASSERT_TRUE(g_mid.has_value());
  EXPECT_NEAR(*g_mid, 0.6F, 1e-4F);

  // 音频 mute 热更：走 l1_params 快路径，gain 立即归零。
  ASSERT_TRUE(editor.update_params(R"json({"tracks":{"au":{"mute":true}}})json").ok());
  EXPECT_EQ(editor.last_change_level(), yacut::draft::DraftChangeLevel::l1_params);
  const auto ep2 = editor.effect_params().acquire();
  ASSERT_TRUE(ep2 != nullptr);
  const auto g_muted = ep2->eval_audio_gain(*au_track, *m1_clip, 1000.0, 1000.0);
  ASSERT_TRUE(g_muted.has_value());
  EXPECT_NEAR(*g_muted, 0.0F, 1e-6F);

  // 2) 验证基于草稿 9 生成的 3 份 Phase B 预览草稿（14/15/16）全部零警告解析与往返无损。
  const char* kDraftFiles[] = {
      "tests/data/drafts/14-preview-phase-b-transform-rotation-720p.json",
      "tests/data/drafts/15-preview-phase-b-crop-opacity-720p.json",
      "tests/data/drafts/16-preview-phase-b-audio-ducking-720p.json",
  };
  for (const char* rel : kDraftFiles) {
    const std::filesystem::path p = std::filesystem::path(YACUT_SOURCE_DIR) / rel;
    ASSERT_TRUE(std::filesystem::exists(p));
    std::ifstream in(p, std::ios::binary);
    ASSERT_TRUE(in.good());
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const auto d = yacut::draft::parse_draft(text);
    ASSERT_TRUE(d.has_value());
    EXPECT_TRUE(d.value().warnings.empty());
    const auto rt = yacut::draft::parse_draft(yacut::draft::serialize_draft(d.value().document));
    ASSERT_TRUE(rt.has_value());
    EXPECT_TRUE(rt.value().document == d.value().document);
  }
}

TEST(LayerGeometry, FlipXAndFlipYReflectInPlaceAndRoundTrip) {
  LayerTransform lt{};
  lt.flip_x = true;
  lt.flip_y = false;
  const auto m = yacut::core::fit_transform_matrix(lt, 200, 100, 200, 100);
  // 水平原位镜像：sx = -1, tx = 200；源点 (0,0) -> (200,0)，(200,0) -> (0,0)，中心 (100,50) 不变。
  EXPECT_NEAR(m[0], -1.0F, 1e-5F);
  EXPECT_NEAR(m[5], 1.0F, 1e-5F);
  EXPECT_NEAR(m[12], 200.0F, 1e-5F);
  EXPECT_NEAR(m[13], 0.0F, 1e-5F);

  const auto b = yacut::core::compute_layer_bounds(200, 100, 200, 100, lt);
  EXPECT_FALSE(b.clipped_empty);
  EXPECT_NEAR(b.min_x, 0.0, 1e-5);
  EXPECT_NEAR(b.max_x, 200.0, 1e-5);
  EXPECT_NEAR(b.min_y, 0.0, 1e-5);
  EXPECT_NEAR(b.max_y, 100.0, 1e-5);
  EXPECT_TRUE(yacut::core::point_in_obb(b, Vec2{100.0, 50.0}));
  EXPECT_FALSE(yacut::core::point_in_obb(b, Vec2{250.0, 50.0}));

  constexpr std::string_view kDraft = R"json({
    "version": 1,
    "canvas": {"width": 640, "height": 360},
    "assets": {"a1": "media/a.mp4"},
    "tracks": [
      {"id": "v0", "kind": "video", "clips": [
        {"id": "c0", "type": "video", "asset": "a1",
         "timeline": {"start": 0, "end": 1000}, "source": {"in": 0}}
      ]}
    ],
    "params": {"clips": {"c0": {"flip_x": true, "flip_y": true}}}
  })json";
  const auto parsed = yacut::draft::parse_draft(kDraft);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(parsed.value().warnings.empty());
  const auto& cp = parsed.value().document.params->clip_params("v0", "c0");
  EXPECT_TRUE(cp.transform.flip_x);
  EXPECT_TRUE(cp.transform.flip_y);

  const auto rt = yacut::draft::parse_draft(yacut::draft::serialize_draft(parsed.value().document));
  ASSERT_TRUE(rt.has_value());
  EXPECT_TRUE(rt.value().document == parsed.value().document);
}

TEST(LayerGeometry, NativeSizeNoDoubleScaleWithTexScaleAndLogicalCanvas) {
  using yacut::core::LayerGeometryOptions;
  using yacut::core::LayerSizingMode;

  // 1) 200x50 纹理在 1920x1080 画布上以 native_size 居中，不被拉伸撑满画布。
  LayerGeometryOptions opts;
  opts.sizing_mode = LayerSizingMode::native_size;
  opts.tex_scale = 1.0;
  const LayerBounds base =
      yacut::core::compute_layer_bounds(200, 50, 1920, 1080, LayerTransform{}, LayerCrop{}, opts);
  EXPECT_FALSE(base.clipped_empty);
  EXPECT_NEAR(base.min_x, 860.0, 1e-4);
  EXPECT_NEAR(base.max_x, 1060.0, 1e-4);
  EXPECT_NEAR(base.min_y, 515.0, 1e-4);
  EXPECT_NEAR(base.max_y, 565.0, 1e-4);
  EXPECT_NEAR(base.anchor.x, 960.0, 1e-4);
  EXPECT_NEAR(base.anchor.y, 540.0, 1e-4);

  // 2) 防双重缩放：2x 过采样纹理 (400x100, tex_scale=2.0) 叠加 scale=2.0 -> 屏幕尺寸为 400x100，而非 800x200。
  LayerTransform scaled{};
  scaled.scale_x = 2.0;
  scaled.scale_y = 2.0;
  opts.tex_scale = 2.0;
  const LayerBounds zoomed =
      yacut::core::compute_layer_bounds(400, 100, 1920, 1080, scaled, LayerCrop{}, opts);
  EXPECT_FALSE(zoomed.clipped_empty);
  EXPECT_NEAR(zoomed.width(), 400.0, 1e-4);
  EXPECT_NEAR(zoomed.height(), 100.0, 1e-4);
  EXPECT_NEAR(zoomed.min_x, 760.0, 1e-4);
  EXPECT_NEAR(zoomed.max_x, 1160.0, 1e-4);

  // 3) 逻辑画布 960x540 -> 物理画布 1920x1080：逻辑位移 (100, -50) 换算为物理偏移 (200, -100)。
  LayerTransform moved{};
  moved.translate_x = 100.0;
  moved.translate_y = -50.0;
  moved.rotation_deg = 90.0;
  moved.flip_x = true;
  opts.tex_scale = 1.0;
  opts.logical_canvas_width = 960;
  opts.logical_canvas_height = 540;
  const LayerBounds rot =
      yacut::core::compute_layer_bounds(200, 50, 1920, 1080, moved, LayerCrop{}, opts);
  EXPECT_FALSE(rot.clipped_empty);
  EXPECT_NEAR(rot.anchor.x, 1160.0, 1e-4);
  EXPECT_NEAR(rot.anchor.y, 440.0, 1e-4);
  // 顺时针旋转 90° 后宽 50 高 200。
  EXPECT_NEAR(rot.width(), 50.0, 1e-4);
  EXPECT_NEAR(rot.height(), 200.0, 1e-4);
}

TEST(LayerGeometry, NativeSizeContentRectInsetAnchorCompensationAndHitTest) {
  using yacut::core::LayerGeometryOptions;
  using yacut::core::LayerSizingMode;

  // 紧凑内容 200x100 + 不对称特效外扩 (left=40, right=20, top=10, bottom=30) -> 纹理 260x140。
  const Vec2 padded_anchor =
      yacut::core::compute_padded_anchor(0.5, 0.5, 200.0, 100.0, 40.0, 20.0, 10.0, 30.0);
  EXPECT_NEAR(padded_anchor.x, 140.0 / 260.0, 1e-6);
  EXPECT_NEAR(padded_anchor.y, 60.0 / 140.0, 1e-6);

  LayerGeometryOptions opts;
  opts.sizing_mode = LayerSizingMode::native_size;
  opts.tex_scale = 1.0;
  opts.content_rect = LayerCrop{40.0 / 260.0, 10.0 / 140.0, 20.0 / 260.0, 30.0 / 140.0};

  const LayerBounds tight =
      yacut::core::compute_layer_bounds(260, 140, 1000, 600, LayerTransform{}, LayerCrop{}, opts);
  EXPECT_FALSE(tight.clipped_empty);
  // 锚点仍精确落在画布中心 (500, 300)，紧凑 OBB 严格包住 200x100 文字区 [400, 600] x [250, 350]。
  EXPECT_NEAR(tight.anchor.x, 500.0, 1e-4);
  EXPECT_NEAR(tight.anchor.y, 300.0, 1e-4);
  EXPECT_NEAR(tight.min_x, 400.0, 1e-4);
  EXPECT_NEAR(tight.max_x, 600.0, 1e-4);
  EXPECT_NEAR(tight.min_y, 250.0, 1e-4);
  EXPECT_NEAR(tight.max_y, 350.0, 1e-4);

  // 点击文字中心命中，点击左侧透明特效外扩留白区 (380, 300) 不命中。
  EXPECT_TRUE(yacut::core::point_in_obb(tight, Vec2{500.0, 300.0}));
  EXPECT_FALSE(yacut::core::point_in_obb(tight, Vec2{380.0, 300.0}));
}

TEST(LayerGeometry, CenterPunchInPreservesCenterAcrossMatchedAndMismatchedAspects) {
  // 1) 同比例 1.12x 推镜（1920x1080 -> 1920x1080，默认 anchor=(0.5, 0.5)，x=0, y=0）：中心严格不动。
  LayerTransform punch{};
  punch.scale_x = 1.12;
  punch.scale_y = 1.12;
  const LayerBounds b_same = yacut::core::compute_layer_bounds(1920, 1080, 1920, 1080, punch);
  EXPECT_NEAR((b_same.min_x + b_same.max_x) * 0.5, 960.0, 1e-4);
  EXPECT_NEAR((b_same.min_y + b_same.max_y) * 0.5, 540.0, 1e-4);
  EXPECT_NEAR(b_same.min_x, -1920.0 * 0.06, 1e-3);
  EXPECT_NEAR(b_same.max_x, 1920.0 * 1.06, 1e-3);

  // 2) 异构画幅 3-Zone 竖屏推镜（1920x1080 横屏放进 1080x1920 竖屏，scale=1.15，x=0, y=0）：
  //    中心仍严格锁定在竖屏画布正中心 (540, 960)，不再因 fit_y * scale_y 向下漂移。
  LayerTransform v_punch{};
  v_punch.scale_x = 1.15;
  v_punch.scale_y = 1.15;
  const LayerBounds b_vert = yacut::core::compute_layer_bounds(1920, 1080, 1080, 1920, v_punch);
  EXPECT_NEAR((b_vert.min_x + b_vert.max_x) * 0.5, 540.0, 1e-4);
  EXPECT_NEAR((b_vert.min_y + b_vert.max_y) * 0.5, 960.0, 1e-4);

  // 3) 眼神线锚点推镜（anchor_y = 0.35）：源画面 y = 0.35 * 1080 处在推镜前后像素坐标恒定。
  LayerTransform eye_zoom{};
  eye_zoom.scale_x = 1.18;
  eye_zoom.scale_y = 1.18;
  eye_zoom.anchor_x = 0.5;
  eye_zoom.anchor_y = 0.35;
  const auto m_eye = yacut::core::fit_transform_matrix(eye_zoom, 1920, 1080, 1920, 1080);
  const double mapped_eye_x = static_cast<double>(m_eye[0]) * (0.5 * 1920.0) + m_eye[12];
  const double mapped_eye_y = static_cast<double>(m_eye[5]) * (0.35 * 1080.0) + m_eye[13];
  EXPECT_NEAR(mapped_eye_x, 0.5 * 1920.0, 1e-3);
  EXPECT_NEAR(mapped_eye_y, 0.35 * 1080.0, 1e-3);
}
