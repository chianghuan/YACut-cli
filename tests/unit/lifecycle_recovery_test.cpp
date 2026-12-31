// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "support/test_framework.hpp"
#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/executor/serial_executor.hpp"
#include "yacut/core/executor/thread_pool_executor.hpp"
#include "yacut/core/runtime/render_plan.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/editor/clip_decode_session.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/effect_gpu_cache.hpp"
#include "yacut/editor/player.hpp"
#include "yacut/ffmpeg/soft_video_decoder.hpp"
#include "yacut/hal/audio_output.hpp"
#include "yacut/hal/mock/mock_renderer.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/hal/surface.hpp"
#include "yacut/hal/video_decoder.hpp"

namespace {

using yacut::core::ErrorCode;
using yacut::core::ExecStatus;
using yacut::core::Expected;
using yacut::core::Status;
using yacut::core::TransportSnapshot;
using yacut::core::TransportState;
using yacut::draft::AssetOpener;
using yacut::editor::EditorConfig;
using yacut::editor::PlayerConfig;
using yacut::editor::RealClipDecodeSession;
using yacut::editor::RuntimeEvent;
using yacut::editor::RuntimeEventKind;
using yacut::editor::SourceProbeCache;
using yacut::editor::SuspendLevel;
using yacut::editor::YACutEditor;
using yacut::editor::YACutPlayer;
using yacut::hal::AudioFillCallback;
using yacut::hal::AudioOutputConfig;
using yacut::hal::DecodedFrame;
using yacut::hal::DecoderCapabilities;
using yacut::hal::DecoderConfig;
using yacut::hal::EncodedPacket;
using yacut::hal::IAudioOutput;
using yacut::hal::IVideoDecoder;
using yacut::hal::SurfaceInfo;
using yacut::hal::VideoDecoderBackend;
using yacut::hal::VideoSurface;

class TestAssetOpener final : public AssetOpener {
 public:
  Status open(std::string_view, std::string_view) override { return {}; }
};

std::filesystem::path repo_media_file(std::string_view rel) {
  return std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / rel;
}

std::string single_video_draft(std::string_view filename, int duration_ms) {
  return std::string(R"json({
  "version": 1,
  "canvas": {"width": 320, "height": 180},
  "assets": {"a1": ")json") +
         std::string(filename) +
         R"json("},
  "tracks": [
    {"id": "t1", "kind": "video", "clips": [
      {"id": "c1", "type": "video", "asset": "a1", "layer": 0,
       "timeline": {"start": 0, "end": )json" +
         std::to_string(duration_ms) + R"json(},
       "source": {"in": 0, "out": )json" +
         std::to_string(duration_ms) + R"json(}}
    ]}
  ]
})json";
}

std::string av_draft(std::string_view filename, int duration_ms) {
  return std::string(R"json({
  "version": 1,
  "canvas": {"width": 320, "height": 180},
  "assets": {"a1": ")json") +
         std::string(filename) +
         R"json("},
  "tracks": [
    {"id": "v1", "kind": "video", "clips": [
      {"id": "vc1", "type": "video", "asset": "a1", "layer": 0,
       "timeline": {"start": 0, "end": )json" +
         std::to_string(duration_ms) + R"json(},
       "source": {"in": 0, "out": )json" +
         std::to_string(duration_ms) + R"json(}}
    ]},
    {"id": "au1", "kind": "audio", "clips": [
      {"id": "ac1", "type": "audio", "asset": "a1",
       "timeline": {"start": 0, "end": )json" +
         std::to_string(duration_ms) + R"json(},
       "source": {"in": 0, "out": )json" +
         std::to_string(duration_ms) + R"json(}}
    ]}
  ]
})json";
}

// 可注入 surface_lost / device_lost 故障的测试输出面。
class FaultSurface final : public VideoSurface {
 public:
  Status present(const yacut::core::VideoToken& token, const yacut::core::FrameRef&) override {
    const ErrorCode fault = next_present_fault_.exchange(ErrorCode::none, std::memory_order_acq_rel);
    if (fault != ErrorCode::none) {
      return fault;
    }
    const ErrorCode sticky = sticky_present_fault_.load(std::memory_order_acquire);
    if (sticky != ErrorCode::none) {
      return sticky;
    }
    last_presented_ts_ns_.store(token.timeline_ts.count(), std::memory_order_release);
    presented_.fetch_add(1U, std::memory_order_acq_rel);
    return {};
  }

  SurfaceInfo info() const override { return SurfaceInfo{320, 180}; }

  void detach_renderer() noexcept override { detached_.fetch_add(1U, std::memory_order_acq_rel); }

  void fail_next_present(ErrorCode code) noexcept {
    next_present_fault_.store(code, std::memory_order_release);
  }

  void set_sticky_fault(ErrorCode code) noexcept {
    sticky_present_fault_.store(code, std::memory_order_release);
  }

  std::size_t presented() const noexcept { return presented_.load(std::memory_order_acquire); }
  std::size_t detached() const noexcept { return detached_.load(std::memory_order_acquire); }
  std::chrono::nanoseconds last_presented_ts() const noexcept {
    return std::chrono::nanoseconds{last_presented_ts_ns_.load(std::memory_order_acquire)};
  }

 private:
  std::atomic<ErrorCode> next_present_fault_{ErrorCode::none};
  std::atomic<ErrorCode> sticky_present_fault_{ErrorCode::none};
  std::atomic<std::size_t> presented_{0U};
  std::atomic<std::size_t> detached_{0U};
  std::atomic<std::int64_t> last_presented_ts_ns_{-1};
};

// 可观测 trim_caches / 析构计数 / device_lost 故障注入的测试渲染器。
struct TestRendererTelemetry {
  std::atomic<std::size_t> created{0U};
  std::atomic<std::size_t> destroyed{0U};
  std::atomic<std::size_t> trim_calls{0U};
  std::atomic<ErrorCode> next_render_fault{ErrorCode::none};
};

class CpuPassContext final : public yacut::hal::IGpuContext {
 public:
  explicit CpuPassContext(yacut::hal::IGpuContext& inner) : inner_(inner) {}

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

class FaultTestRenderer final : public yacut::hal::IRenderer,
                                public yacut::hal::ICompositorRenderer {
 public:
  explicit FaultTestRenderer(std::shared_ptr<TestRendererTelemetry> telemetry)
      : telemetry_(std::move(telemetry)) {
    if (telemetry_) {
      telemetry_->created.fetch_add(1U, std::memory_order_acq_rel);
    }
  }

  ~FaultTestRenderer() override {
    if (telemetry_) {
      telemetry_->destroyed.fetch_add(1U, std::memory_order_acq_rel);
    }
  }

  yacut::hal::RendererCapabilities query_capabilities() const noexcept override {
    return mock_.query_capabilities();
  }

  yacut::core::Task<Expected<yacut::hal::RenderResult>> render(
      const yacut::hal::RenderRequest& request, const yacut::core::VideoToken& token) override {
    if (token.cancelled()) {
      co_return ErrorCode::cancelled;
    }
    if (telemetry_) {
      const ErrorCode fault =
          telemetry_->next_render_fault.exchange(ErrorCode::none, std::memory_order_acq_rel);
      if (fault != ErrorCode::none) {
        co_return fault;
      }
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

  void trim_caches() noexcept override {
    mock_.trim_caches();
    if (telemetry_) {
      telemetry_->trim_calls.fetch_add(1U, std::memory_order_acq_rel);
    }
  }

 private:
  std::shared_ptr<TestRendererTelemetry> telemetry_;
  yacut::hal::MockRenderer mock_;
  CpuPassContext context_{mock_.context()};
};

// 包装真实 FFmpeg 软解并支持精准注入 session_invalidated 的模拟硬解后端。
struct FaultDecoderControl {
  std::atomic<std::size_t> instance_count{0U};
  std::atomic<std::size_t> configure_count{0U};
  std::atomic<bool> fail_submit_once{false};
  std::atomic<bool> fail_retrieve_once{false};
  std::atomic<bool> fail_retrieve_always_after_arm{false};
  std::atomic<bool> fail_reconfigure{false};
};

class FaultHwVideoDecoder final : public IVideoDecoder {
 public:
  explicit FaultHwVideoDecoder(std::shared_ptr<FaultDecoderControl> ctrl)
      : ctrl_(std::move(ctrl)),
        inner_(std::make_unique<yacut::ffmpeg::FFmpegSoftVideoDecoder>()) {
    if (ctrl_) {
      instance_index_ = ctrl_->instance_count.fetch_add(1U, std::memory_order_acq_rel);
    }
  }

  DecoderCapabilities query_capabilities() const noexcept override {
    DecoderCapabilities caps = inner_->query_capabilities();
    caps.hardware_accelerated = true;
    return caps;
  }

  bool supports_codec(std::string_view codec) const noexcept override {
    return inner_->supports_codec(codec);
  }

  Status configure(const DecoderConfig& config) override {
    const std::size_t call_idx =
        ctrl_ ? ctrl_->configure_count.fetch_add(1U, std::memory_order_acq_rel) : 0U;
    // 第 0 个实例是 probe_first_frame 的临时探测解码器；第 1 个实例是正式会话解码器。
    if (ctrl_ && instance_index_ >= 1U && local_configure_count_ >= 1U &&
        ctrl_->fail_reconfigure.load(std::memory_order_acquire)) {
      return ErrorCode::session_invalidated;
    }
    ++local_configure_count_;
    (void)call_idx;
    return inner_->configure(config);
  }

  Status submit_packet(const EncodedPacket& packet) override {
    if (ctrl_ && instance_index_ >= 1U &&
        ctrl_->fail_submit_once.exchange(false, std::memory_order_acq_rel)) {
      return ErrorCode::session_invalidated;
    }
    return inner_->submit_packet(packet);
  }

  yacut::core::Task<Expected<DecodedFrame>> retrieve(const yacut::core::VideoToken& token) override {
    if (ctrl_ && instance_index_ >= 1U) {
      if (ctrl_->fail_retrieve_once.exchange(false, std::memory_order_acq_rel)) {
        co_return Expected<DecodedFrame>(ErrorCode::session_invalidated);
      }
      if (ctrl_->fail_retrieve_always_after_arm.load(std::memory_order_acquire)) {
        co_return Expected<DecodedFrame>(ErrorCode::session_invalidated);
      }
    }
    co_return co_await inner_->retrieve(token);
  }

  Status signal_end_of_stream() override { return inner_->signal_end_of_stream(); }
  Status flush() override { return inner_->flush(); }
  std::chrono::nanoseconds latency() const noexcept override { return inner_->latency(); }

 private:
  std::shared_ptr<FaultDecoderControl> ctrl_;
  std::unique_ptr<yacut::ffmpeg::FFmpegSoftVideoDecoder> inner_;
  std::size_t instance_index_ = 0U;
  std::size_t local_configure_count_ = 0U;
};

// 可模拟播放中途设备断开（停止拉流）与恢复（恢复拉流）的测试音频输出。
class ControlledAudioOutput final : public IAudioOutput {
 public:
  ~ControlledAudioOutput() override { close(); }

  Status open(const AudioOutputConfig& config) override {
    std::lock_guard<std::mutex> lock(mutex_);
    config_ = config;
    opened_ = true;
    return {};
  }

  Status start(AudioFillCallback fill, void* user) override {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!opened_ || fill == nullptr) {
        return ErrorCode::not_ready;
      }
      fill_ = fill;
      user_ = user;
      running_.store(true, std::memory_order_release);
    }
    if (worker_.joinable()) {
      worker_.join();
    }
    worker_ = std::thread([this] { pump_loop(); });
    return {};
  }

  void stop() noexcept override {
    running_.store(false, std::memory_order_release);
    if (worker_.joinable()) {
      worker_.join();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    fill_ = nullptr;
    user_ = nullptr;
  }

  std::chrono::nanoseconds device_latency() const noexcept override {
    return std::chrono::milliseconds(5);
  }

  AudioOutputConfig format() const noexcept override {
    std::lock_guard<std::mutex> lock(mutex_);
    return config_;
  }

  void close() noexcept override {
    stop();
    std::lock_guard<std::mutex> lock(mutex_);
    opened_ = false;
  }

  void set_stalled(bool stalled) noexcept { stalled_.store(stalled, std::memory_order_release); }
  std::size_t pulls() const noexcept { return pulls_.load(std::memory_order_acquire); }

 private:
  void pump_loop() {
    std::vector<float> buf(std::size_t{960U} * std::size_t{2U}, 0.0F);
    while (running_.load(std::memory_order_acquire)) {
      if (!stalled_.load(std::memory_order_acquire)) {
        AudioFillCallback cb = nullptr;
        void* user = nullptr;
        {
          std::lock_guard<std::mutex> lock(mutex_);
          cb = fill_;
          user = user_;
        }
        if (cb != nullptr) {
          cb(user, buf);
          pulls_.fetch_add(1U, std::memory_order_acq_rel);
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }

  mutable std::mutex mutex_;
  AudioOutputConfig config_{};
  AudioFillCallback fill_ = nullptr;
  void* user_ = nullptr;
  bool opened_ = false;
  std::atomic<bool> running_{false};
  std::atomic<bool> stalled_{false};
  std::atomic<std::size_t> pulls_{0U};
  std::thread worker_;
};

template <class Pred>
bool wait_for_condition(Pred&& pred,
                        std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return pred();
}

}  // namespace

TEST(LifecycleContract, NewErrorCodesAndMessagesAreWellFormed) {
  EXPECT_EQ(static_cast<std::uint16_t>(ErrorCode::session_invalidated), 104U);
  EXPECT_EQ(static_cast<std::uint16_t>(ErrorCode::surface_lost), 201U);
  EXPECT_EQ(static_cast<std::uint16_t>(ErrorCode::device_lost), 202U);

  EXPECT_FALSE(yacut::core::error_message(ErrorCode::session_invalidated).empty());
  EXPECT_FALSE(yacut::core::error_message(ErrorCode::surface_lost).empty());
  EXPECT_FALSE(yacut::core::error_message(ErrorCode::device_lost).empty());
  EXPECT_NE(yacut::core::error_message(ErrorCode::session_invalidated), "unknown error");
  EXPECT_NE(yacut::core::error_message(ErrorCode::surface_lost), "unknown error");
  EXPECT_NE(yacut::core::error_message(ErrorCode::device_lost), "unknown error");
}

TEST(LifecycleDecodeSelfHeal, HardwareReconfigureRecoversTransparentlyFromSessionInvalidated) {
  const std::filesystem::path media = repo_media_file("media/clip-a.mp4");
  ASSERT_TRUE(std::filesystem::exists(media));

  auto ctrl = std::make_shared<FaultDecoderControl>();
  yacut::core::BackendRegistry backends;
  ASSERT_TRUE(backends
                  .register_backend(
                      yacut::core::BackendKind::decoder, "fault_hw",
                      [ctrl]() -> std::unique_ptr<yacut::core::Backend> {
                        return std::make_unique<VideoDecoderBackend>(
                            "fault_hw", std::make_unique<FaultHwVideoDecoder>(ctrl));
                      })
                  .ok());

  yacut::core::ThreadPoolExecutor pool(2);
  yacut::core::SerialExecutor io_exec(pool);
  yacut::core::SerialExecutor decode_exec(pool);
  SourceProbeCache probe_cache;

  RealClipDecodeSession session(media.string(), backends, io_exec, decode_exec, 30U,
                                /*prefer_platform_buffer=*/false, &probe_cache);
  ASSERT_TRUE(session.open_container().ok());
  ASSERT_TRUE(session.configure_decoder().ok());
  EXPECT_EQ(session.active_decoder_backend(), "fault_hw");

  yacut::core::ClipDecodeOp op;
  op.track_id = 1;
  op.clip_id = 1;
  op.asset_id = 1;
  op.source_in = std::chrono::nanoseconds::zero();
  op.source_out = std::chrono::seconds(2);
  op.source_ts = std::chrono::milliseconds(0);

  yacut::core::VideoToken tok;
  tok.context.epoch = 1;
  tok.timeline_ts = op.source_ts;

  // 正常解码首帧。
  auto first = yacut::core::sync_wait(session.decode(op, tok, nullptr));
  ASSERT_EQ(first.status, ExecStatus::ok);
  EXPECT_TRUE(first.frame.valid());
  EXPECT_EQ(session.session_recovery_count(), 0U);

  // 在 GOP 中途目标注入 session_invalidated，硬件解码器二次 configure 成功。
  ctrl->fail_submit_once.store(true, std::memory_order_release);
  op.source_ts = std::chrono::milliseconds(500);
  tok.timeline_ts = op.source_ts;
  auto recovered = yacut::core::sync_wait(session.decode(op, tok, nullptr));
  ASSERT_EQ(recovered.status, ExecStatus::ok);
  EXPECT_TRUE(recovered.frame.valid());
  EXPECT_EQ(session.session_recovery_count(), 1U);
  EXPECT_EQ(session.active_decoder_backend(), "fault_hw");
  EXPECT_TRUE(recovered.pts <= op.source_ts + std::chrono::milliseconds(5));
  EXPECT_TRUE(recovered.pts >= op.source_ts - std::chrono::milliseconds(100));

  session.close();
}

TEST(LifecycleDecodeSelfHeal, FallsBackToSoftDecoderWhenHardwareReconfigureFails) {
  const std::filesystem::path media = repo_media_file("media/clip-a.mp4");
  ASSERT_TRUE(std::filesystem::exists(media));

  auto ctrl = std::make_shared<FaultDecoderControl>();
  yacut::core::BackendRegistry backends;
  ASSERT_TRUE(backends
                  .register_backend(
                      yacut::core::BackendKind::decoder, "fault_hw",
                      [ctrl]() -> std::unique_ptr<yacut::core::Backend> {
                        return std::make_unique<VideoDecoderBackend>(
                            "fault_hw", std::make_unique<FaultHwVideoDecoder>(ctrl));
                      })
                  .ok());

  yacut::core::ThreadPoolExecutor pool(2);
  yacut::core::SerialExecutor io_exec(pool);
  yacut::core::SerialExecutor decode_exec(pool);
  SourceProbeCache probe_cache;

  RealClipDecodeSession session(media.string(), backends, io_exec, decode_exec, 30U,
                                /*prefer_platform_buffer=*/false, &probe_cache);
  ASSERT_TRUE(session.open_container().ok());
  ASSERT_TRUE(session.configure_decoder().ok());
  EXPECT_EQ(session.active_decoder_backend(), "fault_hw");

  yacut::core::ClipDecodeOp op;
  op.track_id = 1;
  op.clip_id = 1;
  op.asset_id = 1;
  op.source_in = std::chrono::nanoseconds::zero();
  op.source_out = std::chrono::seconds(2);
  op.source_ts = std::chrono::milliseconds(0);

  yacut::core::VideoToken tok;
  tok.context.epoch = 1;
  tok.timeline_ts = op.source_ts;

  auto first = yacut::core::sync_wait(session.decode(op, tok, nullptr));
  ASSERT_EQ(first.status, ExecStatus::ok);

  // 注入 retrieve session_invalidated，且二次 configure 失败 -> 必须透明回落 FFmpeg 软解。
  ctrl->fail_retrieve_once.store(true, std::memory_order_release);
  ctrl->fail_reconfigure.store(true, std::memory_order_release);
  op.source_ts = std::chrono::milliseconds(600);
  tok.timeline_ts = op.source_ts;
  auto recovered = yacut::core::sync_wait(session.decode(op, tok, nullptr));
  ASSERT_EQ(recovered.status, ExecStatus::ok);
  EXPECT_TRUE(recovered.frame.valid());
  EXPECT_EQ(session.session_recovery_count(), 1U);
  EXPECT_TRUE(session.active_decoder_backend().empty());
  EXPECT_TRUE(recovered.pts <= op.source_ts + std::chrono::milliseconds(5));
  EXPECT_TRUE(recovered.pts >= op.source_ts - std::chrono::milliseconds(100));

  // 后续帧在软解上持续正常输出，不再触发故障。
  op.source_ts = std::chrono::milliseconds(700);
  tok.timeline_ts = op.source_ts;
  auto next = yacut::core::sync_wait(session.decode(op, tok, nullptr));
  ASSERT_EQ(next.status, ExecStatus::ok);
  EXPECT_TRUE(next.frame.valid());

  session.close();
}

TEST(LifecycleDecodeSelfHeal, FallsBackToSoftDecoderWhenSecondHardwareDecodeAlsoInvalidates) {
  const std::filesystem::path media = repo_media_file("media/clip-a.mp4");
  ASSERT_TRUE(std::filesystem::exists(media));

  auto ctrl = std::make_shared<FaultDecoderControl>();
  yacut::core::BackendRegistry backends;
  ASSERT_TRUE(backends
                  .register_backend(
                      yacut::core::BackendKind::decoder, "fault_hw",
                      [ctrl]() -> std::unique_ptr<yacut::core::Backend> {
                        return std::make_unique<VideoDecoderBackend>(
                            "fault_hw", std::make_unique<FaultHwVideoDecoder>(ctrl));
                      })
                  .ok());

  yacut::core::ThreadPoolExecutor pool(2);
  yacut::core::SerialExecutor io_exec(pool);
  yacut::core::SerialExecutor decode_exec(pool);

  RealClipDecodeSession session(media.string(), backends, io_exec, decode_exec, 30U,
                                /*prefer_platform_buffer=*/false, nullptr);
  ASSERT_TRUE(session.open_container().ok());
  ASSERT_TRUE(session.configure_decoder().ok());
  EXPECT_EQ(session.active_decoder_backend(), "fault_hw");

  yacut::core::ClipDecodeOp op;
  op.track_id = 1;
  op.clip_id = 1;
  op.asset_id = 1;
  op.source_in = std::chrono::nanoseconds::zero();
  op.source_out = std::chrono::seconds(2);
  op.source_ts = std::chrono::milliseconds(0);

  yacut::core::VideoToken tok;
  tok.context.epoch = 1;
  tok.timeline_ts = op.source_ts;

  ASSERT_EQ(yacut::core::sync_wait(session.decode(op, tok, nullptr)).status, ExecStatus::ok);

  // 硬件二次 configure 成功，但重试解码仍报 session_invalidated -> 单次有界回落软解，绝不死循环。
  ctrl->fail_retrieve_always_after_arm.store(true, std::memory_order_release);
  op.source_ts = std::chrono::milliseconds(400);
  tok.timeline_ts = op.source_ts;
  auto recovered = yacut::core::sync_wait(session.decode(op, tok, nullptr));
  ASSERT_EQ(recovered.status, ExecStatus::ok);
  EXPECT_TRUE(recovered.frame.valid());
  EXPECT_EQ(session.session_recovery_count(), 1U);
  EXPECT_TRUE(session.active_decoder_backend().empty());

  session.close();
}

TEST(LifecycleEditor, SuspendLightDeepReplaceSurfaceAndTrimMemoryPreserveBookmarkAndStability) {
  const std::filesystem::path media = repo_media_file("media/clip-a.mp4");
  ASSERT_TRUE(std::filesystem::exists(media));

  auto telemetry = std::make_shared<TestRendererTelemetry>();
  EditorConfig cfg;
  cfg.resource_root = media.parent_path().string();
  cfg.asset_opener = std::make_shared<TestAssetOpener>();
  cfg.preferred_renderer = "fault_test_renderer";
  auto created = YACutEditor::create(cfg);
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();

  ASSERT_TRUE(editor.backends()
                  .register_backend(
                      yacut::core::BackendKind::renderer, "fault_test_renderer",
                      [telemetry]() -> std::unique_ptr<yacut::core::Backend> {
                        return std::make_unique<yacut::hal::RendererBackend>(
                            "fault_test_renderer", std::make_shared<FaultTestRenderer>(telemetry));
                      })
                  .ok());

  const auto* player_addr = &editor.player();
  const auto* exporter_addr = &editor.exporter();
  const auto* grabber_addr = &editor.grabber();

  ASSERT_TRUE(editor.load(single_video_draft(media.filename().string(), 2000)).ok());

  auto surf1 = std::make_shared<FaultSurface>();
  auto audio1 = std::make_shared<ControlledAudioOutput>();
  ASSERT_TRUE(editor.attach_surface(surf1, audio1).ok());
  EXPECT_EQ(telemetry->created.load(), 1U);

  // 轻度内存裁剪：不中断当前附着态，直接调用 renderer_->trim_caches()。
  const std::size_t trims_before = telemetry->trim_calls.load();
  editor.trim_memory();
  EXPECT_EQ(telemetry->trim_calls.load(), trims_before + 1U);
  EXPECT_TRUE(editor.surface_attached());

  // 定位到 500ms 并开播。
  ASSERT_TRUE(editor.player().seek(std::chrono::milliseconds(500)).ok());
  ASSERT_TRUE(editor.player().play().ok());
  ASSERT_TRUE(wait_for_condition([&] {
    const auto s = editor.player().snapshot();
    return s.state == TransportState::playing && s.playhead >= std::chrono::milliseconds(530);
  }));

  // 1) 重复 suspend(light)：幂等保留 bookmark 与 was_playing 意图，且不销毁渲染器。
  ASSERT_TRUE(editor.suspend(SuspendLevel::light).ok());
  EXPECT_FALSE(editor.surface_attached());
  EXPECT_EQ(telemetry->destroyed.load(), 0U);
  EXPECT_TRUE(telemetry->trim_calls.load() >= trims_before + 2U);
  ASSERT_TRUE(editor.suspend(SuspendLevel::light).ok());  // 幂等重入

  // resume_player(resume_playback_if_was_playing=true)：恢复书签并自动续播。
  auto surf2 = std::make_shared<FaultSurface>();
  ASSERT_TRUE(editor.resume_player(surf2, nullptr, {}, /*resume_playback_if_was_playing=*/true).ok());
  EXPECT_TRUE(editor.surface_attached());
  EXPECT_EQ(telemetry->created.load(), 1U);  // 轻挂起复用热渲染器
  EXPECT_EQ(editor.player().snapshot().state, TransportState::playing);
  EXPECT_TRUE(editor.player().snapshot().playhead >= std::chrono::milliseconds(500));
  ASSERT_TRUE(wait_for_condition([&] { return surf2->presented() > 0U; }));

  // 2) suspend(light) -> 升级 suspend(deep) -> resume_player：
  //    升级期间保留原书签与 was_playing，深挂起释放渲染器与音频引用，恢复时重建渲染器。
  ASSERT_TRUE(editor.suspend(SuspendLevel::light).ok());
  ASSERT_TRUE(editor.suspend(SuspendLevel::deep).ok());
  EXPECT_EQ(telemetry->destroyed.load(), 1U);
  EXPECT_EQ(audio1.use_count(), 1);  // 深挂起不悬留旧音频设备引用
  ASSERT_TRUE(editor.suspend(SuspendLevel::deep).ok());  // 幂等重入

  auto surf3 = std::make_shared<FaultSurface>();
  ASSERT_TRUE(editor.resume_player(surf3, nullptr, {}, /*resume_playback_if_was_playing=*/false).ok());
  EXPECT_EQ(telemetry->created.load(), 2U);  // 深挂起后重建渲染器
  EXPECT_NE(editor.player().snapshot().state, TransportState::playing);  // 按请求保持非播放态仅刷首帧
  EXPECT_TRUE(editor.player().snapshot().playhead >= std::chrono::milliseconds(500));
  EXPECT_TRUE(surf3->presented() > 0U);

  // 3) 直接 suspend(deep)（播放态）-> resume_player(true) 恢复播放。
  ASSERT_TRUE(editor.player().play().ok());
  ASSERT_TRUE(wait_for_condition([&] {
    return editor.player().snapshot().state == TransportState::playing;
  }));
  const auto playhead_before_deep = editor.player().snapshot().playhead;
  ASSERT_TRUE(editor.suspend(SuspendLevel::deep).ok());
  EXPECT_EQ(telemetry->destroyed.load(), 2U);

  auto surf4 = std::make_shared<FaultSurface>();
  ASSERT_TRUE(editor.resume_player(surf4, nullptr, {}, /*resume_playback_if_was_playing=*/true).ok());
  EXPECT_EQ(telemetry->created.load(), 3U);
  EXPECT_EQ(editor.player().snapshot().state, TransportState::playing);
  EXPECT_TRUE(editor.player().snapshot().playhead >= playhead_before_deep - std::chrono::milliseconds(50));

  // 4) replace_surface(nullptr) -> replace_surface(new_surface)：保留书签与播放态。
  ASSERT_TRUE(editor.replace_surface(nullptr).ok());
  EXPECT_FALSE(editor.surface_attached());
  EXPECT_EQ(telemetry->destroyed.load(), 2U);  // 轻挂起，未销毁渲染器
  auto surf5 = std::make_shared<FaultSurface>();
  ASSERT_TRUE(editor.replace_surface(surf5).ok());
  EXPECT_TRUE(editor.surface_attached());
  EXPECT_EQ(telemetry->created.load(), 3U);  // 复用渲染器
  EXPECT_EQ(editor.player().snapshot().state, TransportState::playing);
  ASSERT_TRUE(wait_for_condition([&] { return surf5->presented() > 0U; }));

  // 5) 播放中直接热替换 replace_surface(surf6)。
  auto surf6 = std::make_shared<FaultSurface>();
  ASSERT_TRUE(editor.replace_surface(surf6).ok());
  EXPECT_TRUE(surf5->detached() >= 1U);
  EXPECT_EQ(editor.player().snapshot().state, TransportState::playing);
  ASSERT_TRUE(wait_for_condition([&] { return surf6->presented() > 0U; }));

  // 终身稳定控制面地址全程不变。
  EXPECT_EQ(&editor.player(), player_addr);
  EXPECT_EQ(&editor.exporter(), exporter_addr);
  EXPECT_EQ(&editor.grabber(), grabber_addr);

  ASSERT_TRUE(editor.release_resources().ok());
}

TEST(LifecycleRuntimeEvents, SurfaceLostAndDeviceLostEmitEventsPauseGracefullyAndRecover) {
  const std::filesystem::path media = repo_media_file("media/clip-a.mp4");
  ASSERT_TRUE(std::filesystem::exists(media));

  auto telemetry = std::make_shared<TestRendererTelemetry>();
  EditorConfig cfg;
  cfg.resource_root = media.parent_path().string();
  cfg.asset_opener = std::make_shared<TestAssetOpener>();
  cfg.preferred_renderer = "fault_test_renderer";
  auto created = YACutEditor::create(cfg);
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();

  ASSERT_TRUE(editor.backends()
                  .register_backend(
                      yacut::core::BackendKind::renderer, "fault_test_renderer",
                      [telemetry]() -> std::unique_ptr<yacut::core::Backend> {
                        return std::make_unique<yacut::hal::RendererBackend>(
                            "fault_test_renderer", std::make_shared<FaultTestRenderer>(telemetry));
                      })
                  .ok());

  std::mutex ev_mutex;
  std::vector<RuntimeEvent> events;
  editor.set_runtime_event_callback([&](const RuntimeEvent& ev) {
    std::lock_guard<std::mutex> lock(ev_mutex);
    events.push_back(ev);
  });

  ASSERT_TRUE(editor.load(single_video_draft(media.filename().string(), 2000)).ok());

  // 1) 播放中 Surface 返回 surface_lost -> 优雅暂停保留播头并上报 RuntimeEventKind::surface_lost，
  //    随后 replace_surface(new_surf) 无缝恢复播放。
  auto bad_surface = std::make_shared<FaultSurface>();
  ASSERT_TRUE(editor.attach_surface(bad_surface).ok());
  ASSERT_TRUE(editor.player().seek(std::chrono::milliseconds(400)).ok());
  ASSERT_TRUE(editor.player().play().ok());
  ASSERT_TRUE(wait_for_condition([&] {
    return editor.player().snapshot().state == TransportState::playing &&
           bad_surface->presented() >= 2U;
  }));

  bad_surface->set_sticky_fault(ErrorCode::surface_lost);
  ASSERT_TRUE(wait_for_condition([&] {
    std::lock_guard<std::mutex> lock(ev_mutex);
    for (const auto& ev : events) {
      if (ev.kind == RuntimeEventKind::surface_lost) {
        return true;
      }
    }
    return false;
  }));
  ASSERT_TRUE(wait_for_condition([&] {
    return editor.player().snapshot().state == TransportState::paused;
  }));
  const auto playhead_after_surface_lost = editor.player().snapshot().playhead;
  EXPECT_TRUE(playhead_after_surface_lost >= std::chrono::milliseconds(400));

  auto recovered_surface = std::make_shared<FaultSurface>();
  ASSERT_TRUE(editor.replace_surface(recovered_surface).ok());
  EXPECT_EQ(editor.player().snapshot().state, TransportState::playing);
  EXPECT_TRUE(editor.player().snapshot().playhead >=
              playhead_after_surface_lost - std::chrono::milliseconds(50));
  ASSERT_TRUE(wait_for_condition([&] { return recovered_surface->presented() >= 2U; }));

  // 2) 播放中 Renderer 返回 device_lost -> 优雅暂停并上报 RuntimeEventKind::device_lost，
  //    随后 resume_player 触发 L4 全栈重建新渲染器并恢复播放。
  const std::size_t created_before_device_lost = telemetry->created.load();
  telemetry->next_render_fault.store(ErrorCode::device_lost, std::memory_order_release);

  ASSERT_TRUE(wait_for_condition([&] {
    std::lock_guard<std::mutex> lock(ev_mutex);
    for (const auto& ev : events) {
      if (ev.kind == RuntimeEventKind::device_lost) {
        return true;
      }
    }
    return false;
  }));
  ASSERT_TRUE(wait_for_condition([&] {
    return editor.player().snapshot().state == TransportState::paused;
  }));

  auto post_device_lost_surface = std::make_shared<FaultSurface>();
  ASSERT_TRUE(editor.resume_player(post_device_lost_surface).ok());
  EXPECT_EQ(telemetry->created.load(), created_before_device_lost + 1U);
  EXPECT_EQ(editor.player().snapshot().state, TransportState::playing);
  ASSERT_TRUE(wait_for_condition([&] { return post_device_lost_surface->presented() >= 2U; }));

  ASSERT_TRUE(editor.release_resources().ok());
}

TEST(LifecycleAudioResilience, MidPlaybackAudioStallFallsBackToWallClockWithoutStalling) {
  const std::filesystem::path media = repo_media_file("media-720p/BigBuckBunny-720p-av.mp4");
  ASSERT_TRUE(std::filesystem::exists(media));

  EditorConfig cfg;
  cfg.resource_root = media.parent_path().string();
  cfg.asset_opener = std::make_shared<TestAssetOpener>();
  cfg.prefer_gpu = false;
  auto created = YACutEditor::create(cfg);
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();

  std::mutex ev_mutex;
  std::vector<RuntimeEvent> events;
  editor.set_runtime_event_callback([&](const RuntimeEvent& ev) {
    std::lock_guard<std::mutex> lock(ev_mutex);
    events.push_back(ev);
  });

  ASSERT_TRUE(editor.load(av_draft(media.filename().string(), 2500)).ok());

  auto surface = std::make_shared<FaultSurface>();
  auto audio = std::make_shared<ControlledAudioOutput>();
  ASSERT_TRUE(editor.attach_surface(surface, audio).ok());
  ASSERT_TRUE(editor.player().play().ok());

  // 等待音频硬件回调稳定运行并驱动主时钟。
  ASSERT_TRUE(wait_for_condition([&] { return audio->pulls() >= 4U; }));
  EXPECT_FALSE(editor.player().silent_audio_fallback());

  // 模拟播放中途音频设备断连（停止拉流）：必须在 ~150ms 后平滑降级为墙钟静音，绝不卡死主时钟。
  audio->set_stalled(true);
  ASSERT_TRUE(wait_for_condition([&] {
    std::lock_guard<std::mutex> lock(ev_mutex);
    for (const auto& ev : events) {
      if (ev.kind == RuntimeEventKind::audio_fallback_silent) {
        return true;
      }
    }
    return false;
  }));
  EXPECT_TRUE(editor.player().silent_audio_fallback());

  // 确认降级后播头持续单调推进且视频持续上屏。
  const auto playhead_at_fallback = editor.player().snapshot().playhead;
  const std::size_t presented_at_fallback = surface->presented();
  ASSERT_TRUE(wait_for_condition([&] {
    const auto s = editor.player().snapshot();
    return s.playhead >= playhead_at_fallback + std::chrono::milliseconds(150) &&
           surface->presented() > presented_at_fallback;
  }));

  // 模拟音频设备重连恢复拉流 -> 上报 audio_recovered 并清除降级标志。
  audio->set_stalled(false);
  ASSERT_TRUE(wait_for_condition([&] {
    std::lock_guard<std::mutex> lock(ev_mutex);
    for (const auto& ev : events) {
      if (ev.kind == RuntimeEventKind::audio_recovered) {
        return true;
      }
    }
    return false;
  }));
  EXPECT_FALSE(editor.player().silent_audio_fallback());

  ASSERT_TRUE(editor.player().pause().ok());
  ASSERT_TRUE(editor.release_resources().ok());
}

TEST(LifecycleAudioResilience, SuspendLightThenResumeAndPlayDoesNotDeadlock) {
  const std::filesystem::path media = repo_media_file("media-720p/BigBuckBunny-720p-av.mp4");
  ASSERT_TRUE(std::filesystem::exists(media));

  EditorConfig cfg;
  cfg.resource_root = media.parent_path().string();
  cfg.asset_opener = std::make_shared<TestAssetOpener>();
  cfg.prefer_gpu = false;
  auto created = YACutEditor::create(cfg);
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();

  ASSERT_TRUE(editor.load(av_draft(media.filename().string(), 2500)).ok());

  // 1) Exact preview-server sequence: attach_surface -> seek(0) -> suspend(light) ->
  //    resume_player(nullptr audio => reuse last_audio_output_, resume_playback=false) -> play().
  auto surf1 = std::make_shared<FaultSurface>();
  auto audio1 = std::make_shared<ControlledAudioOutput>();
  ASSERT_TRUE(editor.attach_surface(surf1, audio1).ok());
  ASSERT_TRUE(editor.player().seek(std::chrono::nanoseconds::zero()).ok());
  ASSERT_TRUE(editor.suspend(SuspendLevel::light).ok());

  auto surf2 = std::make_shared<FaultSurface>();
  const std::size_t pulls_before = audio1->pulls();
  ASSERT_TRUE(
      editor.resume_player(surf2, nullptr, PlayerConfig{}, /*resume_playback_if_was_playing=*/false)
          .ok());
  ASSERT_TRUE(editor.player().play().ok());
  ASSERT_TRUE(wait_for_condition([&] {
    const auto s = editor.player().snapshot();
    return s.state == TransportState::playing && audio1->pulls() >= pulls_before + 2U &&
           surf2->presented() >= 1U;
  }));

  // 2) Suspend(light) while actively playing -> resume_player(resume_playback=true).
  ASSERT_TRUE(editor.suspend(SuspendLevel::light).ok());
  auto surf3 = std::make_shared<FaultSurface>();
  auto audio3 = std::make_shared<ControlledAudioOutput>();
  ASSERT_TRUE(
      editor.resume_player(surf3, audio3, PlayerConfig{}, /*resume_playback_if_was_playing=*/true)
          .ok());
  ASSERT_TRUE(wait_for_condition([&] {
    const auto s = editor.player().snapshot();
    return s.state == TransportState::playing && audio3->pulls() >= 2U && surf3->presented() >= 1U;
  }));

  // 3) Suspend(light) -> direct attach_surface (no restore_bookmark seek) -> play().
  ASSERT_TRUE(editor.suspend(SuspendLevel::light).ok());
  auto surf4 = std::make_shared<FaultSurface>();
  auto audio4 = std::make_shared<ControlledAudioOutput>();
  ASSERT_TRUE(editor.attach_surface(surf4, audio4).ok());
  ASSERT_TRUE(editor.player().play().ok());
  ASSERT_TRUE(wait_for_condition([&] {
    const auto s = editor.player().snapshot();
    return s.state == TransportState::playing && audio4->pulls() >= 2U && surf4->presented() >= 1U;
  }));

  ASSERT_TRUE(editor.player().pause().ok());
  ASSERT_TRUE(editor.release_resources().ok());
}
