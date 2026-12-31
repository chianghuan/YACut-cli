// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "yacut/core/audio_layout.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/executor/inline_executor.hpp"
#include "yacut/core/runtime/audio_media_clock.hpp"
#include "yacut/core/runtime/audio_mixer.hpp"
#include "yacut/core/runtime/audio_request.hpp"
#include "yacut/core/runtime/audio_sink.hpp"
#include "yacut/core/runtime/playback_clock.hpp"
#include "yacut/core/runtime/spsc_audio_ring.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/editor/audio_pipeline.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/editor_runtime.hpp"
#include "yacut/editor/exporter.hpp"
#include "yacut/editor/media_probe.hpp"
#include "yacut/editor/player.hpp"
#include "yacut/hal/audio_decoder.hpp"
#include "yacut/hal/surface.hpp"
#include "yacut/hal/mock/mock_audio_output.hpp"
#include "yacut/hal/mock/mock_renderer.hpp"
#if defined(_WIN32)
#include "yacut/platform/windows/windows_backends.hpp"
#endif
#include "support/coroutine_test_support.hpp"
#include "support/test_framework.hpp"

namespace {

using yacut::core::AudioBlock;
using yacut::core::AudioFormat;
using yacut::core::AudioMediaClock;
using yacut::core::AudioMixer;
using yacut::core::AudioRequest;
using yacut::core::AudioResult;
using yacut::core::ErrorCode;
using yacut::core::Expected;
using yacut::core::IAudioCommitter;
using yacut::core::InlineExecutor;
using yacut::core::MediaClockSnapshot;
using yacut::core::OfflineAudioSink;
using yacut::core::PlaybackClock;
using yacut::core::PlaybackClockConfig;
using yacut::core::PlaybackClockMode;
using yacut::core::RealtimeAudioSink;
using yacut::core::SampleRange;
using yacut::core::AssetId;
using yacut::core::SpscAudioRingBuffer;
using yacut::core::ExecStatus;
using yacut::core::Status;
using yacut::core::Task;
using yacut::core::TrackId;
using yacut::editor::AudioPipeline;
using yacut::editor::EditorConfig;
using yacut::editor::EditorRuntime;
using yacut::editor::YACutEditor;
using yacut::editor::YACutPlayer;
using yacut::editor::EditorContent;
using yacut::hal::SurfaceInfo;
using yacut::editor::TrackKind;
using yacut::hal::VideoSurface;
using yacut::hal::MockAudioOutput;
using yacut::test::wait_on;

Task<AudioResult> make_constant_audio(AudioRequest request, float left, float right) {
  AudioBlock block = AudioBlock::silence(request.output_format, request.range.frames);
  for (std::int64_t i = 0; i < block.frames; ++i) {
    if (block.format.channel_count >= 1) block.channel_data(0)[i] = left;
    if (block.format.channel_count >= 2) block.channel_data(1)[i] = right;
  }
  co_return AudioResult::success(std::move(block), request.range);
}

class RecordingAudioCommitter final : public IAudioCommitter {
 public:
  Status commit(const AudioRequest&, std::span<const float> interleaved_pcm,
                std::size_t frames) override {
    samples.insert(samples.end(), interleaved_pcm.begin(), interleaved_pcm.end());
    total_frames += frames;
    return {};
  }

  std::vector<float> samples;
  std::size_t total_frames = 0;
};

class SimpleOpener final : public yacut::draft::AssetOpener {
 public:
  Status open(std::string_view, std::string_view) override { return {}; }
};

class DummySurface final : public VideoSurface {
 public:
  SurfaceInfo info() const override { return SurfaceInfo{320, 240}; }
  Status present(const yacut::core::VideoToken&, const yacut::core::FrameRef&) override {
    ++presented_;
    return {};
  }

  std::size_t presented() const noexcept { return presented_; }

 private:
  std::size_t presented_ = 0;
};

const char* media_path() {
  const char* path = std::getenv("YACUT_TEST_MEDIA");
  return (path != nullptr && path[0] != '\0') ? path : nullptr;
}

std::size_t count_nonzero(std::span<const float> data) {
  std::size_t n = 0;
  for (float v : data) {
    if (std::fabs(v) > 1e-6F) ++n;
  }
  return n;
}

}  // namespace

TEST(AudioCore, SpscRingWritesReadsUnderrunsAndEpochRejects) {
  SpscAudioRingBuffer ring(8, 2);  // 8 stereo frames
  ring.reset(1);

  const std::vector<float> in = {1.0F, -1.0F, 2.0F, -2.0F, 3.0F, -3.0F, 4.0F, -4.0F};
  // 错误代次被拒绝。
  EXPECT_EQ(ring.write(in, 0), std::size_t{0});
  EXPECT_EQ(ring.readable_frames(), std::size_t{0});

  // 正常写入 4 帧。
  EXPECT_EQ(ring.write(in, 1), std::size_t{4});
  EXPECT_EQ(ring.readable_frames(), std::size_t{4});
  EXPECT_EQ(ring.writable_frames(), std::size_t{4});

  // 读 6 帧：前 4 帧有效，后 2 帧欠载填静音并记 1 次 underrun。
  std::vector<float> out(12, 99.0F);
  EXPECT_EQ(ring.read_or_silence(out), std::size_t{4});
  EXPECT_EQ(ring.played_frames(), std::uint64_t{4});
  EXPECT_EQ(ring.underruns(), std::uint64_t{1});
  EXPECT_NEAR(out[0], 1.0F, 1e-6F);
  EXPECT_NEAR(out[7], -4.0F, 1e-6F);
  EXPECT_NEAR(out[8], 0.0F, 1e-6F);
  EXPECT_NEAR(out[11], 0.0F, 1e-6F);

  // 跨边界环绕写入 6 帧再读出验证连续性。
  std::vector<float> wrap_in(12, 0.5F);
  EXPECT_EQ(ring.write(wrap_in, 1), std::size_t{6});
  std::vector<float> wrap_out(12, 0.0F);
  EXPECT_EQ(ring.read_or_silence(wrap_out), std::size_t{6});
  EXPECT_NEAR(wrap_out[0], 0.5F, 1e-6F);
  EXPECT_NEAR(wrap_out[11], 0.5F, 1e-6F);
}

TEST(AudioCore, AudioMediaClockAdvancesBySamplesAndSubtractsLatency) {
  auto fake_now = std::chrono::steady_clock::time_point{std::chrono::seconds(5)};
  AudioMediaClock clock(48000, [&fake_now] { return fake_now; });
  clock.reset_anchor(std::chrono::milliseconds(100), 1.0, 2, true, 48000);

  // 硬件消费 24000 帧（500ms @ 48kHz），设备输出延迟 150ms（例如蓝牙耳机）。
  clock.on_frames_consumed(24000, std::chrono::milliseconds(150));
  const MediaClockSnapshot snap1 = clock.snapshot();
  EXPECT_TRUE(snap1.running);
  EXPECT_EQ(snap1.epoch, std::uint64_t{2});
  // 100ms + (500ms - 150ms) = 450ms。
  EXPECT_EQ(snap1.playhead, std::chrono::milliseconds(450));

  // 回调间隙短时墙钟插值（+10ms -> 460ms），超过 50ms 上限被钳制在 +50ms（500ms）。
  fake_now += std::chrono::milliseconds(10);
  EXPECT_EQ(clock.snapshot().playhead, std::chrono::milliseconds(460));
  fake_now += std::chrono::milliseconds(200);
  EXPECT_EQ(clock.snapshot().playhead, std::chrono::milliseconds(500));
}

TEST(AudioCore, SpscRingConcurrentResetNeverCorruptsReadOrWritePosition) {
  SpscAudioRingBuffer ring(1024, 2);
  ring.reset(1);

  std::atomic<bool> stop{false};
  std::atomic<std::uint64_t> current_epoch{1};

  // 生产者线程：持续写入当前代次样本。
  std::thread producer([&]() {
    std::vector<float> block(std::size_t{256} * 2U, 0.25F);
    while (!stop.load(std::memory_order_relaxed)) {
      const std::uint64_t ep = current_epoch.load(std::memory_order_acquire);
      static_cast<void>(ring.write(block, ep));
    }
  });

  // 实时音频回调线程：持续无锁读取，绝不阻塞。
  std::thread consumer([&]() {
    std::vector<float> out(std::size_t{128} * 2U, 0.0F);
    while (!stop.load(std::memory_order_relaxed)) {
      static_cast<void>(ring.read_or_silence(out));
    }
  });

  // 控制面线程：高频连续 reset，验证不会发生 read_pos_ 倒挂或 played_frames_ 污染。
  for (std::uint64_t ep = 2; ep <= 400; ++ep) {
    current_epoch.store(ep, std::memory_order_release);
    ring.reset(ep);
    std::this_thread::yield();
  }

  stop.store(true, std::memory_order_relaxed);
  producer.join();
  consumer.join();

  // 最终 reset 后：写入 64 帧必须立刻完整可读出 64 帧（若 read_pos_ 被旧回调写回高位，此处会读出 0 帧）。
  ring.reset(999);
  EXPECT_EQ(ring.readable_frames(), std::size_t{0});
  EXPECT_EQ(ring.played_frames(), std::uint64_t{0});

  std::vector<float> verify_in(std::size_t{64} * 2U, 0.5F);
  EXPECT_EQ(ring.write(verify_in, 999), std::size_t{64});
  EXPECT_EQ(ring.readable_frames(), std::size_t{64});

  std::vector<float> verify_out(std::size_t{64} * 2U, 0.0F);
  EXPECT_EQ(ring.read_or_silence(verify_out), std::size_t{64});
  EXPECT_EQ(ring.played_frames(), std::uint64_t{64});
  EXPECT_NEAR(verify_out[0], 0.5F, 1e-5F);
  EXPECT_NEAR(verify_out[127], 0.5F, 1e-5F);
}

TEST(AudioCore, AudioMixAndSinksShareUpstreamForRealtimeAndOffline) {
  InlineExecutor executor;
  SpscAudioRingBuffer ring(64, 2);
  ring.reset(1);

  AudioMixer mixer("mix", executor);
  RealtimeAudioSink rt_sink("rt", executor, ring);
  auto pull_two = [](TrackId track, AudioRequest sub) -> Task<AudioResult> {
    if (track == 1) {
      return make_constant_audio(std::move(sub), 0.6F, -0.4F);
    }
    return make_constant_audio(std::move(sub), 0.7F, -0.3F);
  };

  AudioRequest req;
  req.context.epoch = 1;
  req.range = SampleRange{0, 4};
  req.output_format = AudioFormat{48000, 2};

  AudioResult mixed = wait_on(executor, mixer.mix(req, {1, 2}, pull_two));
  EXPECT_EQ(wait_on(executor, rt_sink.consume(req, std::move(mixed))).status, ExecStatus::ok);
  EXPECT_EQ(rt_sink.written_frames(), std::uint64_t{4});

  std::vector<float> rt_out(8, 0.0F);
  EXPECT_EQ(ring.read_or_silence(rt_out), std::size_t{4});
  // 左声道 0.6 + 0.7 = 1.3 -> 限幅 1.0；右声道 -0.4 + -0.3 = -0.7。
  EXPECT_NEAR(rt_out[0], 1.0F, 1e-5F);
  EXPECT_NEAR(rt_out[1], -0.7F, 1e-5F);

  // 主静音时仍产出等长静音块。
  req.master_muted = true;
  AudioResult muted = wait_on(executor, mixer.mix(req, {1, 2}, pull_two));
  EXPECT_EQ(wait_on(executor, rt_sink.consume(req, std::move(muted))).status, ExecStatus::ok);
  std::vector<float> muted_out(8, 1.0F);
  EXPECT_EQ(ring.read_or_silence(muted_out), std::size_t{4});
  EXPECT_EQ(count_nonzero(muted_out), std::size_t{0});

  // 离线导出汇点复用相同混音逻辑。
  RecordingAudioCommitter committer;
  OfflineAudioSink off_sink("off", executor, committer);
  auto pull_one = [](TrackId, AudioRequest sub) -> Task<AudioResult> {
    return make_constant_audio(std::move(sub), 0.25F, 0.5F);
  };

  req.master_muted = false;
  AudioResult off_mixed = wait_on(executor, mixer.mix(req, {1}, pull_one));
  EXPECT_EQ(wait_on(executor, off_sink.consume(req, std::move(off_mixed))).status, ExecStatus::ok);
  EXPECT_EQ(committer.total_frames, std::size_t{4});
  ASSERT_EQ(committer.samples.size(), std::size_t{8});
  EXPECT_NEAR(committer.samples[0], 0.25F, 1e-5F);
  EXPECT_NEAR(committer.samples[1], 0.5F, 1e-5F);
}

TEST(AudioPipeline, IndependentReadersDecodeForwardReverseAndCoexistWithVideo) {
  const char* media = media_path();
  if (media == nullptr) {
    std::fprintf(stderr, "    skipped: YACUT_TEST_MEDIA not set\n");
    return;
  }

  // 1. 直接验证 AudioPipeline 独立音频 Reader 的正放与分段窗口倒放（OfflineAudioSink）。
  EditorRuntime runtime(30);
  EditorContent content;
  content.assets.emplace(1, yacut::editor::AssetEntry{media});
  content.track_kinds.emplace(10, TrackKind::audio);
  content.duration = std::chrono::milliseconds(600);

  yacut::core::Clip fwd;
  fwd.id = 1;
  fwd.track = 10;
  fwd.asset_id = 1;
  fwd.timeline_start = std::chrono::milliseconds(0);
  fwd.source_in = std::chrono::milliseconds(0);
  fwd.source_out = std::chrono::milliseconds(300);
  ASSERT_TRUE(content.timeline.add_clip(fwd).ok());

  yacut::core::Clip rev;
  rev.id = 2;
  rev.track = 10;
  rev.asset_id = 1;
  rev.timeline_start = std::chrono::milliseconds(300);
  rev.source_in = std::chrono::milliseconds(300);
  rev.source_out = std::chrono::milliseconds(0);
  rev.reversed = true;
  ASSERT_TRUE(content.timeline.add_clip(rev).ok());

  RecordingAudioCommitter committer;
  AudioPipeline audio_pipeline(runtime, committer);
  ASSERT_TRUE(audio_pipeline.compile(content).ok());
  EXPECT_TRUE(audio_pipeline.has_tracks());

  // 渲染前半正放（0..300ms）和后半倒放（300..600ms），每次 20ms（960 帧）。
  constexpr std::int64_t kBlock = 960;
  for (std::int64_t start = 0; start < 28800; start += kBlock) {
    AudioRequest req =
        audio_pipeline.make_request(SampleRange{start, kBlock}, 0, {}, 1.0, 1.0F, false);
    const AudioResult res = yacut::core::sync_wait(audio_pipeline.execute(req));
    ASSERT_TRUE(res.ok());
  }
  EXPECT_EQ(committer.total_frames, std::size_t{28800});
  const std::size_t half = committer.samples.size() / 2;
  EXPECT_TRUE(count_nonzero(std::span<const float>(committer.samples.data(), half)) > 0);
  EXPECT_TRUE(count_nonzero(std::span<const float>(committer.samples.data() + half, half)) > 0);
  audio_pipeline.shutdown();

  // 2. 端到端集成测试：同一 MP4 同时挂视频轨 + 音频轨，各自独立 Reader 并发播放。
  const std::filesystem::path path(media);
  const std::u8string root_u8 = path.parent_path().u8string();
  const std::u8string file_u8 = path.filename().u8string();
  const std::string root(root_u8.begin(), root_u8.end());
  const std::string file(file_u8.begin(), file_u8.end());

  const std::string draft =
      std::string(R"json({"canvas":{"width":320,"height":240},"assets":{"a":")json") +
      file +
      R"json("},"tracks":[{"id":"v1","kind":"video","clips":[{"id":"v1-c1","type":"video","asset":"a","timeline":{"start":0,"end":800},"source":{"in":0,"out":800}}]},)json" +
      R"json({"id":"a1","kind":"audio","clips":[{"id":"a1-c1","type":"audio","asset":"a","timeline":{"start":0,"end":800},"source":{"in":0,"out":800}}]}]})json";

  auto opener = std::make_shared<SimpleOpener>();
  auto surface = std::make_shared<DummySurface>();
  auto audio_output = std::make_shared<MockAudioOutput>(std::chrono::milliseconds(10));

  auto created = YACutEditor::create(EditorConfig{root, opener});
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(draft).ok());
  ASSERT_TRUE(editor.attach_surface(surface, audio_output).ok());

  YACutPlayer& player = editor.player();
  ASSERT_TRUE(player.play().ok());
  EXPECT_TRUE(audio_output->running());

  // 模拟声卡回调拉取 3 个 20ms quantum：回调必须 100% 填满且产出真实非零音频样本。
  std::size_t nonzero_total = 0;
  for (int i = 0; i < 3; ++i) {
    std::vector<float> quantum(std::size_t{960} * 2U, 0.0F);
    EXPECT_EQ(audio_output->pull(quantum), std::size_t{0});
    nonzero_total += count_nonzero(quantum);
  }
  EXPECT_TRUE(nonzero_total > 0);

  // Seek 与暂停/停止协同无卡死、无冲突。
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(300)).ok());
  ASSERT_TRUE(player.pause().ok());
  EXPECT_FALSE(audio_output->running());
  ASSERT_TRUE(player.stop().ok());
  ASSERT_TRUE(editor.detach_surface().ok());
}

TEST(AudioPipeline, VideoTrackImplicitlyProducesAudioWithSpeedReverseUnlessVolumeZero) {
  const char* media = media_path();
  if (media == nullptr) {
    std::fprintf(stderr, "    skipped: YACUT_TEST_MEDIA not set\n");
    return;
  }

  const std::filesystem::path path(media);
  const std::u8string root_u8 = path.parent_path().u8string();
  const std::u8string file_u8 = path.filename().u8string();
  const std::string root(root_u8.begin(), root_u8.end());
  const std::string file(file_u8.begin(), file_u8.end());

  // 1. 仅声明视频轨（不写任何 audio 轨），带 2 倍速与倒放，默认应自动产生伴随音频。
  const std::string video_only_draft =
      std::string(R"json({"canvas":{"width":320,"height":240},"assets":{"a":")json") +
      file +
      R"json("},"tracks":[{"id":"v1","kind":"video","clips":[)json" +
      R"json({"id":"c1","type":"video","asset":"a","speed":2.0,"reversed":true,"timeline":{"start":0,"end":600},"source":{"in":1200}})json" +
      R"json(]}]})json";

  auto opener = std::make_shared<SimpleOpener>();
  auto surface = std::make_shared<DummySurface>();
  auto audio_output = std::make_shared<MockAudioOutput>(std::chrono::milliseconds(10));

  auto created = YACutEditor::create(EditorConfig{root, opener});
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(video_only_draft).ok());
  ASSERT_TRUE(editor.attach_surface(surface, audio_output).ok());

  ASSERT_TRUE(editor.player().play().ok());
  EXPECT_TRUE(audio_output->running());

  std::size_t nonzero_total = 0;
  for (int i = 0; i < 3; ++i) {
    std::vector<float> quantum(std::size_t{960} * 2U, 0.0F);
    EXPECT_EQ(audio_output->pull(quantum), std::size_t{0});
    nonzero_total += count_nonzero(quantum);
  }
  EXPECT_TRUE(nonzero_total > 0);
  ASSERT_TRUE(editor.detach_surface().ok());

  // 2. 视频片段显式 volume=0 时，不产生伴随音频（音频设备不启动）。
  const std::string muted_video_draft =
      std::string(R"json({"canvas":{"width":320,"height":240},"assets":{"a":")json") +
      file +
      R"json("},"tracks":[{"id":"v1","kind":"video","clips":[)json" +
      R"json({"id":"c1","type":"video","asset":"a","timeline":{"start":0,"end":600},"source":{"in":0,"out":600}})json" +
      R"json(]}],"params":{"clips":{"c1":{"volume":0}}}})json";

  auto silent_output = std::make_shared<MockAudioOutput>(std::chrono::milliseconds(10));
  ASSERT_TRUE(editor.load(muted_video_draft).ok());
  ASSERT_TRUE(editor.attach_surface(surface, silent_output).ok());
  ASSERT_TRUE(editor.player().play().ok());
  EXPECT_FALSE(silent_output->running());
  ASSERT_TRUE(editor.detach_surface().ok());
}

TEST(AudioPipeline, Draft09ReverseEditPlaysAudioTrackForwardAndReverse) {
  const std::filesystem::path draft_path =
      std::filesystem::path("tests/data/drafts/09-preview-reverse-edit-720p.json");
  if (!std::filesystem::exists(draft_path)) {
    return;
  }
  std::ifstream in(draft_path, std::ios::binary);
  ASSERT_TRUE(in.good());
  const std::string json((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  const std::u8string root_u8 = draft_path.parent_path().u8string();
  const std::string root(root_u8.begin(), root_u8.end());

  auto opener = std::make_shared<SimpleOpener>();
  auto surface = std::make_shared<DummySurface>();
  auto audio_output = std::make_shared<MockAudioOutput>(std::chrono::milliseconds(10));

  auto created = YACutEditor::create(EditorConfig{root, opener});
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(json).ok());
  EXPECT_TRUE(editor.warnings().empty());
  ASSERT_EQ(editor.track_order().size(), std::size_t{4});
  ASSERT_TRUE(editor.attach_surface(surface, audio_output).ok());

  YACutPlayer& player = editor.player();
  ASSERT_TRUE(player.play().ok());
  EXPECT_TRUE(audio_output->running());

  // 0..60ms 正放段：拉取音频应产出真实非零样本且带淡入，且左右声道波形连续无跨帧爆音跳变。
  std::size_t fwd_nonzero = 0;
  float max_step_delta = 0.0F;
  float prev_l = 0.0F;
  float prev_r = 0.0F;
  bool have_prev = false;
  for (int i = 0; i < 6; ++i) {
    std::vector<float> quantum(std::size_t{960} * 2U, 0.0F);
    EXPECT_EQ(audio_output->pull(quantum), std::size_t{0});
    fwd_nonzero += count_nonzero(quantum);
    for (std::size_t f = 0; f < 960; ++f) {
      const float l = quantum[f * 2];
      const float r = quantum[f * 2 + 1];
      if (have_prev) {
        max_step_delta = std::max(max_step_delta, std::fabs(l - prev_l));
        max_step_delta = std::max(max_step_delta, std::fabs(r - prev_r));
      }
      prev_l = l;
      prev_r = r;
      have_prev = true;
    }
  }
  EXPECT_TRUE(fwd_nonzero > 0);
  EXPECT_TRUE(max_step_delta < 0.15F);

  // Seek 到 5500ms（后半倒放段）：音频应继续产出真实非零样本。
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(5500)).ok());
  EXPECT_TRUE(audio_output->running());
  std::size_t rev_nonzero = 0;
  for (int i = 0; i < 3; ++i) {
    std::vector<float> quantum(std::size_t{960} * 2U, 0.0F);
    EXPECT_EQ(audio_output->pull(quantum), std::size_t{0});
    rev_nonzero += count_nonzero(quantum);
  }
  EXPECT_TRUE(rev_nonzero > 0);

  ASSERT_TRUE(player.stop().ok());
  ASSERT_TRUE(editor.detach_surface().ok());
}

TEST(AudioPipeline, Draft10EmbeddedMp4AudioFollowsVideoSpeedAndReverse) {
  const std::filesystem::path draft_path =
      std::filesystem::path("tests/data/drafts/10-preview-video-embedded-audio-720p.json");
  if (!std::filesystem::exists(draft_path)) {
    return;
  }
  std::ifstream in(draft_path, std::ios::binary);
  ASSERT_TRUE(in.good());
  const std::string json((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  const std::u8string root_u8 = draft_path.parent_path().u8string();
  const std::string root(root_u8.begin(), root_u8.end());

  auto opener = std::make_shared<SimpleOpener>();
  auto surface = std::make_shared<DummySurface>();
  auto audio_output = std::make_shared<MockAudioOutput>(std::chrono::milliseconds(10));

  auto created = YACutEditor::create(EditorConfig{root, opener});
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(json).ok());
  EXPECT_TRUE(editor.warnings().empty());
  ASSERT_EQ(editor.track_order().size(), std::size_t{2});  // 无显式 audio 轨
  ASSERT_TRUE(editor.attach_surface(surface, audio_output).ok());

  YACutPlayer& player = editor.player();
  ASSERT_TRUE(player.play().ok());
  EXPECT_TRUE(audio_output->running());

  auto pull_segment_nonzero = [&]() {
    std::size_t nz = 0;
    for (int i = 0; i < 4; ++i) {
      std::vector<float> quantum(std::size_t{960} * 2U, 0.0F);
      EXPECT_EQ(audio_output->pull(quantum), std::size_t{0});
      nz += count_nonzero(quantum);
    }
    return nz;
  };

  // 段 1（0ms）：1.0x 正放
  EXPECT_TRUE(pull_segment_nonzero() > 0);
  // 段 2（4500ms）：1.5x 变速正放
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(4500)).ok());
  EXPECT_TRUE(pull_segment_nonzero() > 0);
  // 段 3（7500ms）：1.0x 倒放
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(7500)).ok());
  EXPECT_TRUE(pull_segment_nonzero() > 0);

  ASSERT_TRUE(player.stop().ok());
  ASSERT_TRUE(editor.detach_surface().ok());
}

TEST(AudioPipeline, Draft11ClipCMonoAudioSpeedAndReverse) {
  const std::filesystem::path draft_path =
      std::filesystem::path("tests/data/drafts/11-preview-clip-c-av.json");
  if (!std::filesystem::exists(draft_path)) {
    return;
  }
  std::ifstream in(draft_path, std::ios::binary);
  ASSERT_TRUE(in.good());
  const std::string json((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  const std::u8string root_u8 = draft_path.parent_path().u8string();
  const std::string root(root_u8.begin(), root_u8.end());

  auto opener = std::make_shared<SimpleOpener>();
  auto surface = std::make_shared<DummySurface>();
  auto audio_output = std::make_shared<MockAudioOutput>(std::chrono::milliseconds(10));

  auto created = YACutEditor::create(EditorConfig{root, opener});
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(json).ok());
  EXPECT_TRUE(editor.warnings().empty());
  ASSERT_TRUE(editor.attach_surface(surface, audio_output).ok());

  YACutPlayer& player = editor.player();
  ASSERT_TRUE(player.play().ok());
  EXPECT_TRUE(audio_output->running());

  auto verify_segment = [&](std::chrono::milliseconds seek_ms) {
    if (seek_ms.count() > 0) {
      ASSERT_TRUE(player.seek(seek_ms).ok());
    }
    std::size_t nz = 0;
    float max_delta = 0.0F;
    float prev_l = 0.0F;
    float prev_r = 0.0F;
    bool have_prev = false;
    for (int i = 0; i < 4; ++i) {
      std::vector<float> quantum(std::size_t{960} * 2U, 0.0F);
      EXPECT_EQ(audio_output->pull(quantum), std::size_t{0});
      nz += count_nonzero(quantum);
      for (std::size_t f = 0; f < 960; ++f) {
        const float l = quantum[f * 2];
        const float r = quantum[f * 2 + 1];
        if (have_prev) {
          max_delta = std::max(max_delta, std::fabs(l - prev_l));
          max_delta = std::max(max_delta, std::fabs(r - prev_r));
        }
        prev_l = l;
        prev_r = r;
        have_prev = true;
      }
    }
    EXPECT_TRUE(nz > 0);
    EXPECT_TRUE(max_delta < 0.25F);
  };

  verify_segment(std::chrono::milliseconds(0));     // 1.0x 正放
  verify_segment(std::chrono::milliseconds(3500));  // 1.5x 加速正放
  verify_segment(std::chrono::milliseconds(5500));  // 0.75x 慢速倒放
  verify_segment(std::chrono::milliseconds(8500));  // 1.5x 加速倒放

  ASSERT_TRUE(player.stop().ok());
  ASSERT_TRUE(editor.detach_surface().ok());
}

TEST(PlaybackClock, SwitchesFromStartupGraceToAudioMasterWithBluetoothLatency) {
  auto fake_now = std::chrono::steady_clock::time_point{std::chrono::seconds(100)};
  PlaybackClockConfig cfg;
  cfg.sample_rate = 48000;
  cfg.audio_startup_grace = std::chrono::milliseconds(80);
  cfg.audio_stall_threshold = std::chrono::milliseconds(150);

  PlaybackClock clock(cfg, [&]() { return fake_now; });
  clock.reset(std::chrono::seconds(1), 1.0, /*epoch=*/3, /*running=*/true, fake_now,
              /*audio_expected=*/true, 48000);

  // 启动宽限期内尚未收到首拍硬件回调：保持在锚点 1.0s 不提前跳跑。
  EXPECT_EQ(clock.mode(), PlaybackClockMode::audio_starting);
  fake_now += std::chrono::milliseconds(20);
  EXPECT_EQ(clock.snapshot().playhead.count(),
            std::chrono::nanoseconds(std::chrono::seconds(1)).count());

  // 模拟 200ms 高延迟蓝牙耳机：收到首拍 480 帧（10ms）即切换 Audio Master，播头不倒退。
  clock.on_audio_consumed(480, std::chrono::milliseconds(200));
  EXPECT_EQ(clock.mode(), PlaybackClockMode::audio_master);
  EXPECT_EQ(clock.snapshot().playhead.count(),
            std::chrono::nanoseconds(std::chrono::seconds(1)).count());

  // 继续消费 24 拍（累计 25 拍 = 250ms @ 48kHz）：扣除 200ms 蓝牙延迟，播头精确在 1.050s。
  for (int i = 0; i < 24; ++i) {
    fake_now += std::chrono::milliseconds(10);
    clock.on_audio_consumed(480, std::chrono::milliseconds(200));
  }
  const MediaClockSnapshot snap = clock.snapshot();
  EXPECT_EQ(snap.epoch, std::uint64_t{3});
  EXPECT_TRUE(snap.running);
  EXPECT_EQ(snap.playhead.count(),
            std::chrono::nanoseconds(std::chrono::milliseconds(1050)).count());
}

TEST(PlaybackClock, FallsBackToWallWhenNoAudioCallbacksArrive) {
  auto fake_now = std::chrono::steady_clock::time_point{std::chrono::seconds(10)};
  PlaybackClockConfig cfg;
  cfg.audio_startup_grace = std::chrono::milliseconds(80);
  PlaybackClock clock(cfg, [&]() { return fake_now; });

  clock.reset(std::chrono::milliseconds(500), 1.0, 1, true, fake_now, /*audio_expected=*/true,
              48000);
  fake_now += std::chrono::milliseconds(40);
  EXPECT_EQ(clock.mode(), PlaybackClockMode::audio_starting);
  EXPECT_EQ(clock.snapshot().playhead.count(),
            std::chrono::nanoseconds(std::chrono::milliseconds(500)).count());

  // 超过启动宽限期仍无硬件回调（如单测 MockAudioOutput）：自动平滑降级到墙钟，不冻屏。
  fake_now += std::chrono::milliseconds(40);
  EXPECT_EQ(clock.mode(), PlaybackClockMode::audio_fallback);
  EXPECT_EQ(clock.snapshot().playhead.count(),
            std::chrono::nanoseconds(std::chrono::milliseconds(500)).count());

  fake_now += std::chrono::milliseconds(100);
  EXPECT_EQ(clock.snapshot().playhead.count(),
            std::chrono::nanoseconds(std::chrono::milliseconds(600)).count());
}

TEST(PlaybackClock, MidPlaybackStallFallsBackSmoothlyAndSeekReentersAudioMaster) {
  auto fake_now = std::chrono::steady_clock::time_point{std::chrono::seconds(50)};
  PlaybackClockConfig cfg;
  cfg.audio_startup_grace = std::chrono::milliseconds(80);
  cfg.audio_stall_threshold = std::chrono::milliseconds(150);
  PlaybackClock clock(cfg, [&]() { return fake_now; });

  clock.reset(std::chrono::nanoseconds::zero(), 1.0, 1, true, fake_now, /*audio_expected=*/true,
              48000);

  // 正常消费 500ms（延迟 20ms）→ 播头 480ms。
  for (int i = 0; i < 50; ++i) {
    fake_now += std::chrono::milliseconds(10);
    clock.on_audio_consumed(480, std::chrono::milliseconds(20));
  }
  EXPECT_EQ(clock.mode(), PlaybackClockMode::audio_master);
  const std::int64_t before_stall = clock.snapshot().playhead.count();
  EXPECT_EQ(before_stall, std::chrono::nanoseconds(std::chrono::milliseconds(480)).count());

  // 硬件断流 200ms（超过 150ms 停滞阈值）：无缝降级回墙钟，单调不倒退。
  fake_now += std::chrono::milliseconds(200);
  EXPECT_EQ(clock.mode(), PlaybackClockMode::audio_fallback);
  const std::int64_t at_fallback = clock.snapshot().playhead.count();
  EXPECT_TRUE(at_fallback >= before_stall);

  fake_now += std::chrono::milliseconds(100);
  EXPECT_EQ(clock.snapshot().playhead.count(),
            at_fallback + std::chrono::nanoseconds(std::chrono::milliseconds(100)).count());

  // Seek 重锚到 3.0s（代次 2）：清除降级锁存，新回调到来后重新进入 Audio Master。
  clock.reset(std::chrono::seconds(3), 1.0, 2, true, fake_now, /*audio_expected=*/true, 48000);
  EXPECT_EQ(clock.mode(), PlaybackClockMode::audio_starting);
  fake_now += std::chrono::milliseconds(10);
  clock.on_audio_consumed(480, std::chrono::milliseconds(0));
  EXPECT_EQ(clock.mode(), PlaybackClockMode::audio_master);
  EXPECT_EQ(clock.snapshot().playhead.count(),
            std::chrono::nanoseconds(std::chrono::milliseconds(3010)).count());
}

TEST(AudioPipeline, PlayerAudioMasterDrainsBluetoothLatencyAtEosAndKeepsClockWhileMuted) {
  std::filesystem::path clip_c;
  for (const auto& candidate :
       {std::filesystem::path("tests/data/media/clip-c.mp4"),
        std::filesystem::path("../tests/data/media/clip-c.mp4"),
        std::filesystem::path("../../tests/data/media/clip-c.mp4")}) {
    if (std::filesystem::exists(candidate)) {
      clip_c = std::filesystem::absolute(candidate);
      break;
    }
  }
  ASSERT_FALSE(clip_c.empty());

  const std::u8string root_u8 = clip_c.parent_path().u8string();
  const std::u8string file_u8 = clip_c.filename().u8string();
  const std::string root(root_u8.begin(), root_u8.end());
  const std::string file(file_u8.begin(), file_u8.end());

  // 400ms 短片段 + 200ms 高延迟模拟蓝牙耳机：验证
  // 1. 静音期间声卡仍按 48kHz 消费静音帧并维持 Audio Master；
  // 2. 音频预渲染到达 400ms 后（audio_eos_），播头仍扣除 200ms 延迟停在 ~200ms 不提前截断；
  // 3. 继续拉走最后 200ms 硬件排空静音后，播头精确抵达 400ms 并正常停在片尾。
  const std::string draft = std::string(R"json({
    "version": 1,
    "canvas": {"width": 320, "height": 180},
    "assets": {"c": ")json") +
                            file + R"json("},
    "tracks": [
      {"id": "v1", "kind": "video", "clips": [
        {"id": "c1", "type": "video", "asset": "c", "layer": 0,
         "timeline": {"start": 0, "end": 400},
         "source": {"in": 0, "out": 400}}
      ]}
    ]
  })json";

  auto opener = std::make_shared<SimpleOpener>();
  auto surface = std::make_shared<DummySurface>();
  auto audio_output = std::make_shared<MockAudioOutput>(std::chrono::milliseconds(200));

  auto created = YACutEditor::create(EditorConfig{root, opener});
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(draft).ok());
  ASSERT_TRUE(editor.attach_surface(surface, audio_output).ok());

  YACutPlayer& player = editor.player();
  ASSERT_TRUE(player.play().ok());
  EXPECT_TRUE(audio_output->running());

  std::vector<float> quantum(std::size_t{960} * 2U, 0.0F);
  // 前 200ms（10 块 × 20ms）有声拉流，随后开启静音继续拉 200ms（覆盖完 400ms 素材）。
  std::size_t unmuted_nonzero = 0;
  for (int i = 0; i < 10; ++i) {
    EXPECT_EQ(audio_output->pull(quantum), std::size_t{0});
    unmuted_nonzero += count_nonzero(quantum);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_TRUE(unmuted_nonzero > 0);

  ASSERT_TRUE(player.set_mute(true).ok());
  for (int i = 0; i < 10; ++i) {
    audio_output->pull(quantum);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  // 此时 400ms 音频样本已全部送进蓝牙硬件缓冲，但蓝牙仍有 200ms 输出延迟：
  // 主时钟播头应在 ~200ms 附近（绝不得提前撞到 400ms 截断），播放器仍保持 playing。
  const auto mid_snap = player.snapshot();
  EXPECT_TRUE(mid_snap.state == yacut::core::TransportState::playing);
  EXPECT_TRUE(mid_snap.playhead < std::chrono::milliseconds(350));

  // 继续拉走最后 200ms 硬件排空缓冲：audio_eos_ 推进时钟穿过 400ms，自然结束并暂停在 400ms。
  // 留足轮次以兼容 TSan 等插桩减速环境，状态到达 paused 即立刻跳出，不影响常规耗时。
  for (int i = 0; i < 60; ++i) {
    if (player.snapshot().state == yacut::core::TransportState::paused) {
      break;
    }
    audio_output->pull(quantum);
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
  }
  const auto end_snap = player.snapshot();
  EXPECT_TRUE(end_snap.state == yacut::core::TransportState::paused);
  EXPECT_EQ(end_snap.playhead.count(),
            std::chrono::nanoseconds(std::chrono::milliseconds(400)).count());

  ASSERT_TRUE(editor.detach_surface().ok());
}

namespace {

// 写标准 68 字节 WAVEFORMATEXTENSIBLE 5.1 浮点 WAV 文件，供多声道下混与端到端探测验证。
bool write_51_float_wav(const std::filesystem::path& path, std::uint32_t sample_rate,
                        std::size_t frames, const std::array<float, 6>& channel_amplitudes,
                        const std::array<float, 6>& channel_freqs) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    return false;
  }
  constexpr std::uint16_t kChannels = 6U;
  constexpr std::uint16_t kBits = 32U;
  const std::uint32_t data_bytes = static_cast<std::uint32_t>(frames * kChannels * sizeof(float));
  const std::uint32_t riff_size = 60U + data_bytes;
  const std::uint32_t fmt_size = 40U;
  const std::uint16_t fmt_tag = 0xFFFEU;
  const std::uint16_t block_align = kChannels * (kBits / 8U);
  const std::uint32_t byte_rate = sample_rate * block_align;
  const std::uint16_t cb_size = 22U;
  const std::uint16_t valid_bits = kBits;
  const std::uint32_t channel_mask =
      static_cast<std::uint32_t>(yacut::core::ChannelLayout::surround_5_1().mask);
  const std::uint8_t subformat[16] = {0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                                      0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};

  std::uint8_t hdr[68]{};
  std::memcpy(hdr + 0, "RIFF", 4);
  std::memcpy(hdr + 4, &riff_size, 4);
  std::memcpy(hdr + 8, "WAVE", 4);
  std::memcpy(hdr + 12, "fmt ", 4);
  std::memcpy(hdr + 16, &fmt_size, 4);
  std::memcpy(hdr + 20, &fmt_tag, 2);
  std::memcpy(hdr + 22, &kChannels, 2);
  std::memcpy(hdr + 24, &sample_rate, 4);
  std::memcpy(hdr + 28, &byte_rate, 4);
  std::memcpy(hdr + 32, &block_align, 2);
  std::memcpy(hdr + 34, &kBits, 2);
  std::memcpy(hdr + 36, &cb_size, 2);
  std::memcpy(hdr + 38, &valid_bits, 2);
  std::memcpy(hdr + 40, &channel_mask, 4);
  std::memcpy(hdr + 44, subformat, 16);
  std::memcpy(hdr + 60, "data", 4);
  std::memcpy(hdr + 64, &data_bytes, 4);
  out.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));

  constexpr double kTwoPi = 6.28318530717958647692;
  std::vector<float> interleaved(frames * kChannels, 0.0F);
  for (std::size_t f = 0; f < frames; ++f) {
    const double t = static_cast<double>(f) / static_cast<double>(sample_rate);
    for (std::size_t ch = 0; ch < kChannels; ++ch) {
      interleaved[f * kChannels + ch] =
          channel_amplitudes[ch] * static_cast<float>(std::sin(kTwoPi * channel_freqs[ch] * t));
    }
  }
  out.write(reinterpret_cast<const char*>(interleaved.data()),
            static_cast<std::streamsize>(data_bytes));
  out.flush();
  return out.good();
}

// 始终拒绝 configure() 的桩解码器：验证 AudioPipeline 遇到不支持格式时必然回落 FFmpeg 软解。
class RejectingAudioDecoder final : public yacut::hal::IAudioDecoder {
 public:
  explicit RejectingAudioDecoder(std::atomic<int>& attempts) : attempts_(attempts) {}
  yacut::hal::AudioDecoderCapabilities query_capabilities() const noexcept override {
    return yacut::hal::AudioDecoderCapabilities{"rejecting_stub_decoder", true};
  }
  Status configure(const yacut::hal::AudioDecoderConfig&) override {
    attempts_.fetch_add(1, std::memory_order_relaxed);
    return ErrorCode::unsupported_format;
  }
  Status submit_packet(const yacut::hal::EncodedPacket&) override {
    return ErrorCode::not_ready;
  }
  Task<Expected<yacut::hal::AudioDecodedBlock>> retrieve(const yacut::core::TokenContext&) override {
    co_return ErrorCode::not_ready;
  }
  Status flush() override { return {}; }

 private:
  std::atomic<int>& attempts_;
};

std::filesystem::path stage3_audio_temp_dir(const char* name) {
  const std::filesystem::path dir =
      std::filesystem::temp_directory_path() /
      (std::string("yacut_audio_stage3_") + name + "_" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  return dir;
}

}  // namespace

TEST(AudioCore, AudioMixerSoftLimiterLinearBelowKneeAndSmoothSaturationAbove) {
  InlineExecutor executor;
  AudioMixer mixer("soft_limit_mix", executor);

  auto eval_sample = [&](float in_val) -> float {
    AudioRequest req;
    req.context.epoch = 1;
    req.range = SampleRange{0, 1};
    req.output_format = AudioFormat{48000, 1, yacut::core::ChannelLayout::mono()};
    req.master_gain = 1.0F;
    auto pull = [in_val](TrackId, AudioRequest sub) -> Task<AudioResult> {
      AudioBlock b = AudioBlock::silence(sub.output_format, sub.range.frames);
      b.channel_data(0)[0] = in_val;
      co_return AudioResult::success(std::move(b), sub.range);
    };
    const AudioResult res = wait_on(executor, mixer.mix(req, {1}, pull));
    EXPECT_EQ(res.status, ExecStatus::ok);
    return res.samples.channel_data(0)[0];
  };

  // |x| <= 0.95 严格线性直通。
  for (float v : {0.0F, 0.25F, -0.5F, 0.90F, 0.95F, -0.95F}) {
    EXPECT_NEAR(eval_sample(v), v, 1e-6F);
  }

  // |x| > 0.95 平滑单调饱和在 (0.95, 1.0]，零硬削波台阶且正负对称。
  const float y_097 = eval_sample(0.97F);
  const float y_100 = eval_sample(1.00F);
  const float y_120 = eval_sample(1.20F);
  const float y_200 = eval_sample(2.00F);
  const float y_500 = eval_sample(5.00F);

  EXPECT_TRUE(y_097 > 0.95F && y_097 < 1.0F);
  EXPECT_NEAR(y_100, 0.95F + 0.05F * std::tanh(1.0F), 1e-5F);
  EXPECT_TRUE(y_097 < y_100);
  EXPECT_TRUE(y_100 < y_120);
  EXPECT_TRUE(y_120 < y_200);
  EXPECT_TRUE(y_200 <= 1.0F);
  EXPECT_TRUE(y_500 <= 1.0F && y_500 > 0.999F);

  EXPECT_NEAR(eval_sample(-0.97F), -y_097, 1e-6F);
  EXPECT_NEAR(eval_sample(-1.00F), -y_100, 1e-6F);
  EXPECT_NEAR(eval_sample(-2.00F), -y_200, 1e-6F);
}

TEST(AudioPipeline, Decodes51SurroundWithBs775StereoDownmixWithoutClipping) {
  const std::filesystem::path dir = stage3_audio_temp_dir("surround51");
  struct Cleanup {
    std::filesystem::path p;
    ~Cleanup() {
      std::error_code ec;
      std::filesystem::remove_all(p, ec);
    }
  } cleanup{dir};

  // 1) 全 5.1 声道高电平（每声道 0.65，未归一化下混将远超 1.0）：验证 BS.775 归一化防削波下混。
  const std::filesystem::path wav_51 = dir / "tone_51.wav";
  ASSERT_TRUE(write_51_float_wav(wav_51, 48000, 24000,
                                 {0.65F, 0.65F, 0.65F, 0.80F, 0.65F, 0.65F},
                                 {220.0F, 330.0F, 440.0F, 60.0F, 550.0F, 660.0F}));
  const auto probed = yacut::editor::probe_media(wav_51.string());
  ASSERT_TRUE(probed.has_value());
  ASSERT_TRUE(probed.value().audio.has_value());
  EXPECT_EQ(probed.value().audio.value().channel_count, 6U);
  EXPECT_EQ(probed.value().audio.value().channel_layout, yacut::core::ChannelLayout::surround_5_1());

  EditorRuntime runtime(30);
  EditorContent content;
  content.assets.emplace(1, yacut::editor::AssetEntry{wav_51.string()});
  content.track_kinds.emplace(1, TrackKind::audio);
  content.duration = std::chrono::milliseconds(500);
  yacut::core::Clip clip;
  clip.id = 1;
  clip.track = 1;
  clip.asset_id = 1;
  clip.timeline_start = std::chrono::milliseconds(0);
  clip.source_in = std::chrono::milliseconds(0);
  clip.source_out = std::chrono::milliseconds(500);
  ASSERT_TRUE(content.timeline.add_clip(clip).ok());

  RecordingAudioCommitter committer;
  yacut::editor::AudioPipelineConfig pipe_cfg;
  pipe_cfg.output_format = AudioFormat{48000, 2, yacut::core::ChannelLayout::stereo()};
  AudioPipeline pipeline(runtime, committer, pipe_cfg);
  ASSERT_TRUE(pipeline.compile(content).ok());

  for (std::int64_t start = 0; start < 24000; start += 960) {
    AudioRequest req =
        pipeline.make_request(SampleRange{start, 960}, 0, {}, 1.0, 1.0F, false);
    const AudioResult res = yacut::core::sync_wait(pipeline.execute(req));
    ASSERT_TRUE(res.ok());
  }
  pipeline.shutdown();

  EXPECT_EQ(committer.total_frames, std::size_t{24000});
  float peak_l = 0.0F;
  float peak_r = 0.0F;
  for (std::size_t i = 0; i < committer.total_frames; ++i) {
    peak_l = std::max(peak_l, std::fabs(committer.samples[i * 2]));
    peak_r = std::max(peak_r, std::fabs(committer.samples[i * 2 + 1]));
  }
  EXPECT_TRUE(peak_l > 0.2F && peak_l <= 1.0F);
  EXPECT_TRUE(peak_r > 0.2F && peak_r <= 1.0F);

  // 2) 纯 LFE 5.1 信号：BS.775 设 lfe_mix_level = 0.0，立体声下混后应近乎静音。
  const std::filesystem::path wav_lfe = dir / "lfe_only_51.wav";
  ASSERT_TRUE(write_51_float_wav(wav_lfe, 48000, 9600,
                                 {0.0F, 0.0F, 0.0F, 0.85F, 0.0F, 0.0F},
                                 {220.0F, 330.0F, 440.0F, 60.0F, 550.0F, 660.0F}));
  EditorContent lfe_content;
  lfe_content.assets.emplace(1, yacut::editor::AssetEntry{wav_lfe.string()});
  lfe_content.track_kinds.emplace(1, TrackKind::audio);
  lfe_content.duration = std::chrono::milliseconds(200);
  clip.source_out = std::chrono::milliseconds(200);
  ASSERT_TRUE(lfe_content.timeline.add_clip(clip).ok());

  RecordingAudioCommitter lfe_committer;
  AudioPipeline lfe_pipeline(runtime, lfe_committer, pipe_cfg);
  ASSERT_TRUE(lfe_pipeline.compile(lfe_content).ok());
  for (std::int64_t start = 0; start < 9600; start += 960) {
    AudioRequest req =
        lfe_pipeline.make_request(SampleRange{start, 960}, 0, {}, 1.0, 1.0F, false);
    ASSERT_TRUE(yacut::core::sync_wait(lfe_pipeline.execute(req)).ok());
  }
  lfe_pipeline.shutdown();

  float lfe_peak = 0.0F;
  for (float s : lfe_committer.samples) {
    lfe_peak = std::max(lfe_peak, std::fabs(s));
  }
  EXPECT_TRUE(lfe_peak < 1e-4F);
}

TEST(AudioPipeline, ReimportsAndPlaysExportedWavFlacAndOpusAndFallsBackGracefully) {
  const std::filesystem::path bgm =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / "media-720p" / "bgm-11s.m4a";
  ASSERT_TRUE(std::filesystem::exists(bgm));

  const std::filesystem::path dir = stage3_audio_temp_dir("reimport");
  struct Cleanup {
    std::filesystem::path p;
    ~Cleanup() {
      std::error_code ec;
      std::filesystem::remove_all(p, ec);
    }
  } cleanup{dir};

  auto opener = std::make_shared<SimpleOpener>();
  EditorConfig ed_cfg;
  ed_cfg.resource_root = bgm.parent_path().string();
  ed_cfg.asset_opener = opener;
  auto created = YACutEditor::create(ed_cfg);
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();

  const std::string draft =
      R"json({"version":2,"canvas":{"width":320,"height":180},"assets":{"a1":"bgm-11s.m4a"},"tracks":[{"id":"au1","kind":"audio","clips":[{"id":"c1","type":"audio","asset":"a1","timeline":{"start":0,"end":600},"source":{"in":0,"out":600}}]}]})json";
  ASSERT_TRUE(editor.load(draft).ok());

  struct Case {
    const char* filename;
    const char* container;
    yacut::editor::AudioExportCodec codec;
    const char* expected_codec_substr;
  };
  const Case cases[] = {
      {"out_s16.wav", "wav", yacut::editor::AudioExportCodec::pcm_s16le, "pcm_s16le"},
      {"out_f32.wav", "wav", yacut::editor::AudioExportCodec::pcm_f32le, "pcm_f32le"},
      {"out.flac", "flac", yacut::editor::AudioExportCodec::flac, "flac"},
      {"out.ogg", "ogg", yacut::editor::AudioExportCodec::opus, "opus"},
  };

  for (const Case& c : cases) {
    const std::filesystem::path out_file = dir / c.filename;
    yacut::editor::ExportConfig cfg{};
    cfg.output_path = out_file.string();
    cfg.container.format = c.container;
    cfg.video.enabled = false;
    cfg.audio.enabled = true;
    cfg.audio.codec = c.codec;
    cfg.audio.sample_rate = 48000;
    cfg.audio.channel_count = 2;
    cfg.export_in = std::chrono::milliseconds(0);
    cfg.export_out = std::chrono::milliseconds(600);

    ASSERT_TRUE(editor.attach_exporter(cfg).ok());
    ASSERT_TRUE(editor.exporter().start().ok());
    ASSERT_TRUE(editor.exporter().wait().ok());
    ASSERT_TRUE(editor.detach_target().ok());

    const auto probed = yacut::editor::probe_media(out_file.string());
    ASSERT_TRUE(probed.has_value());
    ASSERT_TRUE(probed.value().audio.has_value());
    EXPECT_TRUE(probed.value().audio.value().codec_name.find(c.expected_codec_substr) !=
                std::string::npos);
    EXPECT_EQ(probed.value().audio.value().sample_rate, 48000U);
    EXPECT_EQ(probed.value().audio.value().channel_count, 2U);

    // 将导出的文件重新导入 AudioPipeline 完整播放到 EOF（覆盖 signal_end_of_stream 排空）。
    EditorRuntime runtime(30);
    std::atomic<int> stub_attempts{0};
    ASSERT_TRUE(runtime.backends
                    .register_backend(
                        yacut::core::BackendKind::audio_decoder, "00_rejecting_stub",
                        [&stub_attempts]() -> Expected<std::unique_ptr<yacut::core::Backend>> {
                          return std::unique_ptr<yacut::core::Backend>(
                              std::make_unique<yacut::hal::AudioDecoderBackend>(
                                  "00_rejecting_stub",
                                  std::make_unique<RejectingAudioDecoder>(stub_attempts)));
                        })
                    .ok());

    EditorContent reimport;
    reimport.assets.emplace(1, yacut::editor::AssetEntry{out_file.string()});
    reimport.track_kinds.emplace(1, TrackKind::audio);
    reimport.duration = std::chrono::milliseconds(600);
    yacut::core::Clip clip;
    clip.id = 1;
    clip.track = 1;
    clip.asset_id = 1;
    clip.timeline_start = std::chrono::milliseconds(0);
    clip.source_in = std::chrono::milliseconds(0);
    clip.source_out = std::chrono::milliseconds(600);
    ASSERT_TRUE(reimport.timeline.add_clip(clip).ok());

    RecordingAudioCommitter committer;
    AudioPipeline pipeline(runtime, committer);
    ASSERT_TRUE(pipeline.compile(reimport).ok());
    for (std::int64_t start = 0; start < 28800; start += 960) {
      AudioRequest req =
          pipeline.make_request(SampleRange{start, 960}, 0, {}, 1.0, 1.0F, false);
      ASSERT_TRUE(yacut::core::sync_wait(pipeline.execute(req)).ok());
    }
    EXPECT_TRUE(stub_attempts.load() >= 1);
    const std::vector<std::string> backends = pipeline.active_decoder_backends();
    ASSERT_EQ(backends.size(), std::size_t{1});
    EXPECT_EQ(backends[0], std::string("ffmpeg_soft_audio_decoder"));
    pipeline.shutdown();

    EXPECT_EQ(committer.total_frames, std::size_t{28800});
    EXPECT_TRUE(count_nonzero(committer.samples) > 1000U);
    for (float s : committer.samples) {
      EXPECT_TRUE(s >= -1.0F && s <= 1.0F);
    }
  }

  ASSERT_TRUE(editor.release_resources().ok());
}

#if defined(_WIN32)
TEST(AudioPipeline, WindowsMfBackendDecodesAacAndFallsBackForUnsupportedCodecs) {
  const std::filesystem::path bgm =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / "media-720p" / "bgm-11s.m4a";
  ASSERT_TRUE(std::filesystem::exists(bgm));

  const std::filesystem::path dir = stage3_audio_temp_dir("win_mf");
  struct Cleanup {
    std::filesystem::path p;
    ~Cleanup() {
      std::error_code ec;
      std::filesystem::remove_all(p, ec);
    }
  } cleanup{dir};

  EditorRuntime runtime(30);
  ASSERT_TRUE(yacut::platform::windows::register_windows_backends(runtime.backends).ok());

  // 1) AAC (.m4a)：选中 Windows MF 原生音频解码器并产出有效 PCM。
  {
    EditorContent content;
    content.assets.emplace(1, yacut::editor::AssetEntry{bgm.string()});
    content.track_kinds.emplace(1, TrackKind::audio);
    content.duration = std::chrono::milliseconds(500);
    yacut::core::Clip clip;
    clip.id = 1;
    clip.track = 1;
    clip.asset_id = 1;
    clip.timeline_start = std::chrono::milliseconds(0);
    clip.source_in = std::chrono::milliseconds(0);
    clip.source_out = std::chrono::milliseconds(500);
    ASSERT_TRUE(content.timeline.add_clip(clip).ok());

    RecordingAudioCommitter committer;
    AudioPipeline pipeline(runtime, committer);
    ASSERT_TRUE(pipeline.compile(content).ok());
    for (std::int64_t start = 0; start < 24000; start += 960) {
      AudioRequest req =
          pipeline.make_request(SampleRange{start, 960}, 0, {}, 1.0, 1.0F, false);
      ASSERT_TRUE(yacut::core::sync_wait(pipeline.execute(req)).ok());
    }
    const std::vector<std::string> backends = pipeline.active_decoder_backends();
    ASSERT_EQ(backends.size(), std::size_t{1});
    EXPECT_EQ(backends[0], std::string(yacut::platform::windows::kWindowsMfAudioDecoderName));
    EXPECT_TRUE(count_nonzero(committer.samples) > 1000U);
    pipeline.shutdown();
  }

  // 2) Opus (.ogg) 在同一注册 Windows 后端的运行时下解码：系统无 Opus MFT 时无缝回落 FFmpeg 软解，
  //    有 Opus MFT 时直通原生解码，两种环境下均必须稳定产出非零音频。
  const std::filesystem::path opus_file = dir / "mf_fallback_test.ogg";
  {
    auto opener = std::make_shared<SimpleOpener>();
    auto created = YACutEditor::create(EditorConfig{bgm.parent_path().string(), opener});
    ASSERT_TRUE(created.has_value());
    YACutEditor& editor = *created.value();
    const std::string draft =
        R"json({"version":2,"canvas":{"width":320,"height":180},"assets":{"a1":"bgm-11s.m4a"},"tracks":[{"id":"au1","kind":"audio","clips":[{"id":"c1","type":"audio","asset":"a1","timeline":{"start":0,"end":500},"source":{"in":0,"out":500}}]}]})json";
    ASSERT_TRUE(editor.load(draft).ok());
    yacut::editor::ExportConfig cfg{};
    cfg.output_path = opus_file.string();
    cfg.container.format = "ogg";
    cfg.video.enabled = false;
    cfg.audio.enabled = true;
    cfg.audio.codec = yacut::editor::AudioExportCodec::opus;
    cfg.audio.sample_rate = 48000;
    cfg.audio.channel_count = 2;
    cfg.export_out = std::chrono::milliseconds(500);
    ASSERT_TRUE(editor.attach_exporter(cfg).ok());
    ASSERT_TRUE(editor.exporter().start().ok());
    ASSERT_TRUE(editor.exporter().wait().ok());
    ASSERT_TRUE(editor.release_resources().ok());
  }

  {
    EditorContent content;
    content.assets.emplace(1, yacut::editor::AssetEntry{opus_file.string()});
    content.track_kinds.emplace(1, TrackKind::audio);
    content.duration = std::chrono::milliseconds(500);
    yacut::core::Clip clip;
    clip.id = 1;
    clip.track = 1;
    clip.asset_id = 1;
    clip.timeline_start = std::chrono::milliseconds(0);
    clip.source_in = std::chrono::milliseconds(0);
    clip.source_out = std::chrono::milliseconds(500);
    ASSERT_TRUE(content.timeline.add_clip(clip).ok());

    RecordingAudioCommitter committer;
    AudioPipeline pipeline(runtime, committer);
    ASSERT_TRUE(pipeline.compile(content).ok());
    for (std::int64_t start = 0; start < 24000; start += 960) {
      AudioRequest req =
          pipeline.make_request(SampleRange{start, 960}, 0, {}, 1.0, 1.0F, false);
      ASSERT_TRUE(yacut::core::sync_wait(pipeline.execute(req)).ok());
    }
    const std::vector<std::string> backends = pipeline.active_decoder_backends();
    ASSERT_EQ(backends.size(), std::size_t{1});
    EXPECT_TRUE(backends[0] == std::string(yacut::platform::windows::kWindowsMfAudioDecoderName) ||
                backends[0] == std::string("ffmpeg_soft_audio_decoder"));
    EXPECT_TRUE(count_nonzero(committer.samples) > 1000U);
    pipeline.shutdown();
  }
}
#endif

TEST(AudioPipeline, CorruptAudioClipDegradesToSilenceInPlaybackAndExport) {
  EditorRuntime runtime;

  EditorContent content;
  content.assets.emplace(1, yacut::editor::AssetEntry{"/nonexistent/corrupt_audio_clip.mp4"});
  content.track_kinds.emplace(1, TrackKind::audio);
  content.duration = std::chrono::milliseconds(500);

  yacut::core::Clip clip;
  clip.id = 1;
  clip.track = 1;
  clip.asset_id = 1;
  clip.timeline_start = std::chrono::milliseconds(0);
  clip.source_in = std::chrono::milliseconds(0);
  clip.source_out = std::chrono::milliseconds(500);
  ASSERT_TRUE(content.timeline.add_clip(clip).ok());

  // 1) 实时预览模式：坏音频素材降级输出静音，不中断播放。
  {
    AudioPipeline playback_pipeline(runtime);
    ASSERT_TRUE(playback_pipeline.compile(content).ok());
    AudioRequest req =
        playback_pipeline.make_request(SampleRange{0, 960}, 0, {}, 1.0, 1.0F, false);
    const AudioResult res = yacut::core::sync_wait(playback_pipeline.execute(req));
    EXPECT_TRUE(res.ok());
    playback_pipeline.shutdown();
  }

  // 2) 离线导出模式：坏音频素材同样降级为静音，不中止整体导出。
  {
    RecordingAudioCommitter committer;
    AudioPipeline export_pipeline(runtime, committer);
    ASSERT_TRUE(export_pipeline.compile(content).ok());
    AudioRequest req =
        export_pipeline.make_request(SampleRange{0, 960}, 0, {}, 1.0, 1.0F, false);
    const AudioResult res = yacut::core::sync_wait(export_pipeline.execute(req));
    EXPECT_TRUE(res.ok());
    EXPECT_EQ(count_nonzero(committer.samples), std::size_t{0});
    export_pipeline.shutdown();
  }
}

TEST(AudioPipeline, TimeStretchPreservesPitchAndMatchesRealtimeExport) {
  // 生成临时 48kHz 立体声 440Hz 纯正弦 WAV 文件（2.0s），端到端验证 AudioPipeline 变速不变调与变调路径。
  constexpr std::uint32_t kSampleRate = 48000;
  constexpr std::uint16_t kChannels = 2;
  constexpr std::uint32_t kTotalFrames = kSampleRate * 2;
  constexpr double kFreqHz = 440.0;
  constexpr double kTwoPi = 6.28318530717958647692;

  const std::filesystem::path wav_path =
      std::filesystem::temp_directory_path() / "yacut_time_stretch_440hz.wav";
  {
    std::ofstream out(wav_path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out.good());
    const std::uint32_t data_bytes =
        kTotalFrames * kChannels * static_cast<std::uint32_t>(sizeof(std::int16_t));
    const std::uint32_t riff_size = 36U + data_bytes;
    const std::uint32_t fmt_size = 16U;
    const std::uint16_t audio_fmt = 1U;  // PCM
    const std::uint32_t byte_rate =
        kSampleRate * kChannels * static_cast<std::uint32_t>(sizeof(std::int16_t));
    const std::uint16_t block_align =
        static_cast<std::uint16_t>(kChannels * static_cast<std::uint32_t>(sizeof(std::int16_t)));
    const std::uint16_t bits_per_sample = 16U;

    out.write("RIFF", 4);
    out.write(reinterpret_cast<const char*>(&riff_size), 4);
    out.write("WAVE", 4);
    out.write("fmt ", 4);
    out.write(reinterpret_cast<const char*>(&fmt_size), 4);
    out.write(reinterpret_cast<const char*>(&audio_fmt), 2);
    out.write(reinterpret_cast<const char*>(&kChannels), 2);
    out.write(reinterpret_cast<const char*>(&kSampleRate), 4);
    out.write(reinterpret_cast<const char*>(&byte_rate), 4);
    out.write(reinterpret_cast<const char*>(&block_align), 2);
    out.write(reinterpret_cast<const char*>(&bits_per_sample), 2);
    out.write("data", 4);
    out.write(reinterpret_cast<const char*>(&data_bytes), 4);

    std::vector<std::int16_t> pcm(static_cast<std::size_t>(kTotalFrames) * kChannels);
    for (std::uint32_t i = 0; i < kTotalFrames; ++i) {
      const double s = 0.7 * std::sin(kTwoPi * kFreqHz * static_cast<double>(i) /
                                      static_cast<double>(kSampleRate));
      const auto sample = static_cast<std::int16_t>(std::llround(s * 32767.0));
      const auto idx = static_cast<std::size_t>(i) * 2U;
      pcm[idx] = sample;
      pcm[idx + 1U] = sample;
    }
    out.write(reinterpret_cast<const char*>(pcm.data()),
              static_cast<std::streamsize>(data_bytes));
    ASSERT_TRUE(out.good());
  }

  const std::u8string wav_u8 = wav_path.u8string();
  const std::string wav_str(wav_u8.begin(), wav_u8.end());

  auto measure_zcr_hz = [](const std::vector<float>& interleaved) -> double {
    const std::size_t frames = interleaved.size() / 2;
    const std::size_t begin = frames / 5;
    const std::size_t end = frames - begin;
    std::size_t crossings = 0;
    for (std::size_t i = begin + 1; i < end; ++i) {
      if (interleaved[(i - 1) * 2] <= 0.0F && interleaved[i * 2] > 0.0F) {
        ++crossings;
      }
    }
    return static_cast<double>(crossings) /
           (static_cast<double>(end - begin) / static_cast<double>(kSampleRate));
  };

  auto render_offline = [&](double speed, bool preserve_pitch, std::int64_t render_frames,
                            std::vector<float>& out_samples) {
    EditorRuntime runtime(30);
    EditorContent content;
    content.assets.emplace(1, yacut::editor::AssetEntry{wav_str});
    content.track_kinds.emplace(1, TrackKind::audio);
    content.duration = std::chrono::milliseconds(1500);

    yacut::core::Clip clip;
    clip.id = 1;
    clip.track = 1;
    clip.asset_id = 1;
    clip.timeline_start = std::chrono::milliseconds(0);
    clip.source_in = std::chrono::milliseconds(0);
    clip.source_out = std::chrono::milliseconds(1800);
    clip.speed = speed;
    clip.preserve_pitch = preserve_pitch;
    ASSERT_TRUE(content.timeline.add_clip(clip).ok());

    RecordingAudioCommitter committer;
    AudioPipeline pipeline(runtime, committer);
    ASSERT_TRUE(pipeline.compile(content).ok());

    constexpr std::int64_t kBlock = 960;
    for (std::int64_t start = 0; start < render_frames; start += kBlock) {
      AudioRequest req =
          pipeline.make_request(SampleRange{start, kBlock}, 0, {}, 1.0, 1.0F, false);
      const AudioResult res = yacut::core::sync_wait(pipeline.execute(req));
      ASSERT_TRUE(res.ok());
    }
    pipeline.shutdown();
    out_samples = std::move(committer.samples);
  };

  // 1) 2.0x + preserve_pitch=true：音高保持 ~440Hz（±3%）。
  std::vector<float> fast_preserved;
  render_offline(2.0, true, 38400, fast_preserved);
  EXPECT_NEAR(measure_zcr_hz(fast_preserved), kFreqHz, kFreqHz * 0.03);

  // 2) 2.0x + preserve_pitch=false：线性插值变调，频率升高至 ~880Hz（±3%）。
  std::vector<float> fast_shifted;
  render_offline(2.0, false, 38400, fast_shifted);
  EXPECT_NEAR(measure_zcr_hz(fast_shifted), kFreqHz * 2.0, kFreqHz * 2.0 * 0.03);

  // 3) 0.5x + preserve_pitch=true：慢放仍保持 ~440Hz（±3%）。
  std::vector<float> slow_preserved;
  render_offline(0.5, true, 38400, slow_preserved);
  EXPECT_NEAR(measure_zcr_hz(slow_preserved), kFreqHz, kFreqHz * 0.03);

  // 4) 实时预览（realtime_cheaper）与离线导出（default_quality）均保持音高与等长输出，
  //    且离线导出两次运行保持确定性位一致。
  {
    EditorRuntime runtime(30);
    EditorContent content;
    content.assets.emplace(1, yacut::editor::AssetEntry{wav_str});
    content.track_kinds.emplace(1, TrackKind::audio);
    content.duration = std::chrono::milliseconds(1000);

    yacut::core::Clip clip;
    clip.id = 1;
    clip.track = 1;
    clip.asset_id = 1;
    clip.timeline_start = std::chrono::milliseconds(0);
    clip.source_in = std::chrono::milliseconds(0);
    clip.source_out = std::chrono::milliseconds(1500);
    clip.speed = 1.5;
    clip.preserve_pitch = true;
    ASSERT_TRUE(content.timeline.add_clip(clip).ok());

    RecordingAudioCommitter offline_committer_a;
    AudioPipeline offline_pipeline_a(runtime, offline_committer_a);
    ASSERT_TRUE(offline_pipeline_a.compile(content).ok());

    RecordingAudioCommitter offline_committer_b;
    AudioPipeline offline_pipeline_b(runtime, offline_committer_b);
    ASSERT_TRUE(offline_pipeline_b.compile(content).ok());

    AudioPipeline realtime_pipeline(runtime);
    ASSERT_TRUE(realtime_pipeline.compile(content).ok());
    realtime_pipeline.ring()->reset(0);

    std::vector<float> realtime_samples;
    constexpr std::int64_t kBlock = 960;
    for (std::int64_t start = 0; start < 24000; start += kBlock) {
      AudioRequest off_req_a =
          offline_pipeline_a.make_request(SampleRange{start, kBlock}, 0, {}, 1.0, 1.0F, false);
      ASSERT_TRUE(yacut::core::sync_wait(offline_pipeline_a.execute(off_req_a)).ok());

      AudioRequest off_req_b =
          offline_pipeline_b.make_request(SampleRange{start, kBlock}, 0, {}, 1.0, 1.0F, false);
      ASSERT_TRUE(yacut::core::sync_wait(offline_pipeline_b.execute(off_req_b)).ok());

      AudioRequest rt_req =
          realtime_pipeline.make_request(SampleRange{start, kBlock}, 0, {}, 1.0, 1.0F, false);
      ASSERT_TRUE(yacut::core::sync_wait(realtime_pipeline.execute(rt_req)).ok());

      std::vector<float> chunk(static_cast<std::size_t>(kBlock) * 2, 0.0F);
      ASSERT_EQ(realtime_pipeline.ring()->read_or_silence(chunk),
                static_cast<std::size_t>(kBlock));
      realtime_samples.insert(realtime_samples.end(), chunk.begin(), chunk.end());
    }

    ASSERT_EQ(realtime_samples.size(), offline_committer_a.samples.size());
    ASSERT_EQ(offline_committer_a.samples.size(), offline_committer_b.samples.size());
    EXPECT_NEAR(measure_zcr_hz(offline_committer_a.samples), kFreqHz, kFreqHz * 0.03);
    EXPECT_NEAR(measure_zcr_hz(realtime_samples), kFreqHz, kFreqHz * 0.03);

    float max_diff = 0.0F;
    for (std::size_t i = 0; i < offline_committer_a.samples.size(); ++i) {
      max_diff = std::max(
          max_diff, std::fabs(offline_committer_a.samples[i] - offline_committer_b.samples[i]));
    }
    EXPECT_NEAR(max_diff, 0.0F, 1e-6F);

    offline_pipeline_a.shutdown();
    offline_pipeline_b.shutdown();
    realtime_pipeline.shutdown();
  }

  // 5) 超高速（> 8.0x）自动静音：跳过解码与拉伸，输出严格全零且不报错。
  {
    std::vector<float> timelapse_samples;
    render_offline(16.0, true, 4800, timelapse_samples);
    ASSERT_EQ(timelapse_samples.size(), std::size_t{4800} * 2U);
    for (float s : timelapse_samples) {
      EXPECT_NEAR(s, 0.0F, 1e-6F);
    }
  }

  std::error_code ec;
  std::filesystem::remove(wav_path, ec);
}
