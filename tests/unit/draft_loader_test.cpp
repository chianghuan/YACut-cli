// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

#include "yacut/draft/draft_loader.hpp"
#include "support/test_framework.hpp"

namespace {

using yacut::core::AssetId;
using yacut::core::ErrorCode;
using yacut::core::Expected;
using yacut::core::Status;
using yacut::draft::AssetOpener;
using yacut::draft::DraftIdRegistry;
using yacut::draft::LoadResult;
using yacut::draft::PathResolver;
using yacut::draft::TrackKind;

// 宿主打开器的假实现：按路径模拟探测失败。
class FakeOpener final : public AssetOpener {
 public:
  Status open(std::string_view /*asset_id*/, std::string_view path) override {
    last_path.assign(path);
    if (path.find("missing") != std::string_view::npos) {
      return ErrorCode::container_open_failed;
    }
    return {};
  }

  std::string last_path;
};

bool has_warning(const LoadResult& result, std::string_view needle) {
  for (const std::string& warning : result.warnings) {
    if (warning.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}

struct Fixture {
  PathResolver paths{"/project"};
  FakeOpener opener;
};

constexpr std::string_view kMinimalDraft = R"json({
  "version": 1,
  "canvas": {"width": 1280, "height": 720},
  "assets": {"a1": "media/a.mp4"},
  "tracks": [
    {"id": "t1", "kind": "video", "clips": [
      {"id": "c1", "type": "video", "asset": "a1", "layer": 2,
       "timeline": {"start": 0, "end": 3000},
       "source": {"in": 0, "out": 3000}}
    ]}
  ]
})json";

}  // namespace

TEST(DraftLoader, LoadsMinimalDraft) {
  Fixture fixture;
  const auto loaded = yacut::draft::load_draft(kMinimalDraft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  const LoadResult& result = loaded.value();

  ASSERT_EQ(result.timeline.clips().size(), static_cast<std::size_t>(1));
  const yacut::core::Clip& clip = result.timeline.clips().front();
  EXPECT_EQ(clip.track, result.track_ids.at("t1"));
  EXPECT_EQ(clip.asset_id, result.assets.at("a1"));
  EXPECT_TRUE(clip.asset_id != AssetId{0});
  EXPECT_EQ(clip.layer, static_cast<std::uint32_t>(2));
  EXPECT_EQ(clip.timeline_start.count(), static_cast<std::int64_t>(0));
  EXPECT_EQ(clip.source_in.count(), static_cast<std::int64_t>(0));
  EXPECT_EQ(clip.source_out.count(), static_cast<std::int64_t>(3'000'000'000));
  EXPECT_EQ(clip.speed, 1.0);
  EXPECT_FALSE(clip.reversed);

  EXPECT_EQ(result.asset_paths.at(clip.asset_id), std::string("/project/media/a.mp4"));
  EXPECT_EQ(result.track_kinds.at(clip.track), TrackKind::video);
  ASSERT_EQ(result.track_order.size(), static_cast<std::size_t>(1));
  EXPECT_EQ(result.track_order.front(), clip.track);
  EXPECT_EQ(fixture.opener.last_path, std::string("/project/media/a.mp4"));
}

TEST(DraftLoader, RejectsBrokenStructure) {
  Fixture fixture;

  const auto not_json = yacut::draft::load_draft("{ not json", fixture.paths, fixture.opener);
  EXPECT_FALSE(not_json.has_value());
  EXPECT_EQ(not_json.error(), ErrorCode::invalid_argument);

  const auto missing_tracks =
      yacut::draft::load_draft(R"json({"canvas": {"width": 10, "height": 10}})json",
                                   fixture.paths, fixture.opener);
  EXPECT_FALSE(missing_tracks.has_value());
  EXPECT_EQ(missing_tracks.error(), ErrorCode::invalid_argument);

  const auto missing_canvas =
      yacut::draft::load_draft(R"json({"tracks": []})json", fixture.paths, fixture.opener);
  EXPECT_FALSE(missing_canvas.has_value());
  EXPECT_EQ(missing_canvas.error(), ErrorCode::invalid_argument);

  const auto bad_canvas = yacut::draft::load_draft(
      R"json({"canvas": {"width": 0, "height": 10}, "tracks": []})json", fixture.paths,
      fixture.opener);
  EXPECT_FALSE(bad_canvas.has_value());
  EXPECT_EQ(bad_canvas.error(), ErrorCode::invalid_argument);
}

TEST(DraftLoader, IgnoresMistypedOptionalFields) {
  Fixture fixture;
  constexpr std::string_view draft = R"json({
    "version": "one",
    "canvas": {"width": 1280, "height": 720},
    "assets": {"a1": {"path": "media/a.mp4"}},
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"id": "c1", "type": "video", "asset": "a1", "layer": "top", "speed": "fast",
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0, "out": 1000}}
      ]}
    ]
  })json";

  const auto loaded = yacut::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  const LoadResult& result = loaded.value();

  ASSERT_EQ(result.timeline.clips().size(), static_cast<std::size_t>(1));
  const yacut::core::Clip& clip = result.timeline.clips().front();
  EXPECT_EQ(clip.layer, static_cast<std::uint32_t>(0));
  EXPECT_EQ(clip.speed, 1.0);
  EXPECT_TRUE(has_warning(result, "version must be an integer"));
  EXPECT_TRUE(has_warning(result, "layer must be a non-negative integer"));
  EXPECT_TRUE(has_warning(result, "speed must be a number"));
}

TEST(DraftLoader, SkipsInvalidSourceInAndZeroLengthWindows) {
  Fixture fixture;
  constexpr std::string_view draft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {"a1": "media/a.mp4"},
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"id": "c1", "type": "video", "asset": "a1",
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": -100}},
        {"id": "c2", "type": "video", "asset": "a1",
         "timeline": {"start": 1000, "end": 1000},
         "source": {"in": 0}},
        {"id": "c3", "type": "video", "asset": "a1",
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 500, "out": 500}}
      ]}
    ]
  })json";

  const auto loaded = yacut::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  ASSERT_EQ(loaded.value().timeline.clips().size(), static_cast<std::size_t>(1));
  // c3 携带旧字段 source.out==source.in：按方案 B 忽略 source.out，正常加载。
  EXPECT_EQ(loaded.value().timeline.clips().front().source_in.count(),
            static_cast<std::int64_t>(500'000'000));
  EXPECT_EQ(loaded.value().timeline.clips().front().source_out.count(),
            static_cast<std::int64_t>(1'500'000'000));
  EXPECT_TRUE(has_warning(loaded.value(), "source.in must be a non-negative integer"));
  EXPECT_TRUE(has_warning(loaded.value(), "timeline.end <= timeline.start"));
}

TEST(DraftLoader, NormalizesSpeedAndIgnoresLegacySourceOut) {
  Fixture fixture;
  constexpr std::string_view draft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {"a1": "media/a.mp4"},
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"id": "c1", "type": "video", "asset": "a1", "speed": 0,
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 2000, "out": 0}}
      ]}
    ]
  })json";

  const auto loaded = yacut::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  const LoadResult& result = loaded.value();
  ASSERT_EQ(result.timeline.clips().size(), static_cast<std::size_t>(1));

  const yacut::core::Clip& clip = result.timeline.clips().front();
  // source.out 被忽略；speed<=0 归一化为 1.0；源区间由 [in, in + window * speed) 推导。
  EXPECT_EQ(clip.source_in.count(), static_cast<std::int64_t>(2'000'000'000));
  EXPECT_EQ(clip.source_out.count(), static_cast<std::int64_t>(3'000'000'000));
  EXPECT_FALSE(clip.reversed);
  EXPECT_EQ(clip.speed, 1.0);
  EXPECT_TRUE(has_warning(result, "speed <= 0"));
}

TEST(DraftLoader, KeepsSpeedAndDerivesSourceSpanFromWindow) {
  Fixture fixture;

  // 正向：窗口 1000ms、速度 2.0 —— 源区间终点被推导为 2000ms。
  constexpr std::string_view forward = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {"a1": "media/a.mp4"},
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"id": "c1", "type": "video", "asset": "a1", "speed": 2,
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0}}
      ]}
    ]
  })json";

  const auto loaded = yacut::draft::load_draft(forward, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  ASSERT_EQ(loaded.value().timeline.clips().size(), static_cast<std::size_t>(1));
  const yacut::core::Clip& clip = loaded.value().timeline.clips().front();
  EXPECT_EQ(clip.speed, 2.0);
  EXPECT_EQ(clip.source_in.count(), static_cast<std::int64_t>(0));
  EXPECT_EQ(clip.source_out.count(), static_cast<std::int64_t>(2'000'000'000));
  EXPECT_EQ(yacut::core::clip_duration(clip).count(),
            static_cast<std::int64_t>(1'000'000'000));

  // 倒放（语义 A）：从 source.in=3000ms 起反向播放，窗口 1000ms、速度 2.0 —— 终点推导为 1000ms。
  constexpr std::string_view reverse = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {"a1": "media/a.mp4"},
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"id": "c1", "type": "video", "asset": "a1", "speed": 2, "reversed": true,
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 3000}}
      ]}
    ]
  })json";

  const auto reversed = yacut::draft::load_draft(reverse, fixture.paths, fixture.opener);
  ASSERT_TRUE(reversed.has_value());
  ASSERT_EQ(reversed.value().timeline.clips().size(), static_cast<std::size_t>(1));
  const yacut::core::Clip& reversed_clip = reversed.value().timeline.clips().front();
  EXPECT_EQ(reversed_clip.speed, 2.0);
  EXPECT_TRUE(reversed_clip.reversed);
  EXPECT_EQ(reversed_clip.source_in.count(), static_cast<std::int64_t>(3'000'000'000));
  EXPECT_EQ(reversed_clip.source_out.count(), static_cast<std::int64_t>(1'000'000'000));
  EXPECT_EQ(yacut::core::clip_duration(reversed_clip).count(),
            static_cast<std::int64_t>(1'000'000'000));
}

TEST(DraftLoader, TranslatesReverseAndMilliseconds) {
  Fixture fixture;
  constexpr std::string_view draft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {"a1": "media/a.mp4"},
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"id": "c1", "type": "video", "asset": "a1", "reversed": true,
         "timeline": {"start": 1234, "end": 4234},
         "source": {"in": 3000}}
      ]}
    ]
  })json";

  const auto loaded = yacut::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  const LoadResult& result = loaded.value();
  ASSERT_EQ(result.timeline.clips().size(), static_cast<std::size_t>(1));

  const yacut::core::Clip& clip = result.timeline.clips().front();
  EXPECT_EQ(clip.timeline_start.count(), static_cast<std::int64_t>(1'234'000'000));
  EXPECT_EQ(clip.source_in.count(), static_cast<std::int64_t>(3'000'000'000));
  EXPECT_EQ(clip.source_out.count(), static_cast<std::int64_t>(0));
  EXPECT_TRUE(clip.reversed);
  EXPECT_EQ(clip.speed, 1.0);
}

TEST(DraftLoader, PreservesTrackOrderAndAssignsStableIds) {
  Fixture fixture;
  constexpr std::string_view draft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {},
    "tracks": [
      {"id": "t2", "kind": "video"},
      {"id": "t1", "kind": "video"},
      {"id": "t3", "kind": "audio"}
    ]
  })json";

  const auto loaded = yacut::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  const LoadResult& result = loaded.value();

  ASSERT_EQ(result.track_order.size(), static_cast<std::size_t>(3));
  EXPECT_EQ(result.track_order[0], result.track_ids.at("t2"));
  EXPECT_EQ(result.track_order[1], result.track_ids.at("t1"));
  EXPECT_EQ(result.track_order[2], result.track_ids.at("t3"));
  EXPECT_EQ(result.track_kinds.at(result.track_ids.at("t3")), TrackKind::audio);

  // 同一份草稿再次加载得到相同 id（与数组顺序无关的确定性映射）。
  const auto again = yacut::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(again.has_value());
  for (const auto& [draft_id, track] : result.track_ids) {
    EXPECT_EQ(again.value().track_ids.at(draft_id), track);
  }
}

TEST(DraftLoader, TranslatesTransformParams) {
  Fixture fixture;
  constexpr std::string_view draft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {"a1": "media/a.mp4"},
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"id": "c1", "type": "video", "asset": "a1",
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0, "out": 1000}}
      ]}
    ],
    "params": {
      "clips": {
        "c1": {"scale": 0.5, "x": 0.5, "y": 0}
      }
    }
  })json";

  const auto loaded = yacut::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  const LoadResult& result = loaded.value();
  ASSERT_EQ(result.timeline.clips().size(), static_cast<std::size_t>(1));

  const yacut::core::Clip& clip = result.timeline.clips().front();
  const yacut::core::LayerTransform* transform =
      result.effect_params.find(clip.track, clip.id);
  ASSERT_TRUE(transform != nullptr);
  EXPECT_NEAR(transform->translate_x, 640.0, 1e-9);
  EXPECT_NEAR(transform->translate_y, 0.0, 1e-9);
  EXPECT_NEAR(transform->scale_x, 0.5, 1e-9);
  EXPECT_NEAR(transform->scale_y, 0.5, 1e-9);
}

TEST(DraftLoader, IgnoresOrphanParamsAndKeepsClip) {
  Fixture fixture;
  constexpr std::string_view draft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {"a1": "media/a.mp4"},
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"id": "c1", "type": "video", "asset": "a1",
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0, "out": 1000}}
      ]}
    ],
    "params": {
      "tracks": {"no_such_track": {"volume": 0.5}},
      "clips": {"no_such_clip": {"scale": 0.5, "x": 0.2}}
    }
  })json";

  const auto loaded = yacut::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(loaded.value().timeline.clips().size(), static_cast<std::size_t>(1));
  EXPECT_TRUE(loaded.value().warnings.empty());
  EXPECT_EQ(loaded.value().effect_params.size(), static_cast<std::size_t>(0));
}

TEST(DraftLoader, KeepsClipOfflineWhenAssetCannotBeOpened) {
  Fixture fixture;
  constexpr std::string_view draft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {"a9": "media/missing.mp4"},
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"id": "c1", "type": "video", "asset": "a9",
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0, "out": 1000}}
      ]}
    ]
  })json";

  const auto loaded = yacut::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  // 片段保留在时间线上，时长不因素材缺失而归零。
  ASSERT_EQ(loaded.value().timeline.clips().size(), static_cast<std::size_t>(1));
  EXPECT_TRUE(loaded.value().timeline.clips().front().offline);
  EXPECT_EQ(loaded.value().timeline.duration().count(), static_cast<std::int64_t>(1'000'000'000));
  EXPECT_EQ(loaded.value().assets.size(), static_cast<std::size_t>(0));
  EXPECT_TRUE(has_warning(loaded.value(), "cannot open"));
  EXPECT_TRUE(has_warning(loaded.value(), "kept offline"));
  EXPECT_EQ(yacut::core::resolve_clip_requests(loaded.value().timeline,
                                                  std::chrono::milliseconds{500})
                .size(),
            static_cast<std::size_t>(0));
}

TEST(DraftLoader, SkipsClipTypeMismatchAndRejectsInvalidPaths) {
  Fixture fixture;
  constexpr std::string_view draft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {
      "a1": "C:\\media\\a.mp4",
      "a2": "media/a.mp4"
    },
    "tracks": [
      {"id": "t1", "kind": "audio", "clips": [
        {"id": "c1", "type": "video", "asset": "a2",
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0, "out": 1000}}
      ]}
    ]
  })json";

  const auto loaded = yacut::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(loaded.value().timeline.clips().size(), static_cast<std::size_t>(0));
  EXPECT_EQ(loaded.value().assets.count("a1"), static_cast<std::size_t>(0));
  EXPECT_TRUE(has_warning(loaded.value(), "must be a relative POSIX path"));
  EXPECT_TRUE(has_warning(loaded.value(), "missing or mismatched type"));
}

TEST(DraftLoader, ParsesAudioClipsWithoutAddingThemToTimeline) {
  Fixture fixture;
  constexpr std::string_view draft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {"a1": "media/a.mp4", "a2": "media/b.m4a"},
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"id": "v1", "type": "video", "asset": "a1",
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0, "out": 1000}}
      ]},
      {"id": "t2", "kind": "audio", "clips": [
        {"id": "a1", "type": "audio", "asset": "a2",
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0, "out": 1000}}
      ]}
    ],
    "params": {
      "clips": {
        "a1": {"scale": 2}
      }
    }
  })json";

  const auto loaded = yacut::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  const LoadResult& result = loaded.value();

  EXPECT_EQ(result.timeline.clips().size(), static_cast<std::size_t>(2));
  ASSERT_EQ(result.track_order.size(), static_cast<std::size_t>(2));
  EXPECT_EQ(result.track_kinds.at(result.track_ids.at("t2")), TrackKind::audio);
  EXPECT_TRUE(has_warning(result, "transform on audio clip ignored"));
}

TEST(DraftLoader, KeepsHalfOpenClipBoundaries) {
  Fixture fixture;
  constexpr std::string_view draft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {"a1": "media/a.mp4"},
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"id": "c1", "type": "video", "asset": "a1",
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0, "out": 1000}},
        {"id": "c2", "type": "video", "asset": "a1",
         "timeline": {"start": 1000, "end": 2000},
         "source": {"in": 1000, "out": 2000}}
      ]}
    ]
  })json";

  const auto loaded = yacut::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  const LoadResult& result = loaded.value();
  ASSERT_EQ(result.timeline.clips().size(), static_cast<std::size_t>(2));

  const auto track = result.track_ids.at("t1");
  const auto before = result.timeline.query_track(track, std::chrono::nanoseconds{999'999'999});
  ASSERT_EQ(before.clips.size(), static_cast<std::size_t>(1));
  EXPECT_EQ(before.clips.front().clip->source_in.count(), static_cast<std::int64_t>(0));

  const auto at_boundary =
      result.timeline.query_track(track, std::chrono::nanoseconds{1'000'000'000});
  ASSERT_EQ(at_boundary.clips.size(), static_cast<std::size_t>(1));
  EXPECT_EQ(at_boundary.clips.front().clip->source_in.count(),
            static_cast<std::int64_t>(1'000'000'000));
}

TEST(DraftLoader, SmokeThreeSecondDraftWithTwoVideoTracks) {
  Fixture fixture;
  constexpr std::string_view draft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {
      "a1": "media/main.mp4",
      "a2": "media/pip.mp4",
      "a3": "media/music.m4a"
    },
    "tracks": [
      {"id": "v-overlay", "kind": "video", "clips": [
        {"id": "clip-overlay", "type": "video", "asset": "a2", "layer": 1, "reversed": true,
         "timeline": {"start": 0, "end": 3000},
         "source": {"in": 3000}}
      ]},
      {"id": "v-main", "kind": "video", "clips": [
        {"id": "clip-main", "type": "video", "asset": "a1", "layer": 0,
         "timeline": {"start": 0, "end": 3000},
         "source": {"in": 0, "out": 3000}}
      ]},
      {"id": "a-music", "kind": "audio", "clips": [
        {"id": "clip-music", "type": "audio", "asset": "a3",
         "timeline": {"start": 0, "end": 3000},
         "source": {"in": 0, "out": 3000}}
      ]}
    ],
    "params": {
      "clips": {
        "clip-overlay": {"scale": 0.5, "x": 0.5, "y": 0}
      }
    }
  })json";

  const auto loaded = yacut::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  const LoadResult& result = loaded.value();

  // 三条轨道、顺序与草稿一致，其中一条是音频。
  ASSERT_EQ(result.track_order.size(), static_cast<std::size_t>(3));
  EXPECT_EQ(result.track_order[0], result.track_ids.at("v-overlay"));
  EXPECT_EQ(result.track_order[1], result.track_ids.at("v-main"));
  EXPECT_EQ(result.track_order[2], result.track_ids.at("a-music"));
  EXPECT_EQ(result.track_kinds.at(result.track_ids.at("a-music")), TrackKind::audio);

  // 两条视频轨与一条音频轨各一个片段，全部进入统一时间线并按 track_kinds 分流。
  ASSERT_EQ(result.timeline.clips().size(), static_cast<std::size_t>(3));
  EXPECT_EQ(result.timeline.duration().count(), static_cast<std::int64_t>(3'000'000'000));

  const auto overlay_track = result.track_ids.at("v-overlay");
  bool found_reversed = false;
  for (const yacut::core::Clip& clip : result.timeline.clips()) {
    if (clip.track != overlay_track) {
      continue;
    }
    found_reversed = true;
    EXPECT_TRUE(clip.reversed);
    EXPECT_EQ(clip.source_in.count(), static_cast<std::int64_t>(3'000'000'000));
    EXPECT_EQ(clip.source_out.count(), static_cast<std::int64_t>(0));
    EXPECT_EQ(clip.layer, static_cast<std::uint32_t>(1));

    const yacut::core::LayerTransform* transform =
        result.effect_params.find(clip.track, clip.id);
    ASSERT_TRUE(transform != nullptr);
    EXPECT_NEAR(transform->translate_x, 640.0, 1e-9);
    EXPECT_NEAR(transform->translate_y, 0.0, 1e-9);
    EXPECT_NEAR(transform->scale_x, 0.5, 1e-9);
  }
  EXPECT_TRUE(found_reversed);
}

TEST(DraftLoader, RequiresUniqueClipIdPerTrackAndAllowsSameClipIdAcrossTracks) {
  Fixture fixture;
  constexpr std::string_view draft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {"a1": "media/a.mp4"},
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"type": "video", "asset": "a1",
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0, "out": 1000}},
        {"id": "", "type": "video", "asset": "a1",
         "timeline": {"start": 1000, "end": 2000},
         "source": {"in": 0, "out": 1000}},
        {"id": "dup", "type": "video", "asset": "a1",
         "timeline": {"start": 2000, "end": 3000},
         "source": {"in": 0, "out": 1000}},
        {"id": "dup", "type": "video", "asset": "a1",
         "timeline": {"start": 3000, "end": 4000},
         "source": {"in": 0, "out": 1000}}
      ]},
      {"id": "t2", "kind": "video", "clips": [
        {"id": "dup", "type": "video", "asset": "a1",
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0, "out": 1000}}
      ]}
    ]
  })json";

  const auto loaded = yacut::draft::load_draft(draft, fixture.paths, fixture.opener);
  ASSERT_TRUE(loaded.has_value());
  // 同轨 t1 内的第二个 dup 被跳过；不同轨 t2 的 dup 合法且拿到独立 ClipId。
  ASSERT_EQ(loaded.value().timeline.clips().size(), static_cast<std::size_t>(2));
  const auto id0 = loaded.value().timeline.clips()[0].id;
  const auto id1 = loaded.value().timeline.clips()[1].id;
  EXPECT_TRUE(id0 != yacut::core::ClipId{0});
  EXPECT_TRUE(id1 != yacut::core::ClipId{0});
  EXPECT_NE(id0, id1);
  EXPECT_TRUE(has_warning(loaded.value(), "missing or empty id"));
  EXPECT_TRUE(has_warning(loaded.value(), "duplicate id 'dup'"));
}

TEST(DraftLoader, AssignsStableIdsAcrossEditsAndPreventsScopedKeyCollision) {
  Fixture fixture;
  DraftIdRegistry registry;
  constexpr std::string_view before = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {"a1": "media/a.mp4"},
    "tracks": [
      {"id": "a", "kind": "video", "clips": [
        {"id": "b_c", "type": "video", "asset": "a1",
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0, "out": 1000}}
      ]}
    ]
  })json";

  // 前方插入新素材、新轨道与新片段，并加入易撞 '_' 拼接键的 track="a_b", clip="c"。
  constexpr std::string_view after = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {
      "bgm": "media/bgm.m4a",
      "a1": "media/a.mp4"
    },
    "tracks": [
      {"id": "a_b", "kind": "video", "clips": [
        {"id": "c", "type": "video", "asset": "a1",
         "timeline": {"start": 0, "end": 500},
         "source": {"in": 0, "out": 500}}
      ]},
      {"id": "a", "kind": "video", "clips": [
        {"id": "b_c", "type": "video", "asset": "a1",
         "timeline": {"start": 500, "end": 1500},
         "source": {"in": 0, "out": 1000}}
      ]}
    ]
  })json";

  const auto loaded_before =
      yacut::draft::load_draft(before, fixture.paths, fixture.opener, &registry);
  const auto loaded_after =
      yacut::draft::load_draft(after, fixture.paths, fixture.opener, &registry);
  ASSERT_TRUE(loaded_before.has_value());
  ASSERT_TRUE(loaded_after.has_value());

  // 持久表保证已有 asset / track / clip 的运行时 ID 绝对稳定。
  EXPECT_EQ(loaded_after.value().assets.at("a1"), loaded_before.value().assets.at("a1"));
  EXPECT_EQ(loaded_after.value().track_ids.at("a"), loaded_before.value().track_ids.at("a"));

  const yacut::core::ClipId keep_before = loaded_before.value().timeline.clips().front().id;
  const auto track_a = loaded_after.value().track_ids.at("a");
  const auto track_ab = loaded_after.value().track_ids.at("a_b");
  yacut::core::ClipId keep_after = 0;
  yacut::core::ClipId other_after = 0;
  for (const yacut::core::Clip& clip : loaded_after.value().timeline.clips()) {
    if (clip.track == track_a) {
      keep_after = clip.id;
    } else if (clip.track == track_ab) {
      other_after = clip.id;
    }
  }
  EXPECT_EQ(keep_after, keep_before);
  EXPECT_NE(other_after, yacut::core::ClipId{0});
  EXPECT_NE(other_after, keep_after);
}

TEST(DraftLoader, TimelineAutoEndEmptyDefaultRoundTripAndDynamicRecalc) {
  Fixture fixture;

  // 1) Empty content draft (only graphic with "end": "auto") -> compiles to 10000 ms & round-trips.
  constexpr std::string_view kBlankAuto = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {"bg_mist": "effects/ambient.yafx"},
    "tracks": [
      {
        "id": "v_bg",
        "kind": "video",
        "clips": [
          {"id": "c_bg", "type": "graphic", "asset": "bg_mist",
           "timeline": {"start": 0, "end": "auto"}}
        ]
      }
    ]
  })json";

  const auto parsed_blank = yacut::draft::parse_draft(kBlankAuto);
  ASSERT_TRUE(parsed_blank.has_value());
  ASSERT_TRUE(parsed_blank.value().document.topology != nullptr);
  ASSERT_EQ(parsed_blank.value().document.topology->tracks.size(), 1U);
  ASSERT_EQ(parsed_blank.value().document.topology->tracks[0].clips.size(), 1U);
  EXPECT_TRUE(parsed_blank.value().document.topology->tracks[0].clips[0].auto_end);
  EXPECT_EQ(yacut::draft::resolve_auto_end_ms(*parsed_blank.value().document.topology), 10000);

  // Round-trip serialization preserves "end": "auto".
  const std::string serialized = yacut::draft::serialize_draft(parsed_blank.value().document);
  EXPECT_NE(serialized.find("\"end\": \"auto\""), std::string::npos);
  const auto reparsed = yacut::draft::parse_draft(serialized);
  ASSERT_TRUE(reparsed.has_value());
  EXPECT_EQ(*reparsed.value().document.topology, *parsed_blank.value().document.topology);

  yacut::draft::DraftIdRegistry registry;
  const auto compiled_blank =
      yacut::draft::compile_draft(parsed_blank.value().document, fixture.paths, fixture.opener,
                                  &registry);
  ASSERT_TRUE(compiled_blank.has_value());
  ASSERT_EQ(compiled_blank.value().timeline.clips().size(), 1U);
  EXPECT_EQ(compiled_blank.value().timeline.clips()[0].source_out.count(), 10'000'000'000LL);
  EXPECT_EQ(compiled_blank.value().timeline.duration().count(), 10'000'000'000LL);

  // 2) Add a 25000ms video clip + auto image/text/adjustment -> auto clips expand to 25000ms.
  constexpr std::string_view kExpanded = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {
      "bg_mist": "effects/ambient.yafx",
      "logo": "media/logo.png",
      "a1": "media/a.mp4"
    },
    "tracks": [
      {
        "id": "v_bg",
        "kind": "video",
        "clips": [
          {"id": "c_bg", "type": "graphic", "asset": "bg_mist",
           "timeline": {"start": 0, "end": "auto"}}
        ]
      },
      {
        "id": "v_main",
        "kind": "video",
        "clips": [
          {"id": "c_vid", "type": "video", "asset": "a1",
           "timeline": {"start": 0, "end": 25000},
           "source": {"in": 0}}
        ]
      },
      {
        "id": "v_ov",
        "kind": "video",
        "clips": [
          {"id": "c_img", "type": "image", "asset": "logo",
           "timeline": {"start": 500, "end": "auto"}},
          {"id": "c_txt", "type": "text", "text": "Title",
           "timeline": {"start": 1000, "end": "auto"}}
        ]
      },
      {
        "id": "v_adj",
        "kind": "video",
        "adjustment": true,
        "clips": [
          {"id": "c_adj", "type": "adjustment",
           "timeline": {"start": 0, "end": "auto"},
           "effects": [{"id": "fx1", "builtin": "color_grade"}]}
        ]
      }
    ]
  })json";

  const auto parsed_expanded = yacut::draft::parse_draft(kExpanded);
  ASSERT_TRUE(parsed_expanded.has_value());
  EXPECT_EQ(yacut::draft::resolve_auto_end_ms(*parsed_expanded.value().document.topology), 25000);
  const auto compiled_expanded =
      yacut::draft::compile_draft(parsed_expanded.value().document, fixture.paths, fixture.opener,
                                  &registry);
  ASSERT_TRUE(compiled_expanded.has_value());
  const auto bg_track_id = compiled_expanded.value().track_ids.at("v_bg");
  std::int64_t bg_end_ns = 0;
  for (const yacut::core::Clip& c : compiled_expanded.value().timeline.clips()) {
    if (c.track == bg_track_id) {
      bg_end_ns = c.timeline_start.count() + (c.source_out.count() - c.source_in.count());
    }
  }
  EXPECT_EQ(bg_end_ns, 25'000'000'000LL);
  EXPECT_EQ(compiled_expanded.value().timeline.duration().count(), 25'000'000'000LL);

  // 3) Shrink video clip to 4000ms -> L2 diff triggers recompile & auto clip shrinks to 4000ms.
  constexpr std::string_view kShrunk = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {
      "bg_mist": "effects/ambient.yafx",
      "logo": "media/logo.png",
      "a1": "media/a.mp4"
    },
    "tracks": [
      {
        "id": "v_bg",
        "kind": "video",
        "clips": [
          {"id": "c_bg", "type": "graphic", "asset": "bg_mist",
           "timeline": {"start": 0, "end": "auto"}}
        ]
      },
      {
        "id": "v_main",
        "kind": "video",
        "clips": [
          {"id": "c_vid", "type": "video", "asset": "a1",
           "timeline": {"start": 0, "end": 4000},
           "source": {"in": 0}}
        ]
      }
    ]
  })json";

  const auto parsed_shrunk = yacut::draft::parse_draft(kShrunk);
  ASSERT_TRUE(parsed_shrunk.has_value());
  EXPECT_EQ(yacut::draft::diff_draft_level(parsed_expanded.value().document,
                                           parsed_shrunk.value().document),
            yacut::draft::DraftChangeLevel::l2_topology);
  EXPECT_EQ(yacut::draft::resolve_auto_end_ms(*parsed_shrunk.value().document.topology), 4000);
  const auto compiled_shrunk =
      yacut::draft::compile_draft(parsed_shrunk.value().document, fixture.paths, fixture.opener,
                                  &registry);
  ASSERT_TRUE(compiled_shrunk.has_value());
  bg_end_ns = 0;
  for (const yacut::core::Clip& c : compiled_shrunk.value().timeline.clips()) {
    if (c.track == bg_track_id) {
      bg_end_ns = c.timeline_start.count() + (c.source_out.count() - c.source_in.count());
    }
  }
  EXPECT_EQ(bg_end_ns, 4'000'000'000LL);
  EXPECT_EQ(compiled_shrunk.value().timeline.duration().count(), 4'000'000'000LL);
}
