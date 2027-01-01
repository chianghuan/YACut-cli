// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include "yacut/editor/player.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <thread>

#include "yacut/core/coroutine/detached.hpp"
#include "yacut/core/runtime/playback_clock.hpp"
#include "yacut/core/runtime/token_admission.hpp"
#include "yacut/core/runtime/token_pump.hpp"
#include "yacut/editor/editor_pipeline.hpp"
#include "yacut/editor/editor_runtime.hpp"
#include "yacut/hal/audio_output.hpp"
#include "yacut/hal/surface.hpp"

namespace yacut::editor::detail {

using Clock = std::chrono::steady_clock;
using core::ExecStatus;
using core::Status;
using core::VideoResult;
using core::VideoToken;

// 停播、自然结束与析构时的默认在途排空上限：只保护异常路径，不参与常规节拍。
inline constexpr std::chrono::milliseconds kDefaultDrainTimeout{2000};
// 暂停态定位的默认单帧刷新上限。
inline constexpr std::chrono::milliseconds kDefaultRefreshTimeout{2000};
inline constexpr std::size_t kAdmissionCapacity = 4;
// 持续严重过载时的保底刷新间隔（连续跳过达到该帧数后，下一帧关闭早停强制上屏，避免冻屏）。
inline constexpr std::size_t kMaxConsecutiveSkips = 4;
// 音频预渲染块长度：20ms @ 48kHz = 960 帧；开播预填 8 块 = 160ms（WASAPI 启动首填 40ms 后仍留 120ms 余量）。
inline constexpr std::int64_t kAudioBlockFrames = 960;
inline constexpr std::size_t kAudioPrerollBlocks = 8;
// 启用音频时驱动线程水位巡检的最大间隔（硬件回调严格无锁，不碰驱动锁）。
inline constexpr std::chrono::milliseconds kAudioPollInterval{10};

struct PlayerCommand {
  enum class Kind : std::uint8_t {
    play,
    pause,
    seek,
    begin_scrub,
    end_scrub,
    stop,
    set_loop,
    set_speed,
    rebuild,
    refresh_current_frame,
  };

  Kind kind = Kind::play;
  std::chrono::nanoseconds position{0};
  bool flag = false;
  double speed = 1.0;
  EditorContent content;
  core::EffectParamsVersion::Snapshot params;
  Status status{};
  std::mutex mutex;
  std::condition_variable signal;
  bool done = false;
};

struct ScrubSample {
  Clock::time_point at{};
  std::chrono::nanoseconds position{0};
};

struct ScrubStepInput {
  std::chrono::nanoseconds target{0};
  ScrubOptions options{};
  double ui_velocity = 0.0;
  std::chrono::nanoseconds ui_window_span{0};
  std::chrono::nanoseconds ui_window_dt{0};
};

// 合并队列与滑动窗口速度估算器（调用方需持有 ControlChannel::mutex）。
struct ScrubMailbox {
  bool pending = false;
  std::chrono::nanoseconds target{0};
  ScrubOptions options{};
  std::deque<ScrubSample> history;

  void record_sample(Clock::time_point sample_now, std::chrono::nanoseconds clamped,
                     ScrubOptions opts);
  std::optional<ScrubStepInput> take_pending() noexcept;
  std::optional<std::chrono::nanoseconds> take_pending_target_and_clear() noexcept;
  void clear() noexcept;
};

// 驱动线程控制通道：由 Impl 独占强引用，PlayerSession 仅持 weak_ptr。
// 当停机排空超时并将 Session 移交后台回收时，Impl 析构使 weak_ptr 失效，
// 仍在途的协程结束时不会触碰已销毁的驱动锁与命令队列。
struct ControlChannel {
  std::mutex mutex;
  std::condition_variable signal;
  std::deque<std::shared_ptr<PlayerCommand>> commands;
  std::thread::id driver_id{};
  bool quit = false;
  bool refill_requested = false;
  ScrubMailbox scrub;

  void request_refill() noexcept;
};

struct RefreshCompletion {
  std::mutex mutex;
  std::condition_variable signal;
  bool done = false;
  VideoResult result;
};

// 播放会话共享壳：承载所有会被在途无主协程访问的对象（图、时钟、状态原子量与在途计数）。
// 注意：本结构刻意不持有 EditorRuntime 与 VideoSurface 的 shared_ptr；这两者的所有权仅留在
// Impl（正常同步拆除路径）或独立收尸线程（超时兜底路径）中，从而保证 ThreadPoolExecutor
// 绝不会在自己的工作线程上析构（避免 worker.join() 自死锁）。
struct PlayerSession {
  PlayerSession(EditorRuntime& rt, hal::VideoSurface& surf, std::weak_ptr<ControlChannel> ctrl,
                std::shared_ptr<EditorPipeline> shared_pipeline);

  hal::VideoSurface* surface = nullptr;
  std::unique_ptr<hal::VideoSurface> surface_observer;
  std::atomic<core::ErrorCode> surface_runtime_error{core::ErrorCode::none};
  // Transport 内部持有 EpochSource（CancelView 指向其原子量），放进 PlayerSession
  // 确保超时转交后台回收时所有在途 token 的 CancelView 始终有效。
  core::Transport transport;
  // 统一自适应主时钟：有真实硬件音频回调时自动由声卡主时钟接管，断流/无音频无缝回落墙钟。
  core::PlaybackClock clock;
  std::shared_ptr<EditorPipeline> graph;
  std::weak_ptr<ControlChannel> control;

  struct PendingPrewarm {
    core::TokenContext ctx;
    std::chrono::nanoseconds playhead{0};
    int direction = 1;
    bool keyframe_scrub_mode = false;
    bool include_now_clips = false;
    double speed = 1.0;
  };

  // 单把会话互斥锁统一保护在途计数、预热合并槽与跳过/失败标志。
  std::mutex in_flight_mutex;
  std::condition_variable in_flight_cv;
  std::size_t consecutive_skipped = 0;
  bool failed = false;
  std::optional<PendingPrewarm> pending_prewarm;
  bool prewarm_running = false;
  std::size_t video_tokens_in_flight = 0;
  std::size_t refresh_in_flight = 0;
  std::size_t prewarm_in_flight = 0;
  bool audio_in_flight = false;

  std::size_t total_in_flight_locked() const noexcept;
  bool wait_all_drained(std::chrono::milliseconds timeout);
  void wait_all_drained_forever();
  void cancel_pending_prewarm() noexcept;
  bool enqueue_prewarm(PendingPrewarm next);
  std::optional<PendingPrewarm> take_next_prewarm() noexcept;
  bool consume_failed() noexcept;
  bool is_audio_in_flight() noexcept;
  bool should_force_present(std::size_t max_skips) noexcept;
  void reset_consecutive_skipped() noexcept;
  void record_surface_error(core::ErrorCode code) noexcept;
  core::ErrorCode consume_surface_error() noexcept;
  void clear_surface_error() noexcept;

  // 只能在 total_in_flight == 0 之后调用：先按模式拆管线或仅卸下预览汇点，再通知输出面解绑呈现资源。
  void teardown_after_drain(bool call_surface_detach,
                            bool preserve_shared_pipeline = false) noexcept;
};

enum class InFlightKind : std::uint8_t { video_token, refresh, audio_block, prewarm };

// 统一在途守卫：覆盖 run_token / run_refresh / run_audio_block / run_prewarm 四条无主协程路径。
// 在派发前同步构造递增计数，协程退出或析构时必然归还计数并唤醒排空等待者。
class InFlightGuard {
 public:
  InFlightGuard() noexcept = default;
  InFlightGuard(std::shared_ptr<PlayerSession> session, InFlightKind kind) noexcept;
  InFlightGuard(InFlightGuard&& other) noexcept;
  InFlightGuard& operator=(InFlightGuard&& other) noexcept;
  ~InFlightGuard();

  InFlightGuard(const InFlightGuard&) = delete;
  InFlightGuard& operator=(const InFlightGuard&) = delete;

  void release() noexcept;

 private:
  std::shared_ptr<PlayerSession> session_;
  InFlightKind kind_ = InFlightKind::video_token;
};

struct OrphanedSession {
  // 析构顺序要求：session 先于 surface_owner 与 runtime 拆除释放。
  std::shared_ptr<EditorRuntime> runtime;
  std::shared_ptr<hal::VideoSurface> surface_owner;
  bool owns_surface = false;
  bool preserve_shared_pipeline = false;
  std::shared_ptr<PlayerSession> session;
};

// 极端驱动/内核卡死兜底：独立于线程池的后台回收线程，等在途协程真正归零后按序拆除图、
// 输出面与运行时；正常路径不会创建任何收尸线程。
void retire_orphaned_session(OrphanedSession orphan);

core::Task<void> run_prewarm_loop(std::shared_ptr<PlayerSession> session, InFlightGuard guard);
core::Task<void> run_token(std::shared_ptr<PlayerSession> session, InFlightGuard guard,
                           VideoToken token, core::TokenAdmission::Slot slot);
core::Task<void> run_refresh(std::shared_ptr<PlayerSession> session, InFlightGuard guard,
                             VideoToken token, std::shared_ptr<RefreshCompletion> completion);
core::Task<void> run_audio_block(std::shared_ptr<PlayerSession> session, InFlightGuard guard,
                                 core::AudioRequest request);

// 播放器对外只读快照、主音量/静音/循环开关及进度回调的线程安全封装。
class PublishedState {
 public:
  struct MixParams {
    float volume = 1.0F;
    bool muted = false;
  };

  void set_duration(std::chrono::nanoseconds dur) noexcept;
  void update_duration_only(std::chrono::nanoseconds dur) noexcept;
  void set_volume(float volume) noexcept;
  void set_mute(bool mute) noexcept;
  MixParams mix_params() const noexcept;
  void set_loop(bool enabled) noexcept;
  bool loop_enabled() const noexcept;
  void set_silent_audio_fallback(bool enabled) noexcept;
  bool silent_audio_fallback() const noexcept;
  std::chrono::nanoseconds duration() const noexcept;
  core::TransportSnapshot snapshot() const;
  void set_progress_callback(YACutPlayer::ProgressCallback callback);
  void publish_and_notify(const core::TransportSnapshot& state);
  void set_runtime_event_callback(RuntimeEventCallback callback);
  void notify_runtime_event(const RuntimeEvent& event);

 private:
  mutable std::mutex mutex_;
  float master_volume_ = 1.0F;
  bool master_muted_ = false;
  bool loop_ = false;
  bool silent_audio_fallback_ = false;
  std::int64_t duration_ns_ = 0;
  core::TransportSnapshot published_;
  YACutPlayer::ProgressCallback progress_callback_;
  RuntimeEventCallback runtime_event_callback_;
  core::TransportSnapshot last_progress_{};
  bool has_last_progress_ = false;
};

// 实时音频输出设备与预渲染游标状态（由 Impl 按值持有）。
struct AudioOutputState {
  std::shared_ptr<hal::IAudioOutput> owner;
  hal::IAudioOutput* device = nullptr;
  bool allow_silent_fallback = true;
  bool device_open = false;
  bool started = false;
  std::uint32_t channels = 0;
  std::atomic<bool> eos{false};
  std::atomic<std::uint64_t> callback_ticks{0};
  std::uint64_t fallback_tick_snapshot = 0;
  bool in_runtime_fallback = false;
  std::int64_t next_sample = 0;

  void stop_output() noexcept;
  void close_device() noexcept;
  void release_device() noexcept;
};

}  // namespace yacut::editor::detail

namespace yacut::editor {

class YACutPlayer::Impl {
 public:
  Impl(std::shared_ptr<EditorRuntime> runtime, std::shared_ptr<hal::VideoSurface> surface,
       EditorContent content, std::shared_ptr<EditorPipeline> shared_pipeline,
       std::shared_ptr<hal::IAudioOutput> audio_output,
       std::chrono::milliseconds drain_timeout, std::chrono::milliseconds refresh_timeout,
       bool direct_gpu_passthrough, bool allow_silent_audio_fallback);
  ~Impl();

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;

  core::Status initialize();

  static void dispatch_prewarm_on(const std::shared_ptr<detail::PlayerSession>& session,
                                  const std::shared_ptr<EditorRuntime>& runtime,
                                  std::chrono::nanoseconds playhead, int direction,
                                  bool keyframe_scrub_mode, bool include_now_clips,
                                  double speed = 1.0);
  void dispatch_prewarm(std::chrono::nanoseconds playhead, int direction,
                        bool keyframe_scrub_mode, bool include_now_clips, double speed = 1.0);

  void start();
  core::Status prepare(PrepareOptions options);

  core::Status play();
  core::Status pause();
  core::Status stop();
  core::Status set_loop(bool enabled);
  core::Status set_speed(double speed);
  core::Status seek(std::chrono::nanoseconds position);
  core::Status begin_scrub();
  core::Status scrub_to(std::chrono::nanoseconds position, ScrubOptions options);
  core::Status end_scrub(std::optional<std::chrono::nanoseconds> final_position);
  core::Status rebuild(EditorContent content, core::EffectParamsVersion::Snapshot params = {});
  core::Status refresh_current_frame();

  core::Status set_volume(float volume) noexcept;
  core::Status set_mute(bool mute) noexcept;
  void set_progress_callback(YACutPlayer::ProgressCallback callback);
  void set_runtime_event_callback(RuntimeEventCallback callback);
  bool paused_by_runtime_error() const noexcept;
  core::TransportSnapshot snapshot() const;
  bool loop_enabled() const noexcept;
  std::chrono::nanoseconds duration() const noexcept;
  bool silent_audio_fallback() const noexcept;
  core::Status shutdown(bool preserve_shared_pipeline = false);

 private:
  core::Status attach_video_preview_sink();

  // ---- 音频预渲染与设备控制（player_audio.cpp） ------------------------
  core::Status open_audio_output();
  static void audio_fill_callback(void* user, std::span<float> interleaved_out) noexcept;
  bool audio_enabled() const noexcept;
  void stop_audio_output() noexcept;
  core::AudioRequest build_audio_request(AudioPipeline& audio, std::int64_t start_sample,
                                         std::int64_t frames,
                                         const core::TransportSnapshot& state) const;
  void start_audio_output_or_fallback(const core::TransportSnapshot& state,
                                      detail::Clock::time_point start_at,
                                      std::uint32_t sample_rate);
  void preroll_and_start_audio(const core::TransportSnapshot& state);
  void pump_audio_async(const core::TransportSnapshot& state);
  void check_audio_clock_fallback();

  // ---- 运行时故障观测与事件上报 ----------------------------------------
  core::ErrorCode consume_runtime_error() noexcept;
  void clear_runtime_errors() noexcept;
  void emit_runtime_event(const RuntimeEvent& event);
  void emit_runtime_event_for_error(core::ErrorCode code);
  void pause_on_runtime_error();

  // ---- 跨线程命令入口 --------------------------------------------------
  core::Status submit(detail::PlayerCommand::Kind kind, std::chrono::nanoseconds position = {},
                      bool flag = false, EditorContent content = {},
                      core::EffectParamsVersion::Snapshot params = {}, double speed = 1.0);

  // ---- 驱动线程（视频空槽驱动 + 音频水位驱动） ---------------------------
  struct DriverWork {
    enum class Kind : std::uint8_t { quit, command, scrub, tick };

    Kind kind = Kind::tick;
    std::shared_ptr<detail::PlayerCommand> command;
    detail::ScrubStepInput scrub;
  };

  DriverWork wait_next_driver_work();
  void run();
  void execute(detail::PlayerCommand& command);
  void pump_video_slots();
  std::chrono::nanoseconds compute_next_tick_wake(const core::TransportSnapshot& state) const;
  void tick();

  bool abort_and_drain(bool permanent);

  // ---- 拖动（player_scrub.cpp） ----------------------------------------
  void clear_scrub_state() noexcept;
  core::Status do_begin_scrub();
  core::Status do_scrub_step(const detail::ScrubStepInput& step);
  core::Status do_end_scrub(bool has_final_position, std::chrono::nanoseconds final_position);

  // ---- 会话 ------------------------------------------------------------
  core::Status do_play();
  core::Status do_pause();
  core::Status do_seek(std::chrono::nanoseconds position);
  core::Status do_set_speed(double speed);
  core::Status rewind_and_sync_to_zero();
  core::Status do_stop();
  core::Status do_rebuild(EditorContent content, core::EffectParamsVersion::Snapshot params);
  core::Status do_refresh_current_frame();
  void start_session(std::uint64_t start_index, const core::TransportSnapshot& state,
                     detail::Clock::time_point now);
  void finish_session(bool resume_loop, bool from_failure);

  // ---- 视频帧发放与执行 ------------------------------------------------
  void issue(core::VideoToken token, core::TokenAdmission::Slot slot);
  core::Status refresh_frame(const core::TransportSnapshot& state, std::chrono::nanoseconds target,
                             core::ScrubHint scrub_hint = {});

  // ---- 工具 ------------------------------------------------------------
  void sync_clock(const core::TransportSnapshot& state,
                  detail::Clock::time_point at = detail::Clock::now(),
                  bool audio_expected = false);
  void notify_sink_clock_changed() noexcept;
  core::Status sync_epoch(std::uint64_t epoch, std::chrono::nanoseconds target);
  core::Status sync_clock_and_drain(const core::TransportSnapshot& state,
                                    detail::Clock::time_point at = detail::Clock::now());
  core::Status drain_and_sync_epoch(const core::TransportSnapshot& state,
                                    std::chrono::nanoseconds landing,
                                    detail::Clock::time_point at = detail::Clock::now());
  std::chrono::nanoseconds effective_playhead(const core::TransportSnapshot& state) const noexcept;
  std::uint64_t frame_index(std::chrono::nanoseconds timeline_ts) const;
  std::uint64_t next_frame_index(std::chrono::nanoseconds timeline_ts) const;
  std::uint64_t playback_index(std::chrono::nanoseconds position) const;
  void publish();

  std::shared_ptr<EditorRuntime> runtime_;
  std::shared_ptr<hal::VideoSurface> surface_owner_;
  detail::AudioOutputState audio_;
  bool direct_gpu_passthrough_ = true;

  std::chrono::milliseconds drain_timeout_{detail::kDefaultDrainTimeout};
  std::chrono::milliseconds refresh_timeout_{detail::kDefaultRefreshTimeout};
  std::atomic<bool> shut_down_{false};
  core::Status shutdown_status_{};

  EditorContent content_;
  std::shared_ptr<detail::ControlChannel> control_;
  std::shared_ptr<detail::PlayerSession> session_;
  core::TokenAdmission admission_;
  core::Transport& transport_;
  core::TokenPump pump_;

  std::thread driver_;
  bool playing_ = false;
  bool scrubbing_ = false;
  std::chrono::nanoseconds last_scrub_target_{0};
  bool has_suspended_session_ = false;
  detail::Clock::time_point next_tick_{};
  std::chrono::nanoseconds normal_drop_threshold_{0};
  std::atomic<bool> paused_by_runtime_error_{false};
  detail::PublishedState published_state_;
};

}  // namespace yacut::editor
