// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

#include "yacut/config.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/error.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/editor_runtime.hpp"
#include "yacut/editor/player.hpp"
#include "yacut/hal/audio_output.hpp"
#include "yacut/hal/surface.hpp"
#include "yacut/editor/video_pipeline.hpp"
#include "yacut/hal/mock/mock_renderer.hpp"
#if defined(_WIN32) && YACUT_HAS_VULKAN
#include "yacut/platform/windows/windows_backends.hpp"
#endif
#include "support/test_framework.hpp"

namespace {

using yacut::core::ErrorCode;
using yacut::core::Expected;
using yacut::core::AssetId;
using yacut::core::Status;
using yacut::core::TransportSnapshot;
using yacut::core::TransportState;
using yacut::draft::AssetOpener;
using yacut::editor::EditorConfig;
using yacut::editor::YACutEditor;
using yacut::editor::YACutPlayer;
using yacut::hal::SurfaceInfo;
using yacut::hal::VideoSurface;

class FakeOpener final : public AssetOpener {
 public:
  Status open(std::string_view, std::string_view path) override {
    if (path.find("missing") != std::string_view::npos) {
      return ErrorCode::container_open_failed;
    }
    return {};
  }
};

// mock 上下文按设计拒绝 CPU 缓冲导入；编辑器链路需要 CPU 上传能力，
// 这里只在测试内提供透传导入，其余行为仍委托给 mock。
class CpuTestContext final : public yacut::hal::IGpuContext {
 public:
  explicit CpuTestContext(yacut::hal::IGpuContext& inner) : inner_(inner) {}

  yacut::core::SerialExecutor& executor() noexcept override { return inner_.executor(); }

  yacut::core::FrameBufferPool& texture_pool(
      const yacut::hal::TextureDescriptor& descriptor) override {
    return inner_.texture_pool(descriptor);
  }

  Expected<yacut::hal::ImportedTexture> import_texture(
      const yacut::hal::ExternalTexture& external) override {
    if (external.kind != yacut::hal::TextureKind::cpu_buffer) {
      return inner_.import_texture(external);
    }
    if (external.native_handle == nullptr || !external.owner.valid()) {
      return ErrorCode::invalid_argument;
    }
    yacut::hal::ImportedTexture imported;
    imported.frame = external.owner;
    return imported;
  }

 private:
  yacut::hal::IGpuContext& inner_;
};

class CpuTestRenderer final : public yacut::hal::IRenderer,
                              public yacut::hal::ICompositorRenderer {
 public:
  yacut::hal::RendererCapabilities query_capabilities() const noexcept override {
    return mock_.query_capabilities();
  }

  // 只产出空的输出纹理：本用例验证运输状态机，不关心像素。
  // 不保留图层帧，避免测试渲染器比图层缓冲池活得更久。
  yacut::core::Task<Expected<yacut::hal::RenderResult>> render(
      const yacut::hal::RenderRequest& request,
      const yacut::core::VideoToken& token) override {
    if (token.cancelled()) {
      co_return ErrorCode::cancelled;
    }
    yacut::core::BufferHandle handle = context_.texture_pool(request.output).acquire();
    if (!handle.valid()) {
      co_return ErrorCode::render_failed;
    }
    if (auto* texture = handle.as<yacut::hal::GpuTexture>(); texture != nullptr) {
      texture->color = request.output_color;
      texture->completion_fence = 0;
    }
    yacut::hal::RenderResult result;
    result.frame = yacut::core::FrameRef(std::move(handle));
    co_return result;
  }

  std::chrono::nanoseconds latency() const noexcept override { return std::chrono::milliseconds(1); }

  yacut::hal::IGpuContext& context() noexcept override { return context_; }

  yacut::hal::ICompositorRenderer* compositor_renderer() noexcept override { return this; }

 private:
  yacut::hal::MockRenderer mock_;
  CpuTestContext context_{mock_.context()};
};

class FakeSurface final : public VideoSurface {
 public:
  Status present(const yacut::core::VideoToken& token,
                 const yacut::core::FrameRef&) override {
    last_presented_ts_ns_.store(token.timeline_ts.count(), std::memory_order_release);
    presented_.fetch_add(1, std::memory_order_acq_rel);
    return {};
  }

  SurfaceInfo info() const override { return SurfaceInfo{640, 360}; }
  void detach_renderer() noexcept override { destroyed_.fetch_add(1, std::memory_order_acq_rel); }

  std::size_t presented() const noexcept { return presented_.load(std::memory_order_acquire); }
  std::size_t destroyed() const noexcept { return destroyed_.load(std::memory_order_acquire); }
  std::chrono::nanoseconds last_presented_ts() const noexcept {
    return std::chrono::nanoseconds{last_presented_ts_ns_.load(std::memory_order_acquire)};
  }

 private:
  std::atomic<std::size_t> presented_{0};
  std::atomic<std::size_t> destroyed_{0};
  std::atomic<std::int64_t> last_presented_ts_ns_{-1};
};

struct Fixture {
  explicit Fixture(std::string root)
      : opener(std::make_shared<FakeOpener>()), config{std::move(root), opener} {}

  std::shared_ptr<FakeOpener> opener;
  EditorConfig config;

  Expected<std::unique_ptr<YACutEditor>> make() {
    return YACutEditor::create(config);
  }
};

constexpr std::string_view kDraft = R"json({
  "version": 1,
  "canvas": {"width": 1280, "height": 720},
  "assets": {"a1": "media/a.mp4"},
  "tracks": [
    {"id": "t1", "kind": "video", "clips": [
      {"id": "c1", "type": "video", "asset": "a1", "layer": 0,
       "timeline": {"start": 0, "end": 3000},
       "source": {"in": 0, "out": 3000}}
    ]}
  ],
  "params": {
    "clips": {
      "c1": {"scale": 1.0, "x": 0.5, "y": 0.5}
    }
  }
})json";

constexpr std::string_view kEmptyDraft = R"json({
  "canvas": {"width": 640, "height": 360},
  "tracks": []
})json";

constexpr std::string_view kEmptyDraftWide = R"json({
  "canvas": {"width": 800, "height": 450},
  "tracks": []
})json";

constexpr std::string_view kAudioOnlyDraft = R"json({
  "canvas": {"width": 640, "height": 360},
  "assets": {"a1": "media/audio.mp4"},
  "tracks": [
    {"id": "a1", "kind": "audio", "clips": [
      {"id": "a1-c1", "type": "audio", "asset": "a1",
       "timeline": {"start": 0, "end": 1000},
       "source": {"in": 0, "out": 1000}}
    ]}
  ]
})json";

bool has_warning(const YACutEditor& editor, std::string_view needle) {
  for (const std::string& warning : editor.warnings()) {
    if (warning.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}

const char* media_path() {
  const char* path = std::getenv("YACUT_TEST_MEDIA");
  return path == nullptr || *path == '\0' ? nullptr : path;
}

bool wait_until(YACutPlayer& player,
                bool (*predicate)(const TransportSnapshot&),
                std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate(player.snapshot())) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

bool playing_advanced(const TransportSnapshot& snapshot) {
  return snapshot.state == TransportState::playing && snapshot.playhead.count() > 0;
}

bool paused_at_end(const TransportSnapshot& snapshot) {
  return snapshot.state == TransportState::paused &&
         snapshot.playhead.count() == 1'000'000'000;
}

bool wrapped_to_start(const TransportSnapshot& snapshot) {
  return snapshot.state == TransportState::playing &&
         snapshot.playhead.count() < 500'000'000;
}

std::string clip_json(std::string_view clip_id, std::string_view asset, int duration_ms) {
  return std::string(R"json({"id":")json") + std::string(clip_id) +
         R"json(","type":"video","asset":")json" + std::string(asset) +
         R"json(","timeline":{"start":0,"end":)json" + std::to_string(duration_ms) +
         R"json(},"source":{"in":0,"out":)json" + std::to_string(duration_ms) + R"json(}})json";
}

std::string media_draft(const std::string& file, int duration_ms) {
  return std::string(R"json({"canvas":{"width":320,"height":180},"assets":{"a":")json") +
         file + R"json("},"tracks":[{"id":"t1","kind":"video","clips":[)json" +
         clip_json("t1-c1", "a", duration_ms) + R"json(]}]})json";
}

std::string two_track_draft(const std::string& file, int duration_ms) {
  return std::string(R"json({"canvas":{"width":320,"height":180},"assets":{"a":")json") +
         file + R"json("},"tracks":[)json" +
         R"json({"id":"t1","kind":"video","clips":[)json" +
         clip_json("t1-c1", "a", duration_ms) +
         R"json(]},{"id":"t2","kind":"video","clips":[)json" +
         clip_json("t2-c1", "a", duration_ms) + R"json(]}]})json";
}

}  // namespace

TEST(Editor, LoadsDraftAndExposesCanvas) {
  Fixture fixture{"/project"};
  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();

  EXPECT_FALSE(editor.loaded());
  EXPECT_EQ(editor.duration().count(), static_cast<std::int64_t>(0));

  ASSERT_TRUE(editor.load(kDraft).ok());
  EXPECT_TRUE(editor.loaded());
  EXPECT_EQ(editor.canvas_width(), std::uint32_t{1280});
  EXPECT_EQ(editor.canvas_height(), std::uint32_t{720});
  EXPECT_EQ(editor.duration().count(), static_cast<std::int64_t>(3'000'000'000));
  ASSERT_EQ(editor.track_order().size(), static_cast<std::size_t>(1));
  EXPECT_TRUE(editor.warnings().empty());

  // 变换按画布换算：translate 0.5 -> 640 像素。
  const auto params = editor.effect_params().acquire();
  ASSERT_TRUE(params != nullptr);
  ASSERT_EQ(params->size(), static_cast<std::size_t>(1));
  const yacut::core::LayerTransform* transform =
      params->find(editor.track_order().front(), yacut::core::ClipId{1});
  ASSERT_TRUE(transform != nullptr);
  EXPECT_NEAR(transform->translate_x, 640.0, 1e-6);
  EXPECT_NEAR(transform->translate_y, 360.0, 1e-6);
}

TEST(Editor, EditorContentProvidesVideoTrackView) {
  yacut::editor::EditorContent content;
  yacut::core::Clip video;
  video.id = 1;
  video.track = 11;
  video.asset_id = 7;
  video.source_out = std::chrono::seconds(1);
  ASSERT_TRUE(content.timeline.add_clip(video).ok());

  yacut::core::Clip audio = video;
  audio.id = 2;
  audio.track = 22;
  ASSERT_TRUE(content.timeline.add_clip(audio).ok());
  content.track_kinds.emplace(audio.track, yacut::editor::TrackKind::audio);

  const yacut::core::Timeline video_timeline = content.video_timeline();
  ASSERT_EQ(video_timeline.clips().size(), std::size_t{1});
  EXPECT_EQ(video_timeline.clips().front().id, yacut::core::ClipId{1});
  EXPECT_EQ(content.timeline.clips().size(), std::size_t{2});
  EXPECT_TRUE(content.track_kind(video.track) == yacut::editor::TrackKind::video);
  EXPECT_TRUE(content.track_kind(audio.track) == yacut::editor::TrackKind::audio);

  content.timeline = yacut::core::Timeline{};
  ASSERT_TRUE(content.timeline.add_clip(video).ok());
  EXPECT_EQ(content.video_timeline().clips().size(), std::size_t{1});
}

TEST(Editor, LoadFailureKeepsPreviousContent) {
  Fixture fixture{"/project"};
  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(kDraft).ok());

  const Status failed = editor.load("{ not json");
  EXPECT_FALSE(failed.ok());
  EXPECT_EQ(failed.error(), ErrorCode::invalid_argument);
  EXPECT_EQ(editor.canvas_width(), std::uint32_t{1280});
  EXPECT_EQ(editor.canvas_height(), std::uint32_t{720});
  EXPECT_EQ(editor.duration().count(), static_cast<std::int64_t>(3'000'000'000));
  ASSERT_EQ(editor.track_order().size(), static_cast<std::size_t>(1));
}

TEST(Editor, MissingAssetKeepsClipOffline) {
  Fixture fixture{"/project"};
  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();

  constexpr std::string_view draft = R"json({
    "canvas": {"width": 640, "height": 360},
    "assets": {"a1": "missing.mp4"},
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"id": "c-missing", "type": "video", "asset": "a1",
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0, "out": 1000}}
      ]}
    ]
  })json";
  ASSERT_TRUE(editor.load(draft).ok());
  EXPECT_TRUE(has_warning(editor, "unavailable"));
  // 素材缺失不影响时间线时长：草稿仍可播放，该段按无素材输出。
  EXPECT_EQ(editor.duration().count(), static_cast<std::int64_t>(1'000'000'000));
  EXPECT_EQ(editor.canvas_width(), std::uint32_t{640});

  // 纯视频输入仍只创建既有视频图和输出面，不额外装配空音频参与者。
  auto surface = std::make_shared<FakeSurface>();
  ASSERT_TRUE(editor.attach_surface(surface).ok());
  YACutPlayer& player = editor.player();
  ASSERT_TRUE(player.play().ok());
  ASSERT_TRUE(player.stop().ok());
  ASSERT_TRUE(player.stop().ok());
  ASSERT_TRUE(editor.detach_surface().ok());
  EXPECT_EQ(surface->destroyed(), std::size_t{1});
}

TEST(EditorVideoPipeline, MixedContentDoesNotBuildAudioChain) {
  yacut::editor::EditorRuntime runtime{30};
  CpuTestRenderer renderer;
  FakeSurface surface;
  yacut::editor::VideoPipeline flow(runtime, renderer, &surface);

  yacut::editor::EditorContent content;
  content.canvas_width = 640;
  content.canvas_height = 360;
  content.assets.emplace(7, yacut::editor::AssetEntry{"audio-only.mp4"});
  yacut::core::Clip video;
  video.id = 1;
  video.track = 11;
  video.asset_id = 7;
  video.source_out = std::chrono::seconds(1);
  video.offline = true;
  ASSERT_TRUE(content.timeline.add_clip(video).ok());
  yacut::core::Clip audio = video;
  audio.id = 2;
  audio.track = 22;
  audio.offline = false;
  ASSERT_TRUE(content.timeline.add_clip(audio).ok());
  content.track_kinds.emplace(audio.track, yacut::editor::TrackKind::audio);

  const yacut::editor::VideoCompileResult compiled = flow.compile(content);
  ASSERT_TRUE(compiled.ok());
  EXPECT_EQ(compiled.created_tracks, std::size_t{0});
  EXPECT_TRUE(compiled.tracks.empty());
  EXPECT_TRUE(flow.sink() != nullptr);
}

TEST(EditorVideoPipeline, RepeatedCompileFailedAssemblyAndShutdownAreSafe) {
  yacut::editor::EditorRuntime runtime{30};
  CpuTestRenderer renderer;
  FakeSurface surface;
  yacut::editor::VideoPipeline flow(runtime, renderer, &surface);

  yacut::editor::EditorContent empty;
  empty.canvas_width = 640;
  empty.canvas_height = 360;
  ASSERT_TRUE(flow.compile(empty).ok());
  yacut::core::PreviewSink* sink = flow.sink();
  ASSERT_TRUE(sink != nullptr);
  ASSERT_TRUE(flow.compile(empty).ok());
  EXPECT_EQ(flow.sink(), sink);

  yacut::editor::EditorContent invalid = empty;
  invalid.assets.emplace(7, yacut::editor::AssetEntry{"definitely-missing.mp4"});
  yacut::core::Clip clip;
  clip.id = 1;
  clip.track = 11;
  clip.asset_id = 7;
  clip.source_out = std::chrono::seconds(1);
  ASSERT_TRUE(invalid.timeline.add_clip(clip).ok());
  EXPECT_FALSE(flow.compile(invalid).ok());

  // 失败装配不留下半初始化 TrackRuntime，修复输入后可重新编译并安全拆除。
  ASSERT_TRUE(flow.compile(empty).ok());
  ASSERT_TRUE(flow.sink() != nullptr);
  flow.shutdown();
  flow.shutdown();
  EXPECT_TRUE(flow.sink() == nullptr);
}

TEST(EditorPlayer, AttachRequiresLoadedDraft) {
  Fixture fixture{""};
  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  auto surface = std::make_shared<FakeSurface>();

  const Status attached = editor.attach_surface(surface);
  EXPECT_FALSE(attached.ok());
  EXPECT_EQ(attached.error(), ErrorCode::not_ready);
  EXPECT_FALSE(editor.surface_attached());
}

TEST(EditorPlayer, AudioOnlyDraftDoesNotBuildVideoSource) {
  auto surface = std::make_shared<FakeSurface>();
  Fixture fixture{"/project"};
  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(kAudioOnlyDraft).ok());

  // 音频轨被过滤；FakeOpener 的伪路径不会被视频 reader 再次打开。
  ASSERT_TRUE(editor.attach_surface(surface).ok());
  EXPECT_TRUE(editor.surface_attached());
  ASSERT_TRUE(editor.detach_surface().ok());
  EXPECT_EQ(surface->destroyed(), std::size_t{1});
}

TEST(EditorPlayer, SinglePlayerLifecycle) {
  auto surface = std::make_shared<FakeSurface>();
  Fixture fixture{""};
  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(kEmptyDraft).ok());

  ASSERT_TRUE(editor.attach_surface(surface).ok());
  EXPECT_TRUE(editor.surface_attached());
  YACutPlayer& player = editor.player();

  const Status second = editor.attach_surface(surface);
  EXPECT_FALSE(second.ok());
  EXPECT_EQ(second.error(), ErrorCode::invalid_argument);

  // 音频占位：调用成功且不改变播放状态与代次（不触发 Source barrier）。
  const TransportSnapshot before = player.snapshot();
  EXPECT_TRUE(player.set_volume(0.5F).ok());
  EXPECT_TRUE(player.set_mute(true).ok());
  const TransportSnapshot after = player.snapshot();
  EXPECT_EQ(after.playhead.count(), before.playhead.count());
  EXPECT_EQ(after.epoch, before.epoch);
  EXPECT_TRUE(after.state == before.state);

  ASSERT_TRUE(editor.detach_surface().ok());
  EXPECT_FALSE(editor.surface_attached());

  ASSERT_TRUE(editor.attach_surface(surface).ok());
  const TransportSnapshot snapshot = editor.player().snapshot();
  EXPECT_EQ(snapshot.playhead.count(), static_cast<std::int64_t>(0));
  EXPECT_TRUE(snapshot.state == TransportState::stopped);

  // 编辑器是草稿更新的主体：附着状态下 load 增量更新内容，面板保持可用。
  ASSERT_TRUE(editor.load(kEmptyDraftWide).ok());
  EXPECT_EQ(editor.canvas_width(), std::uint32_t{800});
  EXPECT_EQ(editor.canvas_height(), std::uint32_t{450});
  EXPECT_TRUE(editor.surface_attached());
  EXPECT_EQ(editor.player().snapshot().playhead.count(), static_cast<std::int64_t>(0));
}

TEST(EditorPlayer, ReloadPublishesEffectParamsDuringRebuildAndPreservesOnFailure) {
  std::filesystem::path media;
  for (const std::filesystem::path& candidate :
       {std::filesystem::path("tests/data/media/clip-a.mp4"),
        std::filesystem::path("../tests/data/media/clip-a.mp4"),
        std::filesystem::path("../../tests/data/media/clip-a.mp4")}) {
    if (std::filesystem::exists(candidate)) {
      media = std::filesystem::canonical(candidate);
      break;
    }
  }
  if (media.empty()) {
    std::fprintf(stderr, "    skipped: tests/data/media/clip-a.mp4 not found\n");
    return;
  }

  const std::u8string root_utf8 = media.parent_path().u8string();
  const std::u8string file_utf8 = media.filename().u8string();
  const std::string file(file_utf8.begin(), file_utf8.end());
  Fixture fixture{std::string(root_utf8.begin(), root_utf8.end())};
  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();

  auto make_draft = [&](double sx, double sy, double tx, double ty) {
    return std::string(R"json({"canvas":{"width":640,"height":360},"assets":{"a":")json") +
           file +
           R"json("},"tracks":[{"id":"t1","kind":"video","clips":[{"id":"c1","type":"video","asset":"a",)json" +
           R"json("timeline":{"start":0,"end":1000},"source":{"in":0,"out":1000}}]}],)json" +
           R"json("params":{"clips":{"c1":{"scale_x":)json" + std::to_string(sx) +
           R"json(,"scale_y":)json" + std::to_string(sy) + R"json(,"x":)json" +
           std::to_string(tx) + R"json(,"y":)json" + std::to_string(ty) + R"json(}}}})json";
  };

  ASSERT_TRUE(editor.load(make_draft(1.0, 1.0, 0.1, 0.2)).ok());
  auto surface = std::make_shared<FakeSurface>();
  ASSERT_TRUE(editor.attach_surface(surface).ok());

  // 附着停止态下重载：新参数随 rebuild 在首帧同步/预热前原子发布。
  ASSERT_TRUE(editor.load(make_draft(0.5, 0.5, 0.5, 0.25)).ok());
  const auto after_b = editor.effect_params().acquire();
  ASSERT_TRUE(after_b != nullptr);
  ASSERT_EQ(after_b->size(), std::size_t{1});
  const yacut::core::LayerTransform* tb =
      after_b->find(editor.track_order().front(), yacut::core::ClipId{1});
  ASSERT_TRUE(tb != nullptr);
  EXPECT_NEAR(tb->scale_x, 0.5, 1e-6);
  EXPECT_NEAR(tb->translate_x, 320.0, 1e-6);
  EXPECT_NEAR(tb->translate_y, 90.0, 1e-6);

  // 播放中拒绝重载：不得污染已生效的 EffectParams。
  ASSERT_TRUE(editor.player().play().ok());
  const Status rejected = editor.load(make_draft(2.0, 2.0, 0.9, 0.9));
  EXPECT_FALSE(rejected.ok());
  EXPECT_EQ(rejected.error(), ErrorCode::invalid_argument);
  const auto after_reject = editor.effect_params().acquire();
  ASSERT_TRUE(after_reject != nullptr);
  const yacut::core::LayerTransform* tr =
      after_reject->find(editor.track_order().front(), yacut::core::ClipId{1});
  ASSERT_TRUE(tr != nullptr);
  EXPECT_NEAR(tr->scale_x, 0.5, 1e-6);
  EXPECT_NEAR(tr->translate_x, 320.0, 1e-6);
  EXPECT_NEAR(tr->translate_y, 90.0, 1e-6);

  ASSERT_TRUE(editor.detach_surface().ok());
}

TEST(EditorPlayer, TransportStateMachine) {
  const char* media = media_path();
  if (media == nullptr) {
    std::fprintf(stderr, "    skipped: YACUT_TEST_MEDIA not set\n");
    return;
  }

  const std::filesystem::path path(media);
  const std::u8string root_utf8 = path.parent_path().u8string();
  const std::u8string file_utf8 = path.filename().u8string();
  auto surface = std::make_shared<FakeSurface>();
  Fixture fixture{std::string(root_utf8.begin(), root_utf8.end())};

  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(media_draft(std::string(file_utf8.begin(), file_utf8.end()), 1000)).ok());

  ASSERT_TRUE(editor.attach_surface(surface).ok());
  YACutPlayer& player = editor.player();

  ASSERT_TRUE(player.play().ok());
  ASSERT_TRUE(wait_until(player, &playing_advanced));

  ASSERT_TRUE(player.pause().ok());
  const TransportSnapshot paused = player.snapshot();
  EXPECT_TRUE(paused.state == TransportState::paused);
  EXPECT_TRUE(paused.playhead.count() > 0);
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  EXPECT_EQ(player.snapshot().playhead.count(), paused.playhead.count());

  // 恢复播放不伪造 seek 代次：barrier 与 Source 都不应被重新定位。
  ASSERT_TRUE(player.play().ok());
  EXPECT_EQ(player.snapshot().epoch, paused.epoch);
  ASSERT_TRUE(player.pause().ok());

  // 暂停态定位：播放头移动并刷新一帧（呈现计数增长）。
  const std::size_t before_seek = surface->presented();
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(500)).ok());
  EXPECT_EQ(player.snapshot().playhead.count(), static_cast<std::int64_t>(500'000'000));
  EXPECT_TRUE(player.snapshot().state == TransportState::paused);
  EXPECT_TRUE(surface->presented() > before_seek);

  // 停止：归零且不再播放。
  ASSERT_TRUE(player.stop().ok());
  const TransportSnapshot stopped = player.snapshot();
  EXPECT_TRUE(stopped.state == TransportState::stopped);
  EXPECT_EQ(stopped.playhead.count(), static_cast<std::int64_t>(0));

  // 自然结束：停在尾部并暂停。
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(900)).ok());
  ASSERT_TRUE(player.play().ok());
  ASSERT_TRUE(wait_until(player, &paused_at_end));

  // 尾部再次播放：从零重新开始。
  ASSERT_TRUE(player.play().ok());
  ASSERT_TRUE(wait_until(player, &wrapped_to_start));
  ASSERT_TRUE(player.pause().ok());

  // 定位越界收敛到 [0, 时长]。
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(-100)).ok());
  EXPECT_EQ(player.snapshot().playhead.count(), static_cast<std::int64_t>(0));
  ASSERT_TRUE(player.seek(std::chrono::seconds(5)).ok());
  EXPECT_EQ(player.snapshot().playhead.count(), static_cast<std::int64_t>(1'000'000'000));

  // 循环：到尾部归零并保持播放。
  ASSERT_TRUE(player.set_loop(true).ok());
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(900)).ok());
  ASSERT_TRUE(player.play().ok());
  ASSERT_TRUE(wait_until(player, &wrapped_to_start));
  EXPECT_TRUE(player.pause().ok());

  EXPECT_TRUE(editor.detach_surface().ok());
  EXPECT_EQ(surface->destroyed(), std::size_t{1});
}

TEST(EditorPlayer, TwoTracksShareSource) {
  const char* media = media_path();
  if (media == nullptr) {
    std::fprintf(stderr, "    skipped: YACUT_TEST_MEDIA not set\n");
    return;
  }

  const std::filesystem::path path(media);
  const std::u8string root_utf8 = path.parent_path().u8string();
  const std::u8string file_utf8 = path.filename().u8string();
  auto surface = std::make_shared<FakeSurface>();
  Fixture fixture{std::string(root_utf8.begin(), root_utf8.end())};

  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(
      editor.load(two_track_draft(std::string(file_utf8.begin(), file_utf8.end()), 1000)).ok());
  ASSERT_EQ(editor.track_order().size(), static_cast<std::size_t>(2));

  // 两条链各持独立读取源与解码器：同素材并行推进应持续出帧。
  ASSERT_TRUE(editor.attach_surface(surface).ok());
  YACutPlayer& player = editor.player();
  ASSERT_TRUE(player.play().ok());
  ASSERT_TRUE(wait_until(player, &playing_advanced));
  ASSERT_TRUE(wait_until(player, [](const TransportSnapshot& snapshot) {
    return snapshot.state == TransportState::playing && snapshot.playhead.count() > 300'000'000;
  }));
  EXPECT_TRUE(surface->presented() > 0);

  ASSERT_TRUE(player.stop().ok());
  EXPECT_EQ(player.snapshot().playhead.count(), static_cast<std::int64_t>(0));
  EXPECT_TRUE(editor.detach_surface().ok());
}

namespace {

// 可控阻塞闸门：模拟极端卡死的渲染器/驱动，用于验证停机排空超时不会强拆 UAF。
struct RenderBlockGate {
  std::mutex mutex;
  std::condition_variable cv;
  bool armed = false;
  bool entered = false;
  bool released = false;
  std::atomic<std::size_t> on_pipeline_destroy_calls{0};
  std::atomic<bool> surface_alive{false};
  std::mutex destruct_mutex;
  std::condition_variable destruct_cv;
  bool surface_destructed = false;

  void arm() {
    std::lock_guard<std::mutex> lock(mutex);
    armed = true;
    entered = false;
    released = false;
  }

  void block_if_armed() {
    std::unique_lock<std::mutex> lock(mutex);
    if (!armed) {
      return;
    }
    entered = true;
    cv.notify_all();
    cv.wait(lock, [this] { return released; });
  }

  bool wait_entered(std::chrono::milliseconds timeout = std::chrono::seconds(3)) {
    std::unique_lock<std::mutex> lock(mutex);
    return cv.wait_for(lock, timeout, [this] { return entered; });
  }

  void release() {
    {
      std::lock_guard<std::mutex> lock(mutex);
      armed = false;
      released = true;
    }
    cv.notify_all();
  }

  void mark_surface_destructed() {
    surface_alive.store(false, std::memory_order_release);
    {
      std::lock_guard<std::mutex> lock(destruct_mutex);
      surface_destructed = true;
    }
    destruct_cv.notify_all();
  }

  bool wait_surface_destructed(std::chrono::milliseconds timeout = std::chrono::seconds(3)) {
    std::unique_lock<std::mutex> lock(destruct_mutex);
    return destruct_cv.wait_for(lock, timeout, [this] { return surface_destructed; });
  }
};

class BlockingRenderer final : public yacut::hal::IRenderer,
                               public yacut::hal::ICompositorRenderer {
 public:
  explicit BlockingRenderer(std::shared_ptr<RenderBlockGate> gate) : gate_(std::move(gate)) {}

  yacut::hal::RendererCapabilities query_capabilities() const noexcept override {
    return inner_.query_capabilities();
  }

  yacut::core::Task<Expected<yacut::hal::RenderResult>> render(
      const yacut::hal::RenderRequest& request,
      const yacut::core::VideoToken& token) override {
    gate_->block_if_armed();
    co_return co_await inner_.render(request, token);
  }

  std::chrono::nanoseconds latency() const noexcept override { return inner_.latency(); }
  yacut::hal::IGpuContext& context() noexcept override { return inner_.context(); }
  yacut::hal::ICompositorRenderer* compositor_renderer() noexcept override { return this; }

 private:
  std::shared_ptr<RenderBlockGate> gate_;
  CpuTestRenderer inner_;
};

class BlockingSurface final : public VideoSurface {
 public:
  explicit BlockingSurface(std::shared_ptr<RenderBlockGate> gate)
      : gate_(std::move(gate)) {
    gate_->surface_alive.store(true, std::memory_order_release);
  }

  ~BlockingSurface() override { gate_->mark_surface_destructed(); }

  Status present(const yacut::core::VideoToken&, const yacut::core::FrameRef&) override {
    presented_.fetch_add(1, std::memory_order_relaxed);
    return {};
  }

  SurfaceInfo info() const override { return SurfaceInfo{640, 360}; }

  void detach_renderer() noexcept override {
    gate_->on_pipeline_destroy_calls.fetch_add(1, std::memory_order_acq_rel);
  }

  std::size_t presented() const noexcept { return presented_.load(std::memory_order_relaxed); }

 private:
  std::shared_ptr<RenderBlockGate> gate_;
  std::atomic<std::size_t> presented_{0};
};

void register_blocking_renderer(YACutEditor& editor, std::shared_ptr<RenderBlockGate> gate) {
  static_cast<void>(editor.backends().register_backend(
      yacut::core::BackendKind::renderer, "blocking_test",
      [gate = std::move(gate)]() -> Expected<std::unique_ptr<yacut::core::Backend>> {
        auto renderer = std::make_shared<BlockingRenderer>(gate);
        return std::unique_ptr<yacut::core::Backend>(
            std::make_unique<yacut::hal::RendererBackend>("blocking_test", std::move(renderer)));
      }));
}

std::optional<std::filesystem::path> resolve_repo_media() {
  if (const char* env = media_path(); env != nullptr && std::filesystem::exists(env)) {
    return std::filesystem::path(env);
  }
  const std::filesystem::path candidates[] = {
      std::filesystem::path("tests/data/media/clip-a.mp4"),
      std::filesystem::path("../tests/data/media/clip-a.mp4"),
      std::filesystem::path("../../tests/data/media/clip-a.mp4"),
  };
  for (const auto& candidate : candidates) {
    if (std::filesystem::exists(candidate)) {
      return std::filesystem::absolute(candidate);
    }
  }
  return std::nullopt;
}

}  // namespace

TEST(EditorPlayer, DetachTimeoutReapsSafelyOnBlockedRender) {
  const std::optional<std::filesystem::path> media = resolve_repo_media();
  ASSERT_TRUE(media.has_value());
  const std::u8string root_utf8 = media->parent_path().u8string();
  const std::u8string file_utf8 = media->filename().u8string();

  auto gate = std::make_shared<RenderBlockGate>();
  auto surface = std::make_shared<BlockingSurface>(gate);

  auto opener = std::make_shared<FakeOpener>();
  EditorConfig config;
  config.resource_root = std::string(root_utf8.begin(), root_utf8.end());
  config.asset_opener = opener;
  config.drain_timeout = std::chrono::milliseconds(80);
  config.refresh_timeout = std::chrono::milliseconds(80);
  config.preferred_renderer = "blocking_test";

  auto created = YACutEditor::create(config);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<YACutEditor> editor = std::move(created).value();
  register_blocking_renderer(*editor, gate);
  ASSERT_TRUE(editor->load(media_draft(std::string(file_utf8.begin(), file_utf8.end()), 1000)).ok());
  ASSERT_TRUE(editor->attach_surface(surface).ok());

  gate->arm();
  ASSERT_TRUE(editor->player().play().ok());
  ASSERT_TRUE(gate->wait_entered());

  // 渲染器卡死超过 drain_timeout：detach_surface 必须快速返回 timeout，
  // 且绝不能在在途协程尚未退出前调用 on_pipeline_destroy 强拆管线。
  const Status detached = editor->detach_surface();
  EXPECT_TRUE(detached.error() == ErrorCode::timeout);
  EXPECT_FALSE(editor->surface_attached());
  EXPECT_EQ(gate->on_pipeline_destroy_calls.load(std::memory_order_acquire), std::size_t{0});

  // 宿主立即释放编辑器与输出面的强引用：后台收尸线程应继续保活直到渲染线程返回。
  editor.reset();
  surface.reset();
  EXPECT_TRUE(gate->surface_alive.load(std::memory_order_acquire));

  // 放行卡死的渲染器：后台收尸线程在在途归零后安全执行 on_pipeline_destroy 并析构输出面。
  gate->release();
  ASSERT_TRUE(gate->wait_surface_destructed());
  EXPECT_EQ(gate->on_pipeline_destroy_calls.load(std::memory_order_acquire), std::size_t{1});
}

TEST(EditorPlayer, RefreshFrameTimeoutTrackedAndReapedSafely) {
  const std::optional<std::filesystem::path> media = resolve_repo_media();
  ASSERT_TRUE(media.has_value());
  const std::u8string root_utf8 = media->parent_path().u8string();
  const std::u8string file_utf8 = media->filename().u8string();

  auto gate = std::make_shared<RenderBlockGate>();
  auto surface = std::make_shared<BlockingSurface>(gate);

  auto opener = std::make_shared<FakeOpener>();
  EditorConfig config;
  config.resource_root = std::string(root_utf8.begin(), root_utf8.end());
  config.asset_opener = opener;
  config.drain_timeout = std::chrono::milliseconds(80);
  config.refresh_timeout = std::chrono::milliseconds(80);
  config.preferred_renderer = "blocking_test";

  auto created = YACutEditor::create(config);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<YACutEditor> editor = std::move(created).value();
  register_blocking_renderer(*editor, gate);
  ASSERT_TRUE(editor->load(media_draft(std::string(file_utf8.begin(), file_utf8.end()), 1000)).ok());
  ASSERT_TRUE(editor->attach_surface(surface).ok());

  // 先进入暂停态，再武装阻塞闸门触发暂停态 seek 的单帧刷新（run_refresh）。
  ASSERT_TRUE(editor->player().play().ok());
  ASSERT_TRUE(editor->player().pause().ok());

  gate->arm();
  const Status sought = editor->player().seek(std::chrono::milliseconds(500));
  EXPECT_TRUE(sought.error() == ErrorCode::timeout);
  ASSERT_TRUE(gate->wait_entered());

  // run_refresh 已纳入统一在途计数：立刻 detach 不得 0ms 强拆，而是超时转交后台收尸。
  const Status detached = editor->detach_surface();
  EXPECT_TRUE(detached.error() == ErrorCode::timeout);
  EXPECT_EQ(gate->on_pipeline_destroy_calls.load(std::memory_order_acquire), std::size_t{0});

  editor.reset();
  surface.reset();
  EXPECT_TRUE(gate->surface_alive.load(std::memory_order_acquire));

  gate->release();
  ASSERT_TRUE(gate->wait_surface_destructed());
  EXPECT_EQ(gate->on_pipeline_destroy_calls.load(std::memory_order_acquire), std::size_t{1});
}

TEST(EditorPlayer, SeekAndRebuildFailWithTimeoutWhenDrainBlocked) {
  const std::optional<std::filesystem::path> media = resolve_repo_media();
  ASSERT_TRUE(media.has_value());
  const std::u8string root_utf8 = media->parent_path().u8string();
  const std::u8string file_utf8 = media->filename().u8string();

  auto gate = std::make_shared<RenderBlockGate>();
  auto surface = std::make_shared<BlockingSurface>(gate);

  auto opener = std::make_shared<FakeOpener>();
  EditorConfig config;
  config.resource_root = std::string(root_utf8.begin(), root_utf8.end());
  config.asset_opener = opener;
  config.drain_timeout = std::chrono::milliseconds(80);
  config.refresh_timeout = std::chrono::milliseconds(80);
  config.preferred_renderer = "blocking_test";

  auto created = YACutEditor::create(config);
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  register_blocking_renderer(editor, gate);
  ASSERT_TRUE(editor.load(media_draft(std::string(file_utf8.begin(), file_utf8.end()), 1000)).ok());
  ASSERT_TRUE(editor.attach_surface(surface).ok());

  gate->arm();
  ASSERT_TRUE(editor.player().play().ok());
  ASSERT_TRUE(gate->wait_entered());

  // 在途帧卡死时，seek 必须返回 timeout 而不得在旧协程活着时操作底层 Reader。
  EXPECT_TRUE(editor.player().seek(std::chrono::milliseconds(300)).error() == ErrorCode::timeout);

  // 同理，load 触发 do_rebuild 排空超时时必须拒绝重建并保持旧草稿画布不变。
  EXPECT_TRUE(editor.load(kEmptyDraftWide).error() == ErrorCode::timeout);
  EXPECT_EQ(editor.canvas_width(), std::uint32_t{320});

  // 放行旧帧后，重建与正常同步拆除全部恢复成功。
  gate->release();
  ASSERT_TRUE(editor.load(kEmptyDraftWide).ok());
  EXPECT_EQ(editor.canvas_width(), std::uint32_t{800});
  EXPECT_TRUE(editor.detach_surface().ok());
  EXPECT_EQ(gate->on_pipeline_destroy_calls.load(std::memory_order_acquire), std::size_t{1});
}

TEST(EditorPlayer, StopAndStoppedSeekRefreshDisplayedFrame) {
  const std::optional<std::filesystem::path> media = resolve_repo_media();
  ASSERT_TRUE(media.has_value());
  const std::u8string root_utf8 = media->parent_path().u8string();
  const std::u8string file_utf8 = media->filename().u8string();

  auto surface = std::make_shared<FakeSurface>();
  Fixture fixture{std::string(root_utf8.begin(), root_utf8.end())};
  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(media_draft(std::string(file_utf8.begin(), file_utf8.end()), 1000)).ok());
  ASSERT_TRUE(editor.attach_surface(surface).ok());
  YACutPlayer& player = editor.player();

  // 先播放推进一段并暂停冻结呈现，确保当前画面不在开头且无在途上屏竞争。
  ASSERT_TRUE(player.play().ok());
  ASSERT_TRUE(wait_until(player, [](const TransportSnapshot& snapshot) {
    return snapshot.state == TransportState::playing && snapshot.playhead.count() >= 150'000'000;
  }));
  ASSERT_TRUE(player.pause().ok());
  EXPECT_TRUE(surface->last_presented_ts().count() > 0);

  // stop 只负责停播、排空与状态归零，不主动解码刷新画面。
  const std::size_t before_stop = surface->presented();
  const std::chrono::nanoseconds ts_before_stop = surface->last_presented_ts();
  ASSERT_TRUE(player.stop().ok());
  EXPECT_TRUE(player.snapshot().state == TransportState::stopped);
  EXPECT_EQ(player.snapshot().playhead.count(), static_cast<std::int64_t>(0));
  EXPECT_EQ(surface->presented(), before_stop);
  EXPECT_EQ(surface->last_presented_ts().count(), ts_before_stop.count());

  // stopped 状态下 seek(0) 或任意目标，应立即刷新目标帧到画面。
  const std::size_t before_seek_zero = surface->presented();
  ASSERT_TRUE(player.seek(std::chrono::nanoseconds::zero()).ok());
  EXPECT_TRUE(player.snapshot().state == TransportState::stopped);
  EXPECT_EQ(player.snapshot().playhead.count(), static_cast<std::int64_t>(0));
  EXPECT_TRUE(surface->presented() > before_seek_zero);
  EXPECT_EQ(surface->last_presented_ts().count(), static_cast<std::int64_t>(0));

  const std::size_t before_seek = surface->presented();
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(400)).ok());
  EXPECT_TRUE(player.snapshot().state == TransportState::stopped);
  EXPECT_EQ(player.snapshot().playhead.count(), static_cast<std::int64_t>(400'000'000));
  EXPECT_TRUE(surface->presented() > before_seek);
  EXPECT_EQ(surface->last_presented_ts().count(), static_cast<std::int64_t>(400'000'000));

  // 再次 stop 后重新 play，仍能从头正常推进。
  ASSERT_TRUE(player.stop().ok());
  ASSERT_TRUE(player.play().ok());
  ASSERT_TRUE(wait_until(player, &playing_advanced));
  ASSERT_TRUE(editor.detach_surface().ok());
}

TEST(EditorPlayer, ProgressCallbackReachesExactOneOnNaturalCompletion) {
  const std::optional<std::filesystem::path> media = resolve_repo_media();
  ASSERT_TRUE(media.has_value());
  const std::u8string root_utf8 = media->parent_path().u8string();
  const std::u8string file_utf8 = media->filename().u8string();

  auto surface = std::make_shared<FakeSurface>();
  Fixture fixture{std::string(root_utf8.begin(), root_utf8.end())};
  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  // 250ms 短草稿：快速自然播放到片尾，验证 RationalFps(30000/1001) 与终态 progress == 1.0。
  ASSERT_TRUE(editor.load(media_draft(std::string(file_utf8.begin(), file_utf8.end()), 250)).ok());

  yacut::editor::PlayerConfig player_cfg;
  player_cfg.fps = yacut::core::RationalFps{30000, 1001};
  player_cfg.fill_mode = yacut::core::FillMode::aspect_fill;
  ASSERT_TRUE(editor.attach_surface(surface, nullptr, player_cfg).ok());

  std::mutex cb_mutex;
  std::condition_variable cb_cv;
  std::vector<TransportSnapshot> events;
  bool reached_end = false;

  YACutPlayer& player = editor.player();
  player.set_progress_callback([&](const TransportSnapshot& p) {
    {
      std::lock_guard<std::mutex> lock(cb_mutex);
      events.push_back(p);
      if (p.progress >= 1.0 && p.state == TransportState::paused) {
        reached_end = true;
      }
    }
    cb_cv.notify_all();
  });

  ASSERT_TRUE(player.play().ok());
  {
    std::unique_lock<std::mutex> lock(cb_mutex);
    ASSERT_TRUE(cb_cv.wait_for(lock, std::chrono::seconds(5), [&] { return reached_end; }));
  }

  ASSERT_FALSE(events.empty());
  const TransportSnapshot& last = events.back();
  EXPECT_EQ(last.duration.count(), static_cast<std::int64_t>(250'000'000));
  EXPECT_EQ(last.playhead.count(), static_cast<std::int64_t>(250'000'000));
  EXPECT_EQ(last.progress, 1.0);
  EXPECT_TRUE(last.state == TransportState::paused);
  const TransportSnapshot final_snap = player.snapshot();
  EXPECT_EQ(final_snap.duration.count(), static_cast<std::int64_t>(250'000'000));
  EXPECT_EQ(final_snap.progress, 1.0);
  ASSERT_TRUE(editor.detach_surface().ok());
}

TEST(EditorVideoPipeline, ReplaceSinkPreservesWarmTrackChains) {
  const std::optional<std::filesystem::path> media = resolve_repo_media();
  ASSERT_TRUE(media.has_value());

  yacut::editor::EditorRuntime runtime{yacut::core::RationalFps{30, 1}};
  CpuTestRenderer renderer;
  FakeSurface preview_surface;

  struct CountingCommitter final : public yacut::core::IFrameCommitter {
    Status commit(const yacut::core::VideoToken&, const yacut::core::FrameRef&) override {
      ++committed;
      return {};
    }
    std::size_t committed = 0;
  } committer;

  yacut::editor::VideoPipeline flow(runtime, renderer, &preview_surface);
  yacut::editor::EditorContent content;
  content.canvas_width = 320;
  content.canvas_height = 180;
  content.duration = std::chrono::milliseconds(500);
  content.assets.emplace(1, yacut::editor::AssetEntry{media->string()});
  yacut::core::Clip clip;
  clip.id = 1;
  clip.track = 10;
  clip.asset_id = 1;
  clip.timeline_start = std::chrono::nanoseconds::zero();
  clip.source_in = std::chrono::nanoseconds::zero();
  clip.source_out = std::chrono::milliseconds(500);
  ASSERT_TRUE(content.timeline.add_clip(clip).ok());
  content.track_kinds.emplace(10, yacut::editor::TrackKind::video);

  ASSERT_TRUE(flow.compile(content).ok());
  ASSERT_EQ(flow.track_count(), std::size_t{1});
  ASSERT_TRUE(flow.sink() != nullptr);
  ASSERT_TRUE(flow.export_sink() == nullptr);

  // 原位热切换到 ExportSink：保留既有轨道链（track_count 不变），可执行导出帧提交。
  ASSERT_TRUE(flow.attach_export_sink(committer).ok());
  EXPECT_EQ(flow.track_count(), std::size_t{1});
  EXPECT_TRUE(flow.sink() == nullptr);
  ASSERT_TRUE(flow.export_sink() != nullptr);

  yacut::core::VideoToken token;
  token.context.id = 0;
  token.context.epoch = 1;
  token.context.output_kind = yacut::core::OutputKind::export_;
  token.timeline_ts = std::chrono::nanoseconds::zero();
  const auto res = yacut::core::sync_wait(flow.execute(token));
  EXPECT_TRUE(res.status == yacut::core::ExecStatus::ok);
  EXPECT_EQ(committer.committed, std::size_t{1});

  // 再热切回 PreviewSink：轨道链依然原位保留。
  ASSERT_TRUE(flow.attach_preview_sink(preview_surface).ok());
  EXPECT_EQ(flow.track_count(), std::size_t{1});
  EXPECT_TRUE(flow.sink() != nullptr);
  EXPECT_TRUE(flow.export_sink() == nullptr);
}

TEST(EditorPlayer, ScrubBeforeActivateReturnsNotReady) {
  Fixture fixture{"."};
  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  YACutPlayer& player = created.value()->player();

  EXPECT_EQ(player.begin_scrub().error(), ErrorCode::not_ready);
  EXPECT_EQ(player.scrub_to(std::chrono::milliseconds(100)).error(), ErrorCode::not_ready);
  EXPECT_EQ(player.end_scrub().error(), ErrorCode::not_ready);
}

TEST(EditorPlayer, ScrubSessionCoalescesAndEndsPausedWithoutAutoResume) {
  const std::optional<std::filesystem::path> media = resolve_repo_media();
  ASSERT_TRUE(media.has_value());
  const std::u8string root_utf8 = media->parent_path().u8string();
  const std::u8string file_utf8 = media->filename().u8string();

  auto surface = std::make_shared<FakeSurface>();
  Fixture fixture{std::string(root_utf8.begin(), root_utf8.end())};
  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(media_draft(std::string(file_utf8.begin(), file_utf8.end()), 800)).ok());
  ASSERT_TRUE(editor.attach_surface(surface).ok());

  YACutPlayer& player = editor.player();
  ASSERT_TRUE(player.play().ok());
  ASSERT_TRUE(wait_until(player, &playing_advanced));

  // begin_scrub() 停播并进入 Scrub 会话，重复调用幂等。
  ASSERT_TRUE(player.begin_scrub().ok());
  ASSERT_TRUE(player.begin_scrub().ok());
  EXPECT_TRUE(player.snapshot().state == TransportState::paused);

  // 高频非阻塞 scrub_to()：混合 auto_velocity 与 keyframe 策略。
  for (int i = 1; i <= 15; ++i) {
    yacut::editor::ScrubOptions opts;
    opts.accuracy = (i % 3 == 0) ? yacut::editor::ScrubAccuracy::keyframe
                                 : yacut::editor::ScrubAccuracy::auto_velocity;
    ASSERT_TRUE(player.scrub_to(std::chrono::milliseconds(i * 40), opts).ok());
  }

  // end_scrub(final_pos) 精确定帧并严格保持暂停态（引擎绝不自动恢复播放）。
  const std::size_t before_end = surface->presented();
  ASSERT_TRUE(player.end_scrub(std::chrono::milliseconds(320)).ok());
  EXPECT_TRUE(player.snapshot().state == TransportState::paused);
  EXPECT_EQ(player.snapshot().playhead.count(), static_cast<std::int64_t>(320'000'000));
  EXPECT_TRUE(surface->presented() > before_end);
  EXPECT_EQ(surface->last_presented_ts().count(), static_cast<std::int64_t>(320'000'000));

  // 重复 end_scrub() 幂等，之后上层可按业务策略自行决定恢复 play()。
  ASSERT_TRUE(player.end_scrub().ok());
  EXPECT_TRUE(player.snapshot().state == TransportState::paused);
  ASSERT_TRUE(player.play().ok());
  ASSERT_TRUE(wait_until(player, [](const yacut::core::TransportSnapshot& s) {
    return s.state == TransportState::playing && s.playhead > std::chrono::milliseconds(340);
  }));
  ASSERT_TRUE(editor.detach_surface().ok());
}

TEST(EditorPlayer, SlowScrubUnderHighDecodeLatencyDoesNotOscillateToKeyframe) {
  const std::optional<std::filesystem::path> media = resolve_repo_media();
  ASSERT_TRUE(media.has_value());
  const std::u8string root_utf8 = media->parent_path().u8string();
  const std::u8string file_utf8 = media->filename().u8string();

  class SlowScrubSurface final : public VideoSurface {
   public:
    Status present(const yacut::core::VideoToken& token,
                   const yacut::core::FrameRef&) override {
      if (token.scrub.active) {
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        {
          std::lock_guard<std::mutex> lock(mu_);
          if (token.scrub.accuracy == yacut::core::SeekAccuracy::keyframe) {
            ++keyframe_steps_;
          } else {
            ++exact_steps_;
          }
        }
        cv_.notify_all();
      }
      return {};
    }
    SurfaceInfo info() const override { return SurfaceInfo{640, 360}; }

    bool wait_for_steps(std::size_t min_count, std::chrono::milliseconds timeout) const {
      std::unique_lock<std::mutex> lock(mu_);
      return cv_.wait_for(lock, timeout,
                          [&] { return (exact_steps_ + keyframe_steps_) >= min_count; });
    }

    std::size_t keyframe_steps() const {
      std::lock_guard<std::mutex> lock(mu_);
      return keyframe_steps_;
    }
    std::size_t exact_steps() const {
      std::lock_guard<std::mutex> lock(mu_);
      return exact_steps_;
    }

   private:
    mutable std::mutex mu_;
    mutable std::condition_variable cv_;
    std::size_t keyframe_steps_ = 0;
    std::size_t exact_steps_ = 0;
  };

  auto surface = std::make_shared<SlowScrubSurface>();
  Fixture fixture{std::string(root_utf8.begin(), root_utf8.end())};
  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(media_draft(std::string(file_utf8.begin(), file_utf8.end()), 1000)).ok());
  ASSERT_TRUE(editor.attach_surface(surface).ok());

  YACutPlayer& player = editor.player();
  ASSERT_TRUE(player.begin_scrub().ok());

  // 模拟 1.5x 匀速慢拖（每 20ms 推进 30ms 时间线），单步呈现/解码耗时 60ms 触发合并；
  // 真实速度仅 1.5x，绝不应因 decode 耗时被吞掉而误判快甩切入 keyframe 模式反复跳回关键帧。
  for (int i = 1; i <= 15; ++i) {
    ASSERT_TRUE(player.scrub_to(std::chrono::milliseconds(i * 30)).ok());
    if (i == 1) {
      ASSERT_TRUE(surface->wait_for_steps(1, std::chrono::seconds(10)));
    } else if (i == 15) {
      ASSERT_TRUE(surface->wait_for_steps(2, std::chrono::seconds(10)));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  ASSERT_TRUE(player.end_scrub(std::chrono::milliseconds(450)).ok());

  EXPECT_TRUE(surface->exact_steps() >= std::size_t{2});
  EXPECT_EQ(surface->keyframe_steps(), std::size_t{0});
  ASSERT_TRUE(editor.detach_surface().ok());
}

TEST(EditorPlayer, Draft12BackwardScrub4To6sIsMonotonic) {
  const std::filesystem::path draft_path =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / "drafts" /
      "12-preview-image-overlay-720p.json";
  if (!std::filesystem::exists(draft_path)) {
    return;
  }
  std::ifstream ifs(draft_path);
  ASSERT_TRUE(static_cast<bool>(ifs));
  std::string draft_json((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());

  class RealFileOpener final : public AssetOpener {
   public:
    Status open(std::string_view, std::string_view path) override {
      if (!std::filesystem::exists(std::filesystem::path(path))) {
        return ErrorCode::container_open_failed;
      }
      return {};
    }
  };

  auto opener = std::make_shared<RealFileOpener>();
  EditorConfig cfg{draft_path.parent_path().string(), opener};
  // 慢速/TSan CI 机器上纯软解 + CPU 合成单帧可能超过默认 2s 上限，放宽超时避免误判超时丢步。
  cfg.drain_timeout = std::chrono::milliseconds(10000);
  cfg.refresh_timeout = std::chrono::milliseconds(10000);
  auto created = YACutEditor::create(cfg);
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(draft_json).ok());

  class MonotonicTraceSurface final : public VideoSurface {
   public:
    Status present(const yacut::core::VideoToken& token,
                   const yacut::core::FrameRef&) override {
      if (token.scrub.active) {
        {
          std::lock_guard<std::mutex> lock(mu_);
          steps_.push_back({token.timeline_ts, token.scrub.accuracy});
        }
        cv_.notify_all();
      }
      return {};
    }
    SurfaceInfo info() const override { return SurfaceInfo{1280, 720}; }

    bool wait_for_steps(std::size_t min_count, std::chrono::milliseconds timeout) const {
      std::unique_lock<std::mutex> lock(mu_);
      return cv_.wait_for(lock, timeout, [&] { return steps_.size() >= min_count; });
    }

    std::vector<std::pair<std::chrono::nanoseconds, yacut::core::SeekAccuracy>> steps() const {
      std::lock_guard<std::mutex> lock(mu_);
      return steps_;
    }

   private:
    mutable std::mutex mu_;
    mutable std::condition_variable cv_;
    std::vector<std::pair<std::chrono::nanoseconds, yacut::core::SeekAccuracy>> steps_;
  };

  auto surface = std::make_shared<MonotonicTraceSurface>();
  ASSERT_TRUE(editor.attach_surface(surface).ok());
  YACutPlayer& player = editor.player();
  ASSERT_TRUE(player.begin_scrub().ok());

  // 从 6.0s 反向慢拖到 3.5s（覆盖 4~6s 区间，跨多个 1s GOP）：首拍也不应闪跳回前序关键帧，全程严格单调递减。
  // 在关键检查点等待至少 1 步落屏，避免慢速/TSan CI 上纯墙钟循环在首帧或少于 5 步解码完之前就提前结束。
  std::size_t checkpoint_min_steps = 0;
  for (int ms = 5950; ms >= 3500; ms -= 50) {
    ASSERT_TRUE(player.scrub_to(std::chrono::milliseconds(ms)).ok());
    if ((5950 - ms) % 500 == 0 || ms == 3500) {
      ++checkpoint_min_steps;
      ASSERT_TRUE(surface->wait_for_steps(checkpoint_min_steps, std::chrono::seconds(15)));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  ASSERT_TRUE(player.end_scrub(std::chrono::milliseconds(3500)).ok());

  const auto steps = surface->steps();
  ASSERT_TRUE(steps.size() >= std::size_t{5});
  for (std::size_t i = 0; i < steps.size(); ++i) {
    EXPECT_TRUE(steps[i].second == yacut::core::SeekAccuracy::exact);
    if (i > 0) {
      EXPECT_TRUE(steps[i].first <= steps[i - 1].first);
    }
  }
  ASSERT_TRUE(editor.detach_surface().ok());
}

TEST(EditorPlayer, Draft13RenderPlanMultiSourceCutAndOverlapTransitionPresentCleanly) {
  const std::filesystem::path draft_path =
      std::filesystem::path(YACUT_SOURCE_DIR) /
      "tests/data/drafts/13-preview-renderplan-overlap-720p.json";
  if (!std::filesystem::exists(draft_path)) {
    return;
  }
  std::ifstream ifs(draft_path);
  ASSERT_TRUE(static_cast<bool>(ifs));
  std::string draft_json((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());

  class RealFileOpener final : public AssetOpener {
   public:
    Status open(std::string_view, std::string_view path) override {
      if (!std::filesystem::exists(std::filesystem::path(path))) {
        return ErrorCode::container_open_failed;
      }
      return {};
    }
  };

  auto opener = std::make_shared<RealFileOpener>();
  EditorConfig cfg{draft_path.parent_path().string(), opener};
  // 慢速/TSan CI 机器上纯软解 + CPU 合成单帧可能超过默认 2s 上限，放宽超时避免偶发误判超时。
  cfg.drain_timeout = std::chrono::milliseconds(10000);
  cfg.refresh_timeout = std::chrono::milliseconds(10000);
  auto created = YACutEditor::create(cfg);
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(draft_json).ok());
  EXPECT_TRUE(editor.warnings().empty());

  auto surface = std::make_shared<FakeSurface>();
  ASSERT_TRUE(editor.attach_surface(surface).ok());
  YACutPlayer& player = editor.player();

  // 1. Clip 1 (BigBuckBunny [0, 3s))
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(500)).ok());
  const std::uint64_t p1 = surface->presented();
  EXPECT_TRUE(p1 > 0);

  // 2. 同源硬切 Clip 2 (BigBuckBunny [3s, 6s))
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(3500)).ok());
  const std::uint64_t p2 = surface->presented();
  EXPECT_TRUE(p2 > p1);

  // 3. 异源硬切 Clip 3 (Sintel [6s, 10s))
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(7000)).ok());
  const std::uint64_t p3 = surface->presented();
  EXPECT_TRUE(p3 > p2);

  // 4. 异源交叠转场 [9s, 10s) (Sintel + BigBuckBunny 双路并发叠化)
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(9500)).ok());
  const std::uint64_t p4 = surface->presented();
  EXPECT_TRUE(p4 > p3);

  ASSERT_TRUE(editor.release_resources().ok());
}

TEST(EditorPlayer, AutoPrewarmsOnActivateAndSupportsExplicitPrepare) {
  const std::optional<std::filesystem::path> media = resolve_repo_media();
  ASSERT_TRUE(media.has_value());
  const std::u8string root_utf8 = media->parent_path().u8string();
  const std::u8string file_utf8 = media->filename().u8string();

  Fixture fixture{std::string(root_utf8.begin(), root_utf8.end())};
  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(media_draft(std::string(file_utf8.begin(), file_utf8.end()), 1500)).ok());

  // 未激活播放器时 prepare() 返回 not_ready。
  EXPECT_EQ(editor.player().prepare().error(), ErrorCode::not_ready);

  // attach_surface() 激活播放器后自动向后台预热 Strand 投递非阻塞首拍预热（不阻塞主线程）。
  auto surface = std::make_shared<FakeSurface>();
  ASSERT_TRUE(editor.attach_surface(surface).ok());
  YACutPlayer& player = editor.player();

  // 显式非阻塞 prepare() 与强同步 wait_ready=true 均可安全调用。
  ASSERT_TRUE(player.prepare().ok());
  ASSERT_TRUE(player.prepare(yacut::editor::PrepareOptions{
                                 std::chrono::milliseconds(200), /*wait_ready=*/true})
                  .ok());

  ASSERT_TRUE(player.play().ok());
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (surface->presented() == 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_TRUE(surface->presented() > 0);
  ASSERT_TRUE(editor.detach_surface().ok());
}

TEST(EditorPlayer, NonPassthroughSurfaceReceivesCpuReadbackOnFakeGpuRenderer) {
  using namespace yacut::hal;

  // 模拟具备 GPU 色彩转换能力与 native_texture 输出的离屏 GPU 渲染器，
  // 验证非直通 VideoSurface（attach_renderer 返回 false）会自动经 ReadbackPresenterAdapter 回读为 cpu_buffer。
  class FakeGpuContext final : public IGpuContext {
   public:
    explicit FakeGpuContext(IGpuContext& inner) : inner_(inner) {}

    yacut::core::SerialExecutor& executor() noexcept override { return inner_.executor(); }
    yacut::core::FrameBufferPool& texture_pool(const TextureDescriptor& descriptor) override {
      return inner_.texture_pool(descriptor);
    }
    Expected<ImportedTexture> import_texture(const ExternalTexture& external) override {
      if (external.kind == TextureKind::cpu_buffer) {
        ImportedTexture imported;
        imported.frame = external.owner;
        return imported;
      }
      return inner_.import_texture(external);
    }
    Status readback(const yacut::core::FrameRef& frame, const ReadbackTarget& target) override {
      const auto* tex = frame.as<GpuTexture>();
      if (tex == nullptr || tex->width != target.width || tex->height != target.height ||
          target.data == nullptr) {
        return ErrorCode::invalid_argument;
      }
      if (tex->kind == TextureKind::cpu_buffer) {
        return IGpuContext::readback(frame, target);
      }
      readback_calls.fetch_add(1, std::memory_order_acq_rel);
      const std::size_t row_bytes = static_cast<std::size_t>(target.width) * 4U;
      const std::size_t stride = target.stride == 0 ? row_bytes : target.stride;
      for (std::uint32_t y = 0; y < target.height; ++y) {
        std::uint8_t* row = target.data + static_cast<std::size_t>(y) * stride;
        for (std::uint32_t x = 0; x < target.width; ++x) {
          row[x * 4U + 0] = 0x11U;  // B
          row[x * 4U + 1] = 0x22U;  // G
          row[x * 4U + 2] = 0x33U;  // R
          row[x * 4U + 3] = 0xFFU;  // A
        }
      }
      return {};
    }

    std::atomic<std::size_t> readback_calls{0};

   private:
    IGpuContext& inner_;
  };

  class FakeGpuRenderer final : public IRenderer,
                                public ICompositorRenderer,
                                public IColorConvertRenderer {
   public:
    FakeGpuRenderer() : ctx_(mock_.context()) {}

    IGpuContext& context() noexcept override { return ctx_; }
    ICompositorRenderer* compositor_renderer() noexcept override { return this; }
    IColorConvertRenderer* color_convert_renderer() noexcept override { return this; }

    RendererCapabilities query_capabilities() const noexcept override {
      return mock_.query_capabilities();
    }
    yacut::core::Task<Expected<RenderResult>> render(
        const RenderRequest& request, const yacut::core::VideoToken& token) override {
      if (token.cancelled()) co_return ErrorCode::cancelled;
      auto handle = ctx_.texture_pool(request.output).acquire();
      if (!handle.valid()) co_return ErrorCode::render_failed;
      auto* tex = handle.as<GpuTexture>();
      tex->kind = request.output.kind;
      tex->format = request.output.format;
      tex->width = request.output.width;
      tex->height = request.output.height;
      tex->native_texture = tex;  // 非空伪 GPU 句柄
      RenderResult res;
      res.frame = yacut::core::FrameRef(std::move(handle));
      co_return res;
    }
    std::chrono::nanoseconds latency() const noexcept override { return std::chrono::milliseconds(1); }

    bool supports_input(PixelFormat format) const noexcept override {
      return format == PixelFormat::bgra8 || format == PixelFormat::rgba8 ||
             format == PixelFormat::nv12 || format == PixelFormat::yuv420p;
    }
    yacut::core::Task<Expected<RenderResult>> render(
        const ColorConvertRequest& request, const yacut::core::VideoToken& token) override {
      if (token.cancelled()) co_return ErrorCode::cancelled;
      TextureDescriptor desc{TextureKind::native_texture, request.output_format,
                             request.output_width, request.output_height};
      auto handle = ctx_.texture_pool(desc).acquire();
      if (!handle.valid()) co_return ErrorCode::render_failed;
      auto* tex = handle.as<GpuTexture>();
      tex->kind = TextureKind::native_texture;
      tex->format = request.output_format;
      tex->width = request.output_width;
      tex->height = request.output_height;
      tex->native_texture = tex;
      RenderResult res;
      res.frame = yacut::core::FrameRef(std::move(handle));
      co_return res;
    }

    FakeGpuContext& fake_ctx() noexcept { return ctx_; }

   private:
    MockRenderer mock_;
    FakeGpuContext ctx_;
  };

  class CpuOnlyInspectSurface final : public VideoSurface {
   public:
    SurfaceInfo info() const override { return SurfaceInfo{320, 180}; }
    bool attach_renderer(std::shared_ptr<IRenderer>) override { return false; }
    Status present(const yacut::core::VideoToken&, const yacut::core::FrameRef& frame) override {
      const auto* tex = frame.as<GpuTexture>();
      if (tex == nullptr || tex->native_texture == nullptr) {
        return ErrorCode::invalid_argument;
      }
      last_kind.store(static_cast<int>(tex->kind), std::memory_order_release);
      if (tex->kind == TextureKind::cpu_buffer) {
        const auto* px = static_cast<const std::uint8_t*>(tex->native_texture);
        first_b.store(px[0], std::memory_order_release);
        first_g.store(px[1], std::memory_order_release);
        first_r.store(px[2], std::memory_order_release);
      }
      presented.fetch_add(1, std::memory_order_acq_rel);
      return {};
    }

    std::atomic<std::size_t> presented{0};
    std::atomic<int> last_kind{-1};
    std::atomic<std::uint8_t> first_b{0};
    std::atomic<std::uint8_t> first_g{0};
    std::atomic<std::uint8_t> first_r{0};
  };

  const std::optional<std::filesystem::path> media = resolve_repo_media();
  ASSERT_TRUE(media.has_value());
  const std::u8string root_utf8 = media->parent_path().u8string();
  const std::u8string file_utf8 = media->filename().u8string();

  auto fake_gpu = std::make_shared<FakeGpuRenderer>();
  auto opener = std::make_shared<FakeOpener>();
  EditorConfig cfg;
  cfg.resource_root = std::string(root_utf8.begin(), root_utf8.end());
  cfg.asset_opener = opener;
  cfg.preferred_renderer = "fake_gpu_test";

  auto created = YACutEditor::create(cfg);
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.backends()
                  .register_backend(
                      yacut::core::BackendKind::renderer, "fake_gpu_test",
                      [fake_gpu]() -> Expected<std::unique_ptr<yacut::core::Backend>> {
                        return std::unique_ptr<yacut::core::Backend>(
                            std::make_unique<RendererBackend>("fake_gpu_test", fake_gpu));
                      })
                  .ok());
  ASSERT_TRUE(editor.load(media_draft(std::string(file_utf8.begin(), file_utf8.end()), 1000)).ok());

  auto surface = std::make_shared<CpuOnlyInspectSurface>();
  ASSERT_TRUE(editor.attach_surface(surface).ok());
  EXPECT_TRUE(editor.using_gpu_renderer());

  ASSERT_TRUE(editor.player().seek(std::chrono::milliseconds(100)).ok());
  EXPECT_TRUE(surface->presented.load(std::memory_order_acquire) > 0);
  EXPECT_EQ(surface->last_kind.load(std::memory_order_acquire),
            static_cast<int>(TextureKind::cpu_buffer));
  EXPECT_TRUE(fake_gpu->fake_ctx().readback_calls.load(std::memory_order_acquire) > 0);
  EXPECT_EQ(surface->first_b.load(std::memory_order_acquire), std::uint8_t{0x11});
  EXPECT_EQ(surface->first_g.load(std::memory_order_acquire), std::uint8_t{0x22});
  EXPECT_EQ(surface->first_r.load(std::memory_order_acquire), std::uint8_t{0x33});

  ASSERT_TRUE(editor.release_resources().ok());
}

TEST(EditorPlayer, EditorConfigFpsDefaultsTo30AndDrivesPlayback) {
  auto opener = std::make_shared<FakeOpener>();

  // 1. 非法帧率在 create 阶段被拒绝。
  {
    EditorConfig bad_num;
    bad_num.asset_opener = opener;
    bad_num.fps = yacut::core::RationalFps{0, 1};
    auto created = YACutEditor::create(bad_num);
    EXPECT_FALSE(created.has_value());
    EXPECT_TRUE(created.error() == ErrorCode::invalid_argument);

    EditorConfig bad_den;
    bad_den.asset_opener = opener;
    bad_den.fps = yacut::core::RationalFps{60, 0};
    auto created2 = YACutEditor::create(bad_den);
    EXPECT_FALSE(created2.has_value());
    EXPECT_TRUE(created2.error() == ErrorCode::invalid_argument);
  }

  // 2. 默认帧率为 30/1，且 clone() 继承配置帧率。
  {
    EditorConfig default_cfg;
    default_cfg.asset_opener = opener;
    EXPECT_EQ(default_cfg.fps, (yacut::core::RationalFps{30, 1}));

    auto created = YACutEditor::create(default_cfg);
    ASSERT_TRUE(created.has_value());
    EXPECT_EQ(created.value()->fps(), (yacut::core::RationalFps{30, 1}));

    EditorConfig custom_cfg;
    custom_cfg.asset_opener = opener;
    custom_cfg.fps = yacut::core::RationalFps{24, 1};
    auto custom_editor = YACutEditor::create(custom_cfg);
    ASSERT_TRUE(custom_editor.has_value());
    EXPECT_EQ(custom_editor.value()->fps(), (yacut::core::RationalFps{24, 1}));
    auto cloned = custom_editor.value()->clone();
    ASSERT_TRUE(cloned.has_value());
    EXPECT_EQ(cloned.value()->fps(), (yacut::core::RationalFps{24, 1}));
  }

  // 3. 默认 60fps 播放（不显式传 PlayerConfig::fps）按 60/1 时钟网格驱动帧时刻。
  const std::optional<std::filesystem::path> media = resolve_repo_media();
  ASSERT_TRUE(media.has_value());
  const std::u8string root_utf8 = media->parent_path().u8string();
  const std::u8string file_utf8 = media->filename().u8string();

  class TsRecordingSurface final : public VideoSurface {
   public:
    Status present(const yacut::core::VideoToken& token, const yacut::core::FrameRef&) override {
      std::lock_guard<std::mutex> lock(mutex_);
      timestamps_.push_back(token.timeline_ts);
      return {};
    }
    SurfaceInfo info() const override { return SurfaceInfo{320, 180}; }
    std::vector<std::chrono::nanoseconds> timestamps() const {
      std::lock_guard<std::mutex> lock(mutex_);
      return timestamps_;
    }

   private:
    mutable std::mutex mutex_;
    std::vector<std::chrono::nanoseconds> timestamps_;
  };

  auto verify_playback_fps = [&](yacut::core::RationalFps fps) {
    EditorConfig cfg;
    cfg.resource_root = std::string(root_utf8.begin(), root_utf8.end());
    cfg.asset_opener = opener;
    cfg.fps = fps;
    cfg.prefer_gpu = false;

    auto created = YACutEditor::create(cfg);
    ASSERT_TRUE(created.has_value());
    YACutEditor& editor = *created.value();
    EXPECT_EQ(editor.fps(), fps);
    ASSERT_TRUE(
        editor.load(media_draft(std::string(file_utf8.begin(), file_utf8.end()), 400)).ok());

    auto surface = std::make_shared<TsRecordingSurface>();
    // 不传 PlayerConfig::fps，应自动沿用 EditorConfig::fps。
    ASSERT_TRUE(editor.attach_surface(surface).ok());

    std::mutex cb_mutex;
    std::condition_variable cb_cv;
    bool reached_end = false;
    editor.player().set_progress_callback([&](const TransportSnapshot& p) {
      if (p.progress >= 1.0 && p.state == TransportState::paused) {
        {
          std::lock_guard<std::mutex> lock(cb_mutex);
          reached_end = true;
        }
        cb_cv.notify_all();
      }
    });

    ASSERT_TRUE(editor.player().play().ok());
    {
      std::unique_lock<std::mutex> lock(cb_mutex);
      ASSERT_TRUE(cb_cv.wait_for(lock, std::chrono::seconds(5), [&] { return reached_end; }));
    }

    const auto timestamps = surface->timestamps();
    ASSERT_TRUE(timestamps.size() >= 3U);

    // 验证所有呈现帧时间戳均严格落在对应 fps 时钟网格上，且存在小于 20ms 的帧步进（针对 60fps）。
    bool saw_nonzero_grid_step = false;
    std::chrono::nanoseconds min_positive_step{std::chrono::seconds(10)};
    for (std::size_t i = 0; i < timestamps.size(); ++i) {
      const auto ts = timestamps[i];
      if (ts.count() > 0) {
        // 找到时钟网格上最接近的 index，校验精确对齐。
        const auto approx_idx = static_cast<std::uint64_t>(std::llround(
            (static_cast<long double>(ts.count()) * static_cast<long double>(fps.num)) /
            (1'000'000'000.0L * static_cast<long double>(fps.den))));
        EXPECT_EQ(ts, fps.timestamp(approx_idx));
        saw_nonzero_grid_step = true;
      }
      if (i > 0 && timestamps[i] > timestamps[i - 1]) {
        min_positive_step = std::min(min_positive_step, timestamps[i] - timestamps[i - 1]);
      }
    }
    EXPECT_TRUE(saw_nonzero_grid_step);
    if (fps == yacut::core::RationalFps{60, 1}) {
      // 60fps 帧间隔约 16.67ms，显著小于 30fps 的 33.33ms；TSan 减速 5-10x 可能跳帧，网格对齐已由上方断言覆盖。
#if defined(__SANITIZE_THREAD__)
      constexpr bool kRunningUnderTsan = true;
#elif defined(__has_feature)
      constexpr bool kRunningUnderTsan = __has_feature(thread_sanitizer);
#else
      constexpr bool kRunningUnderTsan = false;
#endif
      if (!kRunningUnderTsan) {
        EXPECT_TRUE(min_positive_step <= std::chrono::milliseconds(20));
      }
    }
    ASSERT_TRUE(editor.detach_surface().ok());
  };

  verify_playback_fps(yacut::core::RationalFps{60, 1});
  verify_playback_fps(yacut::core::RationalFps{24, 1});
}

#if defined(_WIN32) && YACUT_HAS_VULKAN
TEST(EditorPlayer, VulkanOffscreenHotRetargetPlayerGrabberExporter) {
  const std::optional<std::filesystem::path> media = resolve_repo_media();
  ASSERT_TRUE(media.has_value());
  const std::u8string root_utf8 = media->parent_path().u8string();
  const std::u8string file_utf8 = media->filename().u8string();

  auto opener = std::make_shared<FakeOpener>();
  EditorConfig cfg;
  cfg.resource_root = std::string(root_utf8.begin(), root_utf8.end());
  cfg.asset_opener = opener;
  cfg.prefer_gpu = true;

  auto created = YACutEditor::create(cfg);
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  static_cast<void>(yacut::platform::windows::register_windows_backends(editor.backends()));
  ASSERT_TRUE(editor.load(media_draft(std::string(file_utf8.begin(), file_utf8.end()), 600)).ok());

  auto surface = std::make_shared<FakeSurface>();
  ASSERT_TRUE(editor.attach_surface(surface).ok());
  if (!editor.using_gpu_renderer()) {
    // 无 Vulkan 驱动/设备的 CI 环境跳过 GPU 断言。
    ASSERT_TRUE(editor.release_resources().ok());
    return;
  }

  // 1. Player（非直通 FakeSurface 自动走 VulkanGpuContext::readback）
  ASSERT_TRUE(editor.player().seek(std::chrono::milliseconds(150)).ok());
  EXPECT_TRUE(surface->presented() > 0);

  // 2. 热切 Grabber（保留离屏 Vulkan 渲染器与共享管线，走 readback 出 BGRA）
  ASSERT_TRUE(editor.retarget_to_grabber().ok());
  EXPECT_TRUE(editor.using_gpu_renderer());
  auto grabbed = editor.grabber().grab(std::chrono::milliseconds(200));
  ASSERT_TRUE(grabbed.has_value());
  EXPECT_EQ(grabbed.value().width, std::uint32_t{320});
  EXPECT_EQ(grabbed.value().height, std::uint32_t{180});
  EXPECT_EQ(grabbed.value().pixels.size(), std::size_t{320U * 180U * 4U});

  // 3. 热切 Exporter（继续复用 Vulkan 渲染器与共享管线，走 readback 送软编出 MP4）
  const std::filesystem::path out_mp4 =
      std::filesystem::temp_directory_path() / "yacut_issue21_vulkan_retarget.mp4";
  std::error_code ec;
  std::filesystem::remove(out_mp4, ec);
  yacut::editor::ExportConfig exp_cfg;
  exp_cfg.output_path = out_mp4.string();
  exp_cfg.video.enabled = true;
  exp_cfg.video.fps = yacut::core::RationalFps{10, 1};
  exp_cfg.audio.enabled = false;
  ASSERT_TRUE(editor.retarget_to_exporter(exp_cfg).ok());
  EXPECT_TRUE(editor.using_gpu_renderer());
  ASSERT_TRUE(editor.exporter().start().ok());
  ASSERT_TRUE(editor.exporter().wait().ok());
  EXPECT_TRUE(std::filesystem::exists(out_mp4));
  EXPECT_TRUE(std::filesystem::file_size(out_mp4, ec) > 0U);
  std::filesystem::remove(out_mp4, ec);

  // 4. 热切回 Player（恢复书签，零崩溃）
  const std::size_t before_return = surface->presented();
  ASSERT_TRUE(editor.retarget_to_player(surface).ok());
  EXPECT_TRUE(editor.using_gpu_renderer());
  EXPECT_TRUE(surface->presented() > before_return);

  ASSERT_TRUE(editor.release_resources().ok());
}
#endif

TEST(EditorPlayer, SilentAudioFallbackWhenAudioDeviceOpenFails) {
  const std::optional<std::filesystem::path> media = resolve_repo_media();
  ASSERT_TRUE(media.has_value());
  const std::u8string root_utf8 = media->parent_path().u8string();
  const std::u8string file_utf8 = media->filename().u8string();

  class FailingOpenAudioOutput final : public yacut::hal::IAudioOutput {
   public:
    yacut::core::Status open(const yacut::hal::AudioOutputConfig&) override {
      return yacut::core::ErrorCode::audio_failed;
    }
    yacut::core::Status start(yacut::hal::AudioFillCallback, void*) override {
      return yacut::core::ErrorCode::not_ready;
    }
    void stop() noexcept override {}
    std::chrono::nanoseconds device_latency() const noexcept override { return {}; }
    yacut::hal::AudioOutputConfig format() const noexcept override { return {}; }
    void close() noexcept override {}
  };

  auto opener = std::make_shared<FakeOpener>();
  EditorConfig cfg;
  cfg.resource_root = std::string(root_utf8.begin(), root_utf8.end());
  cfg.asset_opener = opener;
  auto created = YACutEditor::create(cfg);
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(media_draft(std::string(file_utf8.begin(), file_utf8.end()), 600)).ok());

  // 1) 默认 allow_silent_audio_fallback=true：声卡打开失败自动降级纯墙钟静音播放，不阻断画面。
  {
    auto surface = std::make_shared<FakeSurface>();
    auto failing_audio = std::make_shared<FailingOpenAudioOutput>();
    yacut::editor::PlayerConfig pcfg;
    ASSERT_TRUE(editor.attach_surface(surface, failing_audio, pcfg).ok());
    EXPECT_TRUE(editor.player().silent_audio_fallback());

    ASSERT_TRUE(editor.player().play().ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    EXPECT_TRUE(surface->presented() > 0);
    ASSERT_TRUE(editor.player().pause().ok());
    ASSERT_TRUE(editor.player().seek(std::chrono::milliseconds(200)).ok());
    ASSERT_TRUE(editor.player().stop().ok());
    ASSERT_TRUE(editor.detach_surface().ok());
  }

  // 2) 显式 allow_silent_audio_fallback=false：声卡打开失败时必须严格报错。
  {
    auto surface = std::make_shared<FakeSurface>();
    auto failing_audio = std::make_shared<FailingOpenAudioOutput>();
    yacut::editor::PlayerConfig pcfg;
    pcfg.allow_silent_audio_fallback = false;
    const Status st = editor.attach_surface(surface, failing_audio, pcfg);
    EXPECT_EQ(st.error(), ErrorCode::audio_failed);
  }

  ASSERT_TRUE(editor.release_resources().ok());
}

TEST(EditorPlayer, SingleTrackVideoEosPresentsClearedFrameInPreviewAndRecoversOnScrubBack) {
  const std::optional<std::filesystem::path> media = resolve_repo_media();
  ASSERT_TRUE(media.has_value());
  const std::u8string root_utf8 = media->parent_path().u8string();
  const std::u8string file_utf8 = media->filename().u8string();

  auto surface = std::make_shared<FakeSurface>();
  Fixture fixture{std::string(root_utf8.begin(), root_utf8.end())};
  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();

  // clip-a.mp4 约 3s，放进 6000ms 时间线窗口（方案 B：仅传 source.in=0）。
  const std::string draft =
      std::string(R"json({
        "version": 1,
        "canvas": {"width": 320, "height": 180},
        "assets": {"a1": ")json") +
      std::string(file_utf8.begin(), file_utf8.end()) +
      R"json("},
        "tracks": [{"id": "v1", "kind": "video", "clips": [
          {"id": "c1", "type": "video", "asset": "a1", "layer": 0,
           "timeline": {"start": 0, "end": 6000},
           "source": {"in": 0}}
        ]}]
      })json";
  ASSERT_TRUE(editor.load(draft).ok());
  ASSERT_TRUE(editor.attach_surface(surface).ok());

  YACutPlayer& player = editor.player();
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(500)).ok());
  const std::size_t after_in_bounds = surface->presented();
  EXPECT_TRUE(after_in_bounds > 0);
  EXPECT_EQ(surface->last_presented_ts().count(), static_cast<std::int64_t>(500'000'000));

  // Seek 到明确越界区（5000ms > ~3000ms 素材时长）：
  // 预览必须真实上屏清屏帧（presented 递增、时间戳推进到 5000ms），绝不冻在 500ms 旧帧。
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(5000)).ok());
  const std::size_t after_eos = surface->presented();
  EXPECT_TRUE(after_eos > after_in_bounds);
  EXPECT_EQ(surface->last_presented_ts().count(), static_cast<std::int64_t>(5'000'000'000));

  // 从越界区 Scrub 拖回素材有效区间（600ms）：解码器与缓存未被污染，应干净恢复出帧。
  ASSERT_TRUE(player.begin_scrub().ok());
  ASSERT_TRUE(player.end_scrub(std::chrono::milliseconds(600)).ok());
  EXPECT_TRUE(surface->presented() > after_eos);
  EXPECT_EQ(surface->last_presented_ts().count(), static_cast<std::int64_t>(600'000'000));

  ASSERT_TRUE(editor.detach_surface().ok());
}

TEST(Editor, LoadDocumentDirectlyAndAutoDowngradeLevels) {
  struct CountingOpener final : public yacut::draft::AssetOpener {
    Status open(std::string_view /*asset_id*/, std::string_view /*path*/) override {
      ++open_calls;
      return {};
    }
    int open_calls = 0;
  };

  auto opener = std::make_shared<CountingOpener>();
  EditorConfig config;
  config.resource_root = "/project";
  config.asset_opener = opener;
  config.prefer_gpu = false;

  auto created = YACutEditor::create(config);
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();

  // 1. 直接从内存 DraftDocument 加载（零 JSON），首次加载为 l3_media。
  yacut::draft::DraftDocument doc;
  auto media = std::make_shared<yacut::draft::DraftMediaSpec>();
  media->canvas = {1000, 500};
  media->assets.emplace("a1", yacut::draft::DraftAsset{"a1", "media/a.mp4", std::nullopt});
  auto topo = std::make_shared<yacut::draft::DraftTopology>();
  topo->tracks.push_back(yacut::draft::DraftTrack{
      .id = "v1",
      .kind = yacut::draft::TrackKind::video,
      .clips = {yacut::draft::DraftClip{.id = "c1",
                                        .kind = yacut::draft::ClipKind::video,
                                        .asset_id = "a1",
                                        .timeline_start_ms = 0,
                                        .timeline_end_ms = 2000,
                                        .effects = {}}},
      .transitions = {},
  });
  doc.media = media;
  doc.topology = topo;

  ASSERT_TRUE(editor.load(doc).ok());
  EXPECT_EQ(editor.last_change_level(), yacut::draft::DraftChangeLevel::l3_media);
  EXPECT_EQ(opener->open_calls, 1);
  EXPECT_TRUE(editor.document() == doc);

  // clone() 继承结构化 DraftDocument 快照。
  auto cloned = editor.clone();
  ASSERT_TRUE(cloned.has_value());
  EXPECT_TRUE(cloned.value()->document() == doc);

  // 2. 相同语义草稿再次 load -> none 短路，零 AssetOpener 调用。
  ASSERT_TRUE(editor.load(yacut::draft::serialize_draft(doc)).ok());
  EXPECT_EQ(editor.last_change_level(), yacut::draft::DraftChangeLevel::none);
  EXPECT_EQ(opener->open_calls, 1);

  // 3. 仅改视频 transform -> 自动降级 L1，零 AssetOpener 调用且 EffectParams 立即更新。
  yacut::draft::DraftDocument l1_doc = doc;
  auto next_params = std::make_shared<yacut::draft::DraftParams>();
  next_params->set_clip_params(
      "v1", "c1",
      yacut::draft::DraftClipParams{.transform = yacut::draft::DraftTransform{0.5, 0.5, 0.2, 0.1}});
  l1_doc.params = next_params;

  ASSERT_TRUE(editor.load(l1_doc).ok());
  EXPECT_EQ(editor.last_change_level(), yacut::draft::DraftChangeLevel::l1_params);
  EXPECT_EQ(opener->open_calls, 1);
  EXPECT_TRUE(editor.document() == l1_doc);
  const auto snap = editor.effect_params().acquire();
  ASSERT_TRUE(snap != nullptr);
  const auto track_id = editor.id_registry().find_track("v1");
  const auto clip_id =
      editor.id_registry().find_clip(yacut::draft::DraftIdRegistry::make_clip_key({}, "v1", "c1"));
  ASSERT_TRUE(track_id.has_value());
  ASSERT_TRUE(clip_id.has_value());
  const auto* lt = snap->find(*track_id, *clip_id);
  ASSERT_TRUE(lt != nullptr);
  EXPECT_NEAR(lt->scale_x, 0.5, 1e-6);
  EXPECT_NEAR(lt->translate_x, 200.0, 1e-6);
  EXPECT_NEAR(lt->translate_y, 50.0, 1e-6);

  // 4. 改拓扑（timeline_end_ms）-> l2_topology。
  yacut::draft::DraftDocument l2_doc = l1_doc;
  auto next_topo = std::make_shared<yacut::draft::DraftTopology>(*l1_doc.topology);
  next_topo->tracks[0].clips[0].timeline_end_ms = 3000;
  l2_doc.topology = next_topo;
  ASSERT_TRUE(editor.load(l2_doc).ok());
  EXPECT_EQ(editor.last_change_level(), yacut::draft::DraftChangeLevel::l2_topology);
  EXPECT_EQ(editor.duration().count(), static_cast<std::int64_t>(3'000'000'000));

  // 5. 改画布 -> l3_media。
  yacut::draft::DraftDocument l3_doc = l2_doc;
  auto next_media = std::make_shared<yacut::draft::DraftMediaSpec>(*l2_doc.media);
  next_media->canvas.width = 1920;
  l3_doc.media = next_media;
  ASSERT_TRUE(editor.load(l3_doc).ok());
  EXPECT_EQ(editor.last_change_level(), yacut::draft::DraftChangeLevel::l3_media);
  EXPECT_EQ(editor.canvas_width(), static_cast<std::uint32_t>(1920));
}

TEST(Editor, UpdateParamsHotUpdatesTransformWhilePlaying) {
  const char* media = media_path();
  if (media == nullptr) {
    std::fprintf(stderr, "    skipped: YACUT_TEST_MEDIA not set\n");
    return;
  }
  const std::filesystem::path full(media);
  const auto root_u8 = full.parent_path().u8string();
  const auto file_u8 = full.filename().u8string();

  auto created = YACutEditor::create(
      EditorConfig{std::string(root_u8.begin(), root_u8.end()), std::make_shared<FakeOpener>()});
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();

  const std::string draft =
      std::string(R"json({"version":2,"canvas":{"width":640,"height":360},"assets":{"a":")json") +
      std::string(file_u8.begin(), file_u8.end()) +
      R"json("},"tracks":[{"id":"t1","kind":"video","clips":[{"id":"c1","type":"video","asset":"a",)json"
      R"json("timeline":{"start":0,"end":2000},"source":{"in":0}}]}]})json";

  ASSERT_TRUE(editor.load(draft).ok());
  auto surface = std::make_shared<FakeSurface>();
  ASSERT_TRUE(editor.attach_surface(surface).ok());
  ASSERT_TRUE(editor.player().play().ok());

  // 播放态直接热更 L1 transform：不中断播放，原子发布新 EffectParams 并同步 document()。
  ASSERT_TRUE(editor
                  .update_params([](yacut::draft::DraftParams& p) {
                    p.set_clip_params("t1", "c1",
                                      yacut::draft::DraftClipParams{
                                          .transform = yacut::draft::DraftTransform{0.5, 0.5, 0.25, 0.5},
                                      });
                  })
                  .ok());
  EXPECT_EQ(editor.last_change_level(), yacut::draft::DraftChangeLevel::l1_params);
  EXPECT_EQ(editor.player().snapshot().state, yacut::core::TransportState::playing);

  const auto snap = editor.effect_params().acquire();
  ASSERT_TRUE(snap != nullptr);
  const auto* lt = snap->find(editor.track_order().front(), yacut::core::ClipId{1});
  ASSERT_TRUE(lt != nullptr);
  EXPECT_NEAR(lt->scale_x, 0.5, 1e-6);
  EXPECT_NEAR(lt->translate_x, 160.0, 1e-6);
  EXPECT_NEAR(lt->translate_y, 180.0, 1e-6);
  EXPECT_NEAR(editor.document().params->clip_params("t1", "c1").transform.translate_x.constant,
              0.25, 1e-6);

  // 暂停态 L1 热更（直接传 JSON Merge Patch）自动刷新当前静帧上屏。
  ASSERT_TRUE(editor.player().pause().ok());
  const std::size_t presented_before = surface->presented();
  ASSERT_TRUE(editor
                  .update_params(R"json({"clips":{"c1":{"scale":0.8,"x":0.1,"y":0.1}}})json")
                  .ok());
  EXPECT_TRUE(surface->presented() > presented_before);
  EXPECT_NEAR(editor.document().params->clip_params("t1", "c1").transform.scale_x.constant, 0.8,
              1e-6);

  ASSERT_TRUE(editor.detach_surface().ok());

  // Exporter 挂载但未运行（idle 态）：支持自动 detach -> 更新 -> 重新 attach，同步刷新 draft_duration。
  yacut::editor::ExportConfig exp_cfg;
  exp_cfg.output_path =
      (std::filesystem::temp_directory_path() / "yacut_editor_exporter_reattach_test.mp4").string();
  ASSERT_TRUE(editor.attach_exporter(exp_cfg).ok());
  EXPECT_EQ(editor.exporter().snapshot().draft_duration.count(),
            static_cast<std::int64_t>(2'000'000'000));

  // L1 热更直接生效。
  ASSERT_TRUE(editor
                  .update_params([](yacut::draft::DraftParams& p) {
                    p.set_clip_params("t1", "c1", yacut::draft::DraftClipParams{});
                  })
                  .ok());
  EXPECT_EQ(editor.current_target(), yacut::editor::EditorTarget::exporter);

  // L2 改长草稿时长：自动重新 attach exporter，snapshot().draft_duration 同步刷新为 3000ms。
  yacut::draft::DraftDocument longer_doc = editor.document();
  auto next_topo = std::make_shared<yacut::draft::DraftTopology>(*longer_doc.topology);
  next_topo->tracks[0].clips[0].timeline_end_ms = 3000;
  longer_doc.topology = next_topo;
  ASSERT_TRUE(editor.load(longer_doc).ok());
  EXPECT_EQ(editor.current_target(), yacut::editor::EditorTarget::exporter);
  EXPECT_EQ(editor.exporter().snapshot().draft_duration.count(),
            static_cast<std::int64_t>(3'000'000'000));
  ASSERT_TRUE(editor.detach_target().ok());
}
