// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "support/test_framework.hpp"
#include "yacut/core/cube_lut.hpp"
#include "yacut/draft/draft_loader.hpp"

namespace {

using yacut::core::ErrorCode;
using yacut::core::Status;
using yacut::draft::AssetOpener;
using yacut::draft::ClipKind;
using yacut::draft::DraftAsset;
using yacut::draft::DraftChangeLevel;
using yacut::draft::DraftClip;
using yacut::draft::DraftClipParams;
using yacut::draft::DraftDocument;
using yacut::draft::DraftMediaSpec;
using yacut::draft::DraftParams;
using yacut::draft::DraftTopology;
using yacut::draft::DraftTrack;
using yacut::draft::DraftTrackParams;
using yacut::draft::DraftTransform;
using yacut::draft::PathResolver;
using yacut::draft::TrackKind;

class AlwaysOkOpener final : public AssetOpener {
 public:
  Status open(std::string_view /*asset_id*/, std::string_view /*path*/) override { return {}; }
};

}  // namespace

TEST(DraftModel, ParseDraftSeparatesL3L2L1WithoutFileIo) {
  constexpr std::string_view kJson = R"json({
    "version": 1,
    "canvas": {"width": 1920, "height": 1080},
    "assets": {
      "v1": "media/nonexistent.mp4",
      "img1": {"path": "media/logo.png"},
      "bgm": "audio/bgm.wav"
    },
    "tracks": [
      {
        "id": "t_vid",
        "kind": "video",
        "clips": [
          {
            "id": "c1",
            "type": "video",
            "asset": "v1",
            "layer": 1,
            "timeline": {"start": 0, "end": 4000},
            "source": {"in": 500},
            "speed": 2.0,
            "reversed": false
          },
          {
            "id": "c2",
            "type": "image",
            "asset": "img1",
            "layer": 2,
            "timeline": {"start": 1000, "end": 3000}
          }
        ]
      },
      {
        "id": "t_aud",
        "kind": "audio",
        "clips": [
          {
            "id": "c1",
            "type": "audio",
            "asset": "bgm",
            "timeline": {"start": 0, "end": 4000},
            "source": {"in": 0}
          }
        ]
      }
    ],
    "params": {
      "tracks": {
        "t_vid": {"volume": 0.8},
        "t_aud": {"mute": true}
      },
      "clips": {
        "t_vid/c1": {
          "scale": 0.5,
          "x": 0.25,
          "y": -0.1,
          "volume": 0.5,
          "fade_in": 200,
          "fade_out": 300
        }
      }
    }
  })json";

  const auto parsed = yacut::draft::parse_draft(kJson);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(parsed.value().warnings.empty());

  const DraftDocument& doc = parsed.value().document;
  EXPECT_EQ(doc.version, static_cast<std::uint32_t>(1));

  // L3
  ASSERT_TRUE(doc.media != nullptr);
  EXPECT_EQ(doc.media->canvas.width, static_cast<std::uint32_t>(1920));
  EXPECT_EQ(doc.media->canvas.height, static_cast<std::uint32_t>(1080));
  ASSERT_EQ(doc.media->assets.size(), static_cast<std::size_t>(3));
  ASSERT_TRUE(doc.media->assets.count("v1") == 1U);
  EXPECT_EQ(doc.media->assets.at("v1").id, std::string("v1"));
  EXPECT_EQ(doc.media->assets.at("v1").path, std::string("media/nonexistent.mp4"));

  // L2
  ASSERT_TRUE(doc.topology != nullptr);
  ASSERT_EQ(doc.topology->tracks.size(), static_cast<std::size_t>(2));
  EXPECT_EQ(doc.topology->tracks[0].kind, TrackKind::video);
  ASSERT_EQ(doc.topology->tracks[0].clips.size(), static_cast<std::size_t>(2));
  EXPECT_EQ(doc.topology->tracks[0].clips[0].kind, ClipKind::video);
  EXPECT_EQ(doc.topology->tracks[0].clips[0].speed, 2.0);
  EXPECT_EQ(doc.topology->tracks[0].clips[1].kind, ClipKind::image);
  EXPECT_EQ(doc.topology->tracks[1].kind, TrackKind::audio);
  ASSERT_EQ(doc.topology->tracks[1].clips.size(), static_cast<std::size_t>(1));
  EXPECT_EQ(doc.topology->tracks[1].clips[0].id, std::string("c1"));

  // L1 (track/clip params normalized & keyed by (track_id, clip_id))
  ASSERT_TRUE(doc.params != nullptr);
  EXPECT_NEAR(doc.params->track_params("t_vid").volume.constant, 0.8, 1e-6);
  EXPECT_FALSE(doc.params->track_params("t_vid").mute);
  EXPECT_TRUE(doc.params->track_params("t_aud").mute);

  const DraftClipParams& vid_c1 = doc.params->clip_params("t_vid", "c1");
  EXPECT_NEAR(vid_c1.volume.constant, 0.5, 1e-6);
  EXPECT_EQ(vid_c1.fade_in_ms, static_cast<std::int64_t>(200));
  EXPECT_EQ(vid_c1.fade_out_ms, static_cast<std::int64_t>(300));
  EXPECT_NEAR(vid_c1.transform.scale_x.constant, 0.5, 1e-9);
  EXPECT_NEAR(vid_c1.transform.translate_x.constant, 0.25, 1e-9);

  // 同名 clip_id ("c1") 在不同轨道上参数互不串扰，且默认参数不占表项。
  const DraftClipParams& aud_c1 = doc.params->clip_params("t_aud", "c1");
  EXPECT_EQ(aud_c1, DraftClipParams{});
  EXPECT_EQ(doc.params->clips.size(), static_cast<std::size_t>(1));
}

TEST(DraftModel, CanonicalDefaultsEliminateFalseDiffs) {
  constexpr std::string_view kImplicitDefaults = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {"a1": "media/a.mp4"},
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"id": "c1", "type": "video", "asset": "a1",
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0}}
      ]}
    ]
  })json";

  constexpr std::string_view kExplicitDefaults = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {"a1": {"path": "media/a.mp4"}},
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"id": "c1", "type": "video", "asset": "a1", "layer": 0,
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0},
         "speed": 1.0, "reversed": false}
      ]}
    ],
    "params": {
      "tracks": {"t1": {"volume": 1.0, "mute": false}},
      "clips": {
        "c1": {
          "scale": 1.0, "x": 0.0, "y": 0.0,
          "volume": 1.0, "mute": false, "fade_in": 0, "fade_out": 0
        }
      }
    }
  })json";

  const auto p1 = yacut::draft::parse_draft(kImplicitDefaults);
  const auto p2 = yacut::draft::parse_draft(kExplicitDefaults);
  ASSERT_TRUE(p1.has_value());
  ASSERT_TRUE(p2.has_value());

  EXPECT_TRUE(p1.value().document == p2.value().document);
  EXPECT_EQ(yacut::draft::diff_draft_level(p1.value().document, p2.value().document),
            DraftChangeLevel::none);
  EXPECT_TRUE(p2.value().document.params->tracks.empty());
  EXPECT_TRUE(p2.value().document.params->clips.empty());
}

TEST(DraftModel, SerializeAndParseRoundTripIsLosslessAndCompact) {
  DraftDocument doc;
  auto media = std::make_shared<DraftMediaSpec>();
  media->canvas = {1280, 720};
  media->assets.emplace("a1", DraftAsset{"a1", "media/a.mp4", std::nullopt});
  media->assets.emplace("img1", DraftAsset{"img1", "media/overlay.png", std::nullopt});

  auto topology = std::make_shared<DraftTopology>();
  DraftTrack video_track;
  video_track.id = "v1";
  video_track.kind = TrackKind::video;
  video_track.clips.push_back(DraftClip{
      .id = "c1",
      .kind = ClipKind::video,
      .asset_id = "a1",
      .layer = 1,
      .timeline_start_ms = 500,
      .timeline_end_ms = 3500,
      .source_in_ms = 4000,
      .speed = 1.5,
      .reversed = true,
      .effects = {},
  });
  video_track.clips.push_back(DraftClip{
      .id = "c2",
      .kind = ClipKind::image,
      .asset_id = "img1",
      .layer = 2,
      .timeline_start_ms = 0,
      .timeline_end_ms = 2000,
      .effects = {},
  });
  video_track.normalize_clips();
  topology->tracks.push_back(std::move(video_track));

  auto params = std::make_shared<DraftParams>();
  params->set_track_params("v1", DraftTrackParams{.volume = 0.75F, .mute = false});
  params->set_clip_params("v1", "c1",
                          DraftClipParams{
                              .transform = DraftTransform{0.5, 0.5, 0.1, -0.2},
                              .volume = 0.6F,
                              .mute = false,
                              .fade_in_ms = 100,
                              .fade_out_ms = 250,
                          });

  doc.media = media;
  doc.topology = topology;
  doc.params = params;

  const std::string encoded = yacut::draft::serialize_draft(doc, /*indent=*/-1);
  // 默认值省略检查：未设置的 mute 不应写出。
  EXPECT_EQ(encoded.find("\"mute\""), std::string::npos);

  const auto reparsed = yacut::draft::parse_draft(encoded);
  ASSERT_TRUE(reparsed.has_value());
  EXPECT_TRUE(reparsed.value().warnings.empty());
  EXPECT_TRUE(reparsed.value().document == doc);
  EXPECT_EQ(yacut::draft::diff_draft_level(doc, reparsed.value().document),
            DraftChangeLevel::none);
}

TEST(DraftModel, DiffDraftLevelClassifiesL1L2L3Accurately) {
  DraftDocument base;
  auto media = std::make_shared<DraftMediaSpec>();
  media->canvas = {1280, 720};
  media->assets.emplace("a1", DraftAsset{"a1", "media/a.mp4", std::nullopt});
  auto topology = std::make_shared<DraftTopology>();
  topology->tracks.push_back(DraftTrack{
      .id = "v1",
      .kind = TrackKind::video,
      .clips = {DraftClip{.id = "c1",
                          .kind = ClipKind::video,
                          .asset_id = "a1",
                          .timeline_start_ms = 0,
                          .timeline_end_ms = 2000,
                          .effects = {}}},
      .transitions = {},
  });
  base.media = media;
  base.topology = topology;

  // L1：共享 media / topology，仅替换 params 块。
  DraftDocument l1 = base;
  auto next_params = std::make_shared<DraftParams>(*base.params);
  next_params->set_clip_params("v1", "c1", DraftClipParams{.volume = 0.25F});
  l1.params = next_params;
  EXPECT_EQ(yacut::draft::diff_draft_level(base, l1), DraftChangeLevel::l1_params);

  // 重置回默认值后 canonical 归一化 -> 回到 none。
  auto reset_params = std::make_shared<DraftParams>(*next_params);
  reset_params->set_clip_params("v1", "c1", DraftClipParams{});
  DraftDocument back_to_base = l1;
  back_to_base.params = reset_params;
  EXPECT_EQ(yacut::draft::diff_draft_level(base, back_to_base), DraftChangeLevel::none);

  // L2：改拓扑（如调整片段终点）。
  DraftDocument l2 = base;
  auto next_topo = std::make_shared<DraftTopology>(*base.topology);
  next_topo->tracks[0].clips[0].timeline_end_ms = 3000;
  l2.topology = next_topo;
  EXPECT_EQ(yacut::draft::diff_draft_level(base, l2), DraftChangeLevel::l2_topology);

  // L3：改画布或素材路径。
  DraftDocument l3 = base;
  auto next_media = std::make_shared<DraftMediaSpec>(*base.media);
  next_media->canvas.width = 1920;
  l3.media = next_media;
  EXPECT_EQ(yacut::draft::diff_draft_level(base, l3), DraftChangeLevel::l3_media);
}

TEST(DraftModel, CompileDraftDirectlyFromInMemoryDocument) {
  DraftDocument doc;
  auto media = std::make_shared<DraftMediaSpec>();
  media->canvas = {1000, 500};
  media->assets.emplace("a1", DraftAsset{"a1", "media/clip.mp4", std::nullopt});
  auto topology = std::make_shared<DraftTopology>();
  topology->tracks.push_back(DraftTrack{
      .id = "v1",
      .kind = TrackKind::video,
      .clips = {DraftClip{.id = "c1",
                          .kind = ClipKind::video,
                          .asset_id = "a1",
                          .layer = 1,
                          .timeline_start_ms = 1000,
                          .timeline_end_ms = 3000,
                          .source_in_ms = 500,
                          .speed = 2.0,
                          .effects = {}}},
      .transitions = {},
  });
  auto params = std::make_shared<DraftParams>();
  params->set_clip_params("v1", "c1",
                          DraftClipParams{
                              .transform = DraftTransform{0.5, 0.5, 0.2, -0.1},
                              .volume = 0.5F,
                              .fade_in_ms = 100,
                          });
  doc.media = media;
  doc.topology = topology;
  doc.params = params;

  PathResolver paths{"/project"};
  AlwaysOkOpener opener;
  const auto compiled = yacut::draft::compile_draft(doc, paths, opener);
  ASSERT_TRUE(compiled.has_value());
  EXPECT_TRUE(compiled.value().warnings.empty());
  EXPECT_TRUE(compiled.value().document == doc);
  ASSERT_EQ(compiled.value().timeline.clips().size(), static_cast<std::size_t>(1));

  const yacut::core::Clip& clip = compiled.value().timeline.clips().front();
  EXPECT_EQ(clip.timeline_start.count(), static_cast<std::int64_t>(1'000'000'000));
  EXPECT_EQ(clip.source_in.count(), static_cast<std::int64_t>(500'000'000));
  EXPECT_EQ(clip.source_out.count(), static_cast<std::int64_t>(4'500'000'000));
  EXPECT_NEAR(clip.volume, 0.5F, 1e-6F);
  EXPECT_EQ(clip.fade_in.count(), static_cast<std::int64_t>(100'000'000));

  const auto* lt = compiled.value().effect_params.find(clip.track, clip.id);
  ASSERT_TRUE(lt != nullptr);
  EXPECT_NEAR(lt->scale_x, 0.5, 1e-9);
  EXPECT_NEAR(lt->translate_x, 200.0, 1e-9);
  EXPECT_NEAR(lt->translate_y, -50.0, 1e-9);
}

TEST(DraftModel, ReorderedAssetsAndClipsProduceNoDiffWhileTrackOrderIsSignificant) {
  constexpr std::string_view kOrderA = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {
      "a1": "media/a.mp4",
      "a2": "media/b.mp4"
    },
    "tracks": [
      {
        "id": "v1",
        "kind": "video",
        "clips": [
          {"id": "c1", "type": "video", "asset": "a1", "timeline": {"start": 0, "end": 1000}, "source": {"in": 0}},
          {"id": "c2", "type": "video", "asset": "a2", "timeline": {"start": 1000, "end": 2000}, "source": {"in": 0}}
        ]
      },
      {
        "id": "v2",
        "kind": "video",
        "clips": []
      }
    ]
  })json";

  // assets 与 v1.clips 顺序全部颠倒，但语义与 kOrderA 完全等价。
  constexpr std::string_view kOrderB = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {
      "a2": "media/b.mp4",
      "a1": "media/a.mp4"
    },
    "tracks": [
      {
        "id": "v1",
        "kind": "video",
        "clips": [
          {"id": "c2", "type": "video", "asset": "a2", "timeline": {"start": 1000, "end": 2000}, "source": {"in": 0}},
          {"id": "c1", "type": "video", "asset": "a1", "timeline": {"start": 0, "end": 1000}, "source": {"in": 0}}
        ]
      },
      {
        "id": "v2",
        "kind": "video",
        "clips": []
      }
    ]
  })json";

  // tracks 顺序颠倒（v2 在前、v1 在后）具有强语义，必须触发 L2。
  constexpr std::string_view kTracksSwapped = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {
      "a1": "media/a.mp4",
      "a2": "media/b.mp4"
    },
    "tracks": [
      {
        "id": "v2",
        "kind": "video",
        "clips": []
      },
      {
        "id": "v1",
        "kind": "video",
        "clips": [
          {"id": "c1", "type": "video", "asset": "a1", "timeline": {"start": 0, "end": 1000}, "source": {"in": 0}},
          {"id": "c2", "type": "video", "asset": "a2", "timeline": {"start": 1000, "end": 2000}, "source": {"in": 0}}
        ]
      }
    ]
  })json";

  const auto a = yacut::draft::parse_draft(kOrderA);
  const auto b = yacut::draft::parse_draft(kOrderB);
  const auto swapped = yacut::draft::parse_draft(kTracksSwapped);
  ASSERT_TRUE(a.has_value());
  ASSERT_TRUE(b.has_value());
  ASSERT_TRUE(swapped.has_value());

  EXPECT_TRUE(a.value().document == b.value().document);
  EXPECT_EQ(yacut::draft::diff_draft_level(a.value().document, b.value().document),
            DraftChangeLevel::none);
  EXPECT_EQ(yacut::draft::diff_draft_level(a.value().document, swapped.value().document),
            DraftChangeLevel::l2_topology);
}

TEST(DraftModel, ApplyParamsPatchSupportsPartialMergeNullResetAndOrphanIgnore) {
  constexpr std::string_view kBase = R"json({
    "canvas": {"width": 1280, "height": 720},
    "assets": {"a1": "media/a.mp4"},
    "tracks": [
      {"id": "v1", "kind": "video", "clips": [
        {"id": "c1", "type": "video", "asset": "a1",
         "timeline": {"start": 0, "end": 2000}, "source": {"in": 0}}
      ]}
    ],
    "params": {
      "tracks": {"v1": {"volume": 0.8}},
      "clips": {"c1": {"scale": 0.5, "x": 0.2, "y": -0.1, "volume": 0.6}}
    }
  })json";

  const auto parsed = yacut::draft::parse_draft(kBase);
  ASSERT_TRUE(parsed.has_value());
  const DraftDocument& doc = parsed.value().document;

  // 局部增量更新：只改 x 与 scale_y，保留 scale_x/y/volume，且孤儿 key 静默忽略。
  DraftParams patched = *doc.params;
  ASSERT_TRUE(yacut::draft::apply_params_patch(
                  patched, *doc.topology,
                  R"json({"clips":{"c1":{"x":0.4,"scale_y":0.75},"ghost":{"x":0.9}}})json")
                  .ok());
  const DraftClipParams& cp = patched.clip_params("v1", "c1");
  EXPECT_NEAR(cp.transform.scale_x.constant, 0.5, 1e-9);
  EXPECT_NEAR(cp.transform.scale_y.constant, 0.75, 1e-9);
  EXPECT_NEAR(cp.transform.translate_x.constant, 0.4, 1e-9);
  EXPECT_NEAR(cp.transform.translate_y.constant, -0.1, 1e-9);
  EXPECT_NEAR(cp.volume.constant, 0.6, 1e-6);
  EXPECT_NEAR(patched.track_params("v1").volume.constant, 0.8, 1e-6);

  // null 重置单字段与整条 clip 参数 -> canonical 清理。
  ASSERT_TRUE(yacut::draft::apply_params_patch(
                  patched, *doc.topology,
                  R"json({"tracks":{"v1":{"volume":null}},"clips":{"c1":null}})json")
                  .ok());
  EXPECT_TRUE(patched.tracks.empty());
  EXPECT_TRUE(patched.clips.empty());
}

TEST(DraftModel, AssetIdtParseSerializeRoundTripAndBakeToLinear) {
  constexpr const char* kDraft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {
      "drone": {
        "path": "media/dlogm.mp4",
        "idt": {
          "lut": "luts/dlogm_to_rec709.cube",
          "output_transfer": "bt709",
          "output_primaries": "bt709"
        }
      },
      "lin": {
        "path": "media/lin.mp4",
        "idt": {
          "lut": "luts/linear_idt.cube",
          "output_transfer": "linear",
          "output_primaries": "acescg"
        }
      }
    },
    "tracks": [
      {"id": "v1", "kind": "video", "clips": [
        {"id": "c1", "type": "video", "asset": "drone",
         "timeline": {"start": 0, "end": 2000}, "source": {"in": 0}}
      ]}
    ]
  })json";

  const auto parsed = yacut::draft::parse_draft(kDraft);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(parsed.value().warnings.empty());
  const DraftDocument& doc = parsed.value().document;
  ASSERT_TRUE(doc.media != nullptr);

  const auto drone_it = doc.media->assets.find("drone");
  ASSERT_TRUE(drone_it != doc.media->assets.end());
  ASSERT_TRUE(drone_it->second.idt.has_value());
  EXPECT_EQ(drone_it->second.idt->lut_path, std::string("luts/dlogm_to_rec709.cube"));
  EXPECT_EQ(drone_it->second.idt->output_transfer, yacut::core::TransferFunction::sdr);
  EXPECT_EQ(drone_it->second.idt->output_primaries, yacut::core::ColorPrimaries::bt709);

  const auto lin_it = doc.media->assets.find("lin");
  ASSERT_TRUE(lin_it != doc.media->assets.end());
  ASSERT_TRUE(lin_it->second.idt.has_value());
  EXPECT_EQ(lin_it->second.idt->output_transfer, yacut::core::TransferFunction::linear);
  EXPECT_EQ(lin_it->second.idt->output_primaries, yacut::core::ColorPrimaries::aces_ap1);

  const std::string serialized = yacut::draft::serialize_draft(doc);
  const auto reparsed = yacut::draft::parse_draft(serialized);
  ASSERT_TRUE(reparsed.has_value());
  EXPECT_EQ(*reparsed.value().document.media, *doc.media);

  // 验证 bake_idt_cube_lut：sRGB 中灰 0.5 补转线性后应约为 0.214，linear 则保持 0.5。
  yacut::core::BakedColorLut3D raw;
  raw.edge_size = 2U;
  raw.rgba.assign(8U * 4U, 0.5F);
  for (std::size_t i = 0; i < 8U; ++i) {
    raw.rgba[i * 4U + 3U] = 1.0F;
  }
  raw.compute_hash();

  const yacut::core::BakedColorLut3D passthrough = yacut::core::bake_idt_cube_lut(
      raw, yacut::core::TransferFunction::linear, yacut::core::ColorPrimaries::bt709,
      yacut::core::ColorPrimaries::bt709);
  EXPECT_NEAR(passthrough.evaluate(0.5F, 0.5F, 0.5F)[0], 0.5, 1e-4);

  const yacut::core::BakedColorLut3D linearized = yacut::core::bake_idt_cube_lut(
      raw, yacut::core::TransferFunction::srgb, yacut::core::ColorPrimaries::bt709,
      yacut::core::ColorPrimaries::bt709);
  EXPECT_NEAR(linearized.evaluate(0.5F, 0.5F, 0.5F)[0], 0.21404, 1e-3);
  EXPECT_NE(linearized.hash, passthrough.hash);
}

TEST(DraftModel, AssetColorOverrideParseSerializeRoundTrip) {
  constexpr std::string_view kDraft = R"json({
    "version": 1,
    "canvas": {"width": 1920, "height": 1080},
    "assets": {
      "hdr_cam": {
        "path": "media/cam.mp4",
        "color_override": {
          "primaries": "bt2020",
          "transfer": "hlg",
          "matrix": "bt2020_ncl",
          "range": "limited"
        }
      }
    },
    "tracks": [
      {"id": "v0", "kind": "video", "clips": [
        {"id": "c0", "type": "video", "asset": "hdr_cam",
         "timeline": {"start": 0, "end": 1000}, "source": {"in": 0}}
      ]}
    ]
  })json";

  const auto parsed = yacut::draft::parse_draft(kDraft);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(parsed.value().warnings.empty());
  const auto it = parsed.value().document.media->assets.find("hdr_cam");
  ASSERT_TRUE(it != parsed.value().document.media->assets.end());
  ASSERT_TRUE(it->second.color_override.has_value());
  EXPECT_EQ(it->second.color_override->primaries, yacut::core::ColorPrimaries::bt2020);
  EXPECT_EQ(it->second.color_override->transfer, yacut::core::TransferFunction::hlg);
  EXPECT_EQ(it->second.color_override->matrix, yacut::core::MatrixCoefficients::bt2020_ncl);
  EXPECT_EQ(it->second.color_override->range, yacut::core::ColorRange::limited);

  const auto reparsed =
      yacut::draft::parse_draft(yacut::draft::serialize_draft(parsed.value().document));
  ASSERT_TRUE(reparsed.has_value());
  EXPECT_EQ(*reparsed.value().document.media, *parsed.value().document.media);
}
