// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/player.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include "yacut/core/coroutine/detached.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/debug_trace.hpp"
#include "yacut/core/runtime/playback_clock.hpp"
#include "yacut/core/runtime/token_admission.hpp"
#include "yacut/core/runtime/token_pump.hpp"
#include "yacut/editor/editor_runtime.hpp"
#include "yacut/editor/editor_pipeline.hpp"
#include "yacut/hal/surface.hpp"
#include "yacut/hal/audio_output.hpp"

namespace yacut::editor {
namespace {

using Clock = std::chrono::steady_clock;
using core::ExecStatus;
using core::Status;
using core::VideoResult;
using core::VideoToken;

// 停播、自然结束与析构时的默认在途排空上限：只保护异常路径，不参与常规节拍。
constexpr std::chrono::milliseconds kDefaultDrainTimeout{2000};
// 暂停态定位的默认单帧刷新上限。
constexpr std::chrono::milliseconds kDefaultRefreshTimeout{2000};
constexpr std::size_t kAdmissionCapacity = 4;
// 持续严重过载时的保底刷新间隔（连续跳过达到该帧数后，下一帧关闭早停强制上屏，避免冻屏）。
constexpr std::size_t kMaxConsecutiveSkips = 4;
// 音频预渲染块长度：20ms @ 48kHz = 960 帧；开播预填 8 块 = 160ms（WASAPI 启动首填 40ms 后仍留 120ms 余量）。
constexpr std::int64_t kAudioBlockFrames = 960;
constexpr std::size_t kAudioPrerollBlocks = 8;
// 启用音频时驱动线程水位巡检的最大间隔（硬件回调严格无锁，不碰驱动锁）。
constexpr std::chrono::milliseconds kAudioPollInterval{10};

struct PlayerCommand {
  enum class Kind : std::uint8_t {
    play,
    pause,
    seek,
    begin_scrub,
    end_scrub,
    stop,
    set_loop,
    rebuild,
    refresh_current_frame,
  };

  Kind kind = Kind::play;
  std::chrono::nanoseconds position{0};
  bool flag = false;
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
                     ScrubOptions opts) {
    pending = true;
    target = clamped;
    options = opts;
    history.push_back(ScrubSample{sample_now, clamped});
    // 保留最近 ~150ms 的真实 UI 采样窗口，用于独立于解码耗时稳定估算拖动速度。
    while (history.size() > 2 &&
           (sample_now - history[1].at) > std::chrono::milliseconds(150)) {
      history.pop_front();
    }
    if (history.size() > 64) {
      history.pop_front();
    }
  }

  std::optional<ScrubStepInput> take_pending() noexcept {
    if (!pending) {
      return std::nullopt;
    }
    ScrubStepInput step;
    step.target = target;
    step.options = options;
    if (history.size() >= 2) {
      const ScrubSample& first = history.front();
      const ScrubSample& last = history.back();
      step.ui_window_dt =
          std::chrono::duration_cast<std::chrono::nanoseconds>(last.at - first.at);
      step.ui_window_span = last.position >= first.position ? (last.position - first.position)
                                                            : (first.position - last.position);
      if (step.ui_window_dt >= std::chrono::milliseconds(40)) {
        step.ui_velocity = static_cast<double>(step.ui_window_span.count()) /
                           static_cast<double>(step.ui_window_dt.count());
      }
    }
    pending = false;
    return step;
  }

  std::optional<std::chrono::nanoseconds> take_pending_target_and_clear() noexcept {
    std::optional<std::chrono::nanoseconds> result;
    if (pending) {
      result = target;
      pending = false;
    }
    history.clear();
    return result;
  }

  void clear() noexcept {
    pending = false;
    history.clear();
  }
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

  void request_refill() noexcept {
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (quit) {
        return;
      }
      refill_requested = true;
    }
    signal.notify_all();
  }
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
                std::shared_ptr<EditorPipeline> shared_pipeline)
      : surface(&surf),
        transport(rt.control),
        graph(std::move(shared_pipeline)),
        control(std::move(ctrl)) {}

  hal::VideoSurface* surface = nullptr;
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

  std::size_t total_in_flight_locked() const noexcept {
    return video_tokens_in_flight + refresh_in_flight + prewarm_in_flight +
           (audio_in_flight ? 1U : 0U);
  }

  bool wait_all_drained(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(in_flight_mutex);
    return in_flight_cv.wait_for(lock, timeout,
                                 [this] { return total_in_flight_locked() == 0; });
  }

  void wait_all_drained_forever() {
    std::unique_lock<std::mutex> lock(in_flight_mutex);
    in_flight_cv.wait(lock, [this] { return total_in_flight_locked() == 0; });
  }

  void cancel_pending_prewarm() noexcept {
    std::lock_guard<std::mutex> lock(in_flight_mutex);
    pending_prewarm.reset();
  }

  bool enqueue_prewarm(PendingPrewarm next) {
    std::lock_guard<std::mutex> lock(in_flight_mutex);
    const bool prev_include_now =
        pending_prewarm.has_value() && pending_prewarm->include_now_clips;
    next.include_now_clips = next.include_now_clips || prev_include_now;
    pending_prewarm = std::move(next);
    if (!prewarm_running) {
      prewarm_running = true;
      return true;
    }
    return false;
  }

  std::optional<PendingPrewarm> take_next_prewarm() noexcept {
    std::lock_guard<std::mutex> lock(in_flight_mutex);
    if (!pending_prewarm.has_value()) {
      prewarm_running = false;
      return std::nullopt;
    }
    std::optional<PendingPrewarm> next = std::move(pending_prewarm);
    pending_prewarm.reset();
    return next;
  }

  bool consume_failed() noexcept {
    std::lock_guard<std::mutex> lock(in_flight_mutex);
    return std::exchange(failed, false);
  }

  bool is_audio_in_flight() noexcept {
    std::lock_guard<std::mutex> lock(in_flight_mutex);
    return audio_in_flight;
  }

  bool should_force_present(std::size_t max_skips) noexcept {
    std::lock_guard<std::mutex> lock(in_flight_mutex);
    return consecutive_skipped >= max_skips;
  }

  void reset_consecutive_skipped() noexcept {
    std::lock_guard<std::mutex> lock(in_flight_mutex);
    consecutive_skipped = 0;
  }

  // 只能在 total_in_flight == 0 之后调用：先按模式拆管线或仅卸下预览汇点，再通知输出面解绑呈现资源。
  void teardown_after_drain(bool call_surface_detach,
                            bool preserve_shared_pipeline = false) noexcept {
    if (graph != nullptr) {
      if (preserve_shared_pipeline) {
        graph->video().detach_sink();
        if (graph->audio() != nullptr) {
          graph->audio()->detach_sink();
        }
      } else {
        graph->shutdown();
      }
      graph.reset();
    }
    if (call_surface_detach && surface != nullptr) {
      surface->detach_renderer();
    }
    surface = nullptr;
  }
};

enum class InFlightKind : std::uint8_t { video_token, refresh, audio_block, prewarm };

// 统一在途守卫：覆盖 run_token / run_refresh / run_audio_block / run_prewarm 四条无主协程路径。
// 在派发前同步构造递增计数，协程退出或析构时必然归还计数并唤醒排空等待者。
class InFlightGuard {
 public:
  InFlightGuard() noexcept = default;

  InFlightGuard(std::shared_ptr<PlayerSession> session, InFlightKind kind) noexcept
      : session_(std::move(session)), kind_(kind) {
    if (!session_) {
      return;
    }
    std::lock_guard<std::mutex> lock(session_->in_flight_mutex);
    switch (kind_) {
      case InFlightKind::video_token:
        ++session_->video_tokens_in_flight;
        break;
      case InFlightKind::refresh:
        ++session_->refresh_in_flight;
        break;
      case InFlightKind::audio_block:
        session_->audio_in_flight = true;
        break;
      case InFlightKind::prewarm:
        ++session_->prewarm_in_flight;
        break;
    }
  }

  InFlightGuard(InFlightGuard&& other) noexcept
      : session_(std::move(other.session_)), kind_(other.kind_) {}

  InFlightGuard& operator=(InFlightGuard&& other) noexcept {
    if (this != &other) {
      release();
      session_ = std::move(other.session_);
      kind_ = other.kind_;
    }
    return *this;
  }

  ~InFlightGuard() { release(); }

  InFlightGuard(const InFlightGuard&) = delete;
  InFlightGuard& operator=(const InFlightGuard&) = delete;

  void release() noexcept {
    if (!session_) {
      return;
    }
    // 持有局部强引用直至解锁并通知完成，保证 in_flight_mutex / in_flight_cv 全程存活。
    std::shared_ptr<PlayerSession> session = std::move(session_);
    {
      std::lock_guard<std::mutex> lock(session->in_flight_mutex);
      switch (kind_) {
        case InFlightKind::video_token:
          if (session->video_tokens_in_flight > 0) {
            --session->video_tokens_in_flight;
          }
          break;
        case InFlightKind::refresh:
          if (session->refresh_in_flight > 0) {
            --session->refresh_in_flight;
          }
          break;
        case InFlightKind::audio_block:
          session->audio_in_flight = false;
          break;
        case InFlightKind::prewarm:
          if (session->prewarm_in_flight > 0) {
            --session->prewarm_in_flight;
          }
          break;
      }
    }
    session->in_flight_cv.notify_all();
  }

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
void retire_orphaned_session(OrphanedSession orphan) {
  std::thread([state = std::move(orphan)]() mutable {
    if (state.session) {
      state.session->wait_all_drained_forever();
      state.session->teardown_after_drain(state.owns_surface, state.preserve_shared_pipeline);
      state.session.reset();
    }
    state.surface_owner.reset();
    state.runtime.reset();
  }).detach();
}

core::Task<void> run_prewarm_loop(std::shared_ptr<PlayerSession> session, InFlightGuard guard) {
  for (;;) {
    std::optional<PlayerSession::PendingPrewarm> next = session->take_next_prewarm();
    if (!next.has_value()) {
      break;
    }
    if (next->ctx.cancelled() || session->graph == nullptr) {
      continue;
    }
    static_cast<void>(co_await session->graph->video().prewarm_async(
        next->ctx, next->playhead, next->direction, next->keyframe_scrub_mode,
        next->include_now_clips, next->speed));
  }
  session.reset();
  guard.release();
  co_return;
}

core::Task<void> run_token(std::shared_ptr<PlayerSession> session, InFlightGuard guard,
                           VideoToken token, core::TokenAdmission::Slot slot) {
  VideoResult result = co_await session->graph->video().execute(token);
  slot.release();

  if (result.status == ExecStatus::ok || result.status == ExecStatus::skipped ||
      result.status == ExecStatus::failed) {
    std::lock_guard<std::mutex> lock(session->in_flight_mutex);
    if (result.status == ExecStatus::ok) {
      session->consecutive_skipped = 0;
    } else if (result.status == ExecStatus::skipped) {
      ++session->consecutive_skipped;
    } else if (result.status == ExecStatus::failed) {
      session->failed = true;
    }
  }

  std::shared_ptr<ControlChannel> ctrl = session->control.lock();
  session.reset();
  guard.release();
  if (ctrl) {
    ctrl->request_refill();
  }
  co_return;
}

core::Task<void> run_refresh(std::shared_ptr<PlayerSession> session, InFlightGuard guard,
                             VideoToken token, std::shared_ptr<RefreshCompletion> completion) {
  VideoResult result = co_await session->graph->video().execute(token);
  {
    std::lock_guard<std::mutex> lock(completion->mutex);
    completion->result = std::move(result);
    completion->done = true;
  }
  completion->signal.notify_all();
  session.reset();
  guard.release();
  co_return;
}

core::Task<void> run_audio_block(std::shared_ptr<PlayerSession> session, InFlightGuard guard,
                                 core::AudioRequest request) {
  // 实时预览中音频块异常不终止整体播放（由 AudioTrackStage 降级静音或由 PlaybackClock 平滑切回墙钟）。
  // request 由本协程按值持有且此后不再使用，move 交给管线，避免整包 AudioRequest 拷贝。
  const core::AudioResult result = co_await session->graph->audio()->execute(std::move(request));
  std::shared_ptr<ControlChannel> ctrl = session->control.lock();
  session.reset();
  guard.release();
  // 写完一块后立刻触发下一轮水位检查，尽快把 SPSC 环缓填满到目标水位。
  if (result.status == ExecStatus::ok && ctrl) {
    ctrl->request_refill();
  }
  co_return;
}

// 播放器对外只读快照、主音量/静音/循环开关及进度回调的线程安全封装。
class PublishedState {
 public:
  struct MixParams {
    float volume = 1.0F;
    bool muted = false;
  };

  void set_duration(std::chrono::nanoseconds dur) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    duration_ns_ = dur.count();
    published_.duration = dur;
  }

  void update_duration_only(std::chrono::nanoseconds dur) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    duration_ns_ = dur.count();
  }

  void set_volume(float volume) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    master_volume_ = volume < 0.0F ? 0.0F : volume;
  }

  void set_mute(bool mute) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    master_muted_ = mute;
  }

  MixParams mix_params() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return MixParams{master_volume_, master_muted_};
  }

  void set_loop(bool enabled) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    loop_ = enabled;
  }

  bool loop_enabled() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return loop_;
  }

  void set_silent_audio_fallback(bool enabled) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    silent_audio_fallback_ = enabled;
  }

  bool silent_audio_fallback() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return silent_audio_fallback_;
  }

  std::chrono::nanoseconds duration() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::chrono::nanoseconds{duration_ns_};
  }

  core::TransportSnapshot snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return published_;
  }

  void set_progress_callback(YACutPlayer::ProgressCallback callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    progress_callback_ = std::move(callback);
    has_last_progress_ = false;
  }

  void publish_and_notify(const core::TransportSnapshot& state) {
    YACutPlayer::ProgressCallback callback;
    bool should_notify = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      published_ = state;
      if (progress_callback_) {
        const bool changed = !has_last_progress_ ||
                             last_progress_.playhead != state.playhead ||
                             last_progress_.duration != state.duration ||
                             last_progress_.state != state.state;
        if (changed) {
          last_progress_ = state;
          has_last_progress_ = true;
          callback = progress_callback_;
          should_notify = true;
        }
      }
    }
    if (should_notify && callback) {
      callback(state);
    }
  }

 private:
  mutable std::mutex mutex_;
  float master_volume_ = 1.0F;
  bool master_muted_ = false;
  bool loop_ = false;
  bool silent_audio_fallback_ = false;
  std::int64_t duration_ns_ = 0;
  core::TransportSnapshot published_;
  YACutPlayer::ProgressCallback progress_callback_;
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
  std::int64_t next_sample = 0;

  void stop_output() noexcept {
    eos.store(false, std::memory_order_release);
    if (started && device != nullptr) {
      device->stop();
      started = false;
    }
  }

  void close_device() noexcept {
    if (device_open && device != nullptr) {
      device->close();
      device_open = false;
    }
  }

  void release_device() noexcept {
    owner.reset();
    device = nullptr;
    device_open = false;
    channels = 0;
  }
};

}  // namespace

class YACutPlayer::Impl {
 public:
  Impl(std::shared_ptr<EditorRuntime> runtime, std::shared_ptr<hal::VideoSurface> surface,
       EditorContent content, std::shared_ptr<EditorPipeline> shared_pipeline,
       std::shared_ptr<hal::IAudioOutput> audio_output,
       std::chrono::milliseconds drain_timeout, std::chrono::milliseconds refresh_timeout,
       bool direct_gpu_passthrough, bool allow_silent_audio_fallback)
      : runtime_(std::move(runtime)),
        surface_owner_(std::move(surface)),
        direct_gpu_passthrough_(direct_gpu_passthrough),
        drain_timeout_(drain_timeout.count() > 0 ? drain_timeout : kDefaultDrainTimeout),
        refresh_timeout_(refresh_timeout.count() > 0 ? refresh_timeout : kDefaultRefreshTimeout),
        content_(std::move(content)),
        control_(std::make_shared<ControlChannel>()),
        session_(std::make_shared<PlayerSession>(*runtime_, *surface_owner_, control_,
                                                 std::move(shared_pipeline))),
        admission_(kAdmissionCapacity),
        transport_(session_->transport),
        pump_(admission_, runtime_->fps,
              [this](VideoToken token, core::TokenAdmission::Slot slot) {
                issue(std::move(token), std::move(slot));
              }) {
    audio_.owner = std::move(audio_output);
    audio_.device = audio_.owner.get();
    audio_.allow_silent_fallback = allow_silent_audio_fallback;
    published_state_.set_duration(content_.duration);
    // 严重迟到早停阈值：超过 2 帧间隔时后半段 Stage（色转/上传/合成）与预览汇点短路跳过。
    normal_drop_threshold_ = runtime_->fps.frame_interval() * 2;
  }

  ~Impl() { static_cast<void>(shutdown(false)); }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;

  Status initialize() {
    if (const Status video_ok = attach_video_preview_sink(); !video_ok.ok()) {
      return video_ok;
    }
    if (audio_.device != nullptr && session_->graph->audio() != nullptr) {
      if (const Status a_sink = session_->graph->audio()->attach_realtime_sink(); !a_sink.ok()) {
        return a_sink;
      }
    }
    const VideoCompileResult result = session_->graph->compile(content_);
    if (!result.ok()) {
      return core::ErrorCode::invalid_argument;
    }
    if (const Status audio_ok = open_audio_output(); !audio_ok.ok()) {
      return audio_ok;
    }
    const core::TransportSnapshot state = core::sync_wait(transport_.snapshot());
    sync_clock(state);
    // 复用既有热管线切回预览时，用 barrier 复位 Reader/Decoder 状态并解除此前可能的打断标志。
    static_cast<void>(sync_epoch(state.epoch, state.playhead));
    publish();
    return {};
  }

  static void dispatch_prewarm_on(const std::shared_ptr<PlayerSession>& session,
                                  const std::shared_ptr<EditorRuntime>& runtime,
                                  std::chrono::nanoseconds playhead, int direction,
                                  bool keyframe_scrub_mode, bool include_now_clips,
                                  double speed = 1.0) {
    if (!session || !session->graph || !runtime) {
      return;
    }
    if (!session->graph->video().should_dispatch_prewarm(playhead, direction, keyframe_scrub_mode,
                                                         include_now_clips, speed)) {
      return;
    }
    core::TokenContext ctx;
    ctx.epoch = session->transport.epoch();
    ctx.cancel = session->transport.cancel_view();
    if (ctx.cancelled()) {
      return;
    }
    const bool need_spawn = session->enqueue_prewarm(PlayerSession::PendingPrewarm{
        ctx, playhead, direction, keyframe_scrub_mode, include_now_clips, speed});
    if (need_spawn) {
      InFlightGuard guard(session, InFlightKind::prewarm);
      core::dispatch_on(runtime->prewarm, run_prewarm_loop(session, std::move(guard)));
    }
  }

  void dispatch_prewarm(std::chrono::nanoseconds playhead, int direction,
                        bool keyframe_scrub_mode, bool include_now_clips, double speed = 1.0) {
    dispatch_prewarm_on(session_, runtime_, playhead, direction, keyframe_scrub_mode,
                        include_now_clips, speed);
  }

  void start() {
    driver_ = std::thread([this] { run(); });
    {
      std::lock_guard<std::mutex> lock(control_->mutex);
      control_->driver_id = driver_.get_id();
    }
    // 激活播放器即自动向 runtime_->prewarm Strand 异步投递首拍预热（不阻塞主线程，受 Epoch 治理）。
    dispatch_prewarm(snapshot().playhead, /*direction=*/1, /*keyframe_scrub_mode=*/false,
                     /*include_now_clips=*/true);
  }

  Status prepare(PrepareOptions options) {
    std::shared_ptr<PlayerSession> session;
    std::shared_ptr<EditorRuntime> runtime;
    InFlightGuard guard;
    {
      std::lock_guard<std::mutex> lock(control_->mutex);
      if (control_->quit || shut_down_.load(std::memory_order_acquire) || !session_ ||
          !session_->graph || !runtime_) {
        return core::ErrorCode::not_ready;
      }
      session = session_;
      runtime = runtime_;
      guard = InFlightGuard(session, InFlightKind::prewarm);
    }
    const std::chrono::nanoseconds dur = duration();
    const core::TransportSnapshot snap = snapshot();
    std::chrono::nanoseconds target = options.position.value_or(snap.playhead);
    if (target < std::chrono::nanoseconds::zero()) {
      target = std::chrono::nanoseconds::zero();
    } else if (dur > std::chrono::nanoseconds::zero() && target > dur) {
      target = dur;
    }
    if (!options.wait_ready) {
      dispatch_prewarm_on(session, runtime, target, /*direction=*/1,
                          /*keyframe_scrub_mode=*/false, /*include_now_clips=*/true, snap.speed);
      return {};
    }
    core::TokenContext ctx;
    ctx.epoch = session->transport.epoch();
    ctx.cancel = session->transport.cancel_view();
    return core::sync_wait(session->graph->video().prewarm_async(
        ctx, target, /*direction=*/1, /*keyframe_scrub_mode=*/false, /*include_now_clips=*/true,
        snap.speed));
  }

  Status play() { return submit(PlayerCommand::Kind::play); }
  Status pause() { return submit(PlayerCommand::Kind::pause); }
  Status stop() { return submit(PlayerCommand::Kind::stop); }
  Status set_loop(bool enabled) { return submit(PlayerCommand::Kind::set_loop, {}, enabled); }

  Status seek(std::chrono::nanoseconds position) {
    return submit(PlayerCommand::Kind::seek, position);
  }

  Status begin_scrub() { return submit(PlayerCommand::Kind::begin_scrub); }

  Status scrub_to(std::chrono::nanoseconds position, ScrubOptions options) {
    const std::chrono::nanoseconds dur = duration();
    if (dur <= std::chrono::nanoseconds::zero()) {
      return core::ErrorCode::not_ready;
    }
    const std::chrono::nanoseconds clamped =
        std::clamp(position, std::chrono::nanoseconds::zero(), dur);
    {
      std::lock_guard<std::mutex> lock(control_->mutex);
      if (control_->quit) {
        return core::ErrorCode::shutting_down;
      }
      const Clock::time_point sample_now = Clock::now();
      control_->scrub.record_sample(sample_now, clamped, options);
      if (core::trace_scrub_enabled()) {
        std::fprintf(stderr, "[scrub-to] t=%.1f pos=%.3f\n", core::trace_elapsed_ms(),
                     static_cast<double>(clamped.count()) / 1e9);
      }
    }
    control_->signal.notify_all();
    return {};
  }

  Status end_scrub(std::optional<std::chrono::nanoseconds> final_position) {
    return submit(PlayerCommand::Kind::end_scrub,
                  final_position.value_or(std::chrono::nanoseconds::zero()),
                  final_position.has_value());
  }

  Status rebuild(EditorContent content, core::EffectParamsVersion::Snapshot params = {}) {
    return submit(PlayerCommand::Kind::rebuild, {}, false, std::move(content), std::move(params));
  }

  Status refresh_current_frame() {
    return submit(PlayerCommand::Kind::refresh_current_frame, {}, false);
  }

  Status set_volume(float volume) noexcept {
    published_state_.set_volume(volume);
    return {};
  }

  Status set_mute(bool mute) noexcept {
    published_state_.set_mute(mute);
    return {};
  }

  void set_progress_callback(YACutPlayer::ProgressCallback callback) {
    published_state_.set_progress_callback(std::move(callback));
  }

  core::TransportSnapshot snapshot() const { return published_state_.snapshot(); }

  bool loop_enabled() const noexcept { return published_state_.loop_enabled(); }

  std::chrono::nanoseconds duration() const noexcept { return published_state_.duration(); }

  bool silent_audio_fallback() const noexcept { return published_state_.silent_audio_fallback(); }

  Status shutdown(bool preserve_shared_pipeline = false) {
    {
      std::lock_guard<std::mutex> lock(control_->mutex);
      if (std::this_thread::get_id() == control_->driver_id) {
        return core::ErrorCode::invalid_argument;
      }
    }
    if (shut_down_.exchange(true, std::memory_order_acq_rel)) {
      return shutdown_status_;
    }

    {
      std::lock_guard<std::mutex> lock(control_->mutex);
      control_->quit = true;
      for (const std::shared_ptr<PlayerCommand>& pending : control_->commands) {
        {
          std::lock_guard<std::mutex> pending_lock(pending->mutex);
          pending->status = core::ErrorCode::shutting_down;
          pending->done = true;
        }
        pending->signal.notify_all();
      }
      control_->commands.clear();
    }
    control_->signal.notify_all();
    if (driver_.joinable()) {
      driver_.join();
    }

    // 停机排空顺序：
    // 1. 停音频设备硬件回调并关闭音频设备（音频协程不碰 audio_.device，停回调后关闭安全）；
    // 2. 停泵 -> 递增代次触发 CancelView -> 全链路主动打断（汇点/视频Reader/预取器/音频Reader）；
    // 3. 关准入并等待所有在途协程（run_token / run_refresh / run_audio_block）归零；
    // 4. 归零则同步拆管线/卸汇点并回调 detach_renderer；极端超时则移交独立后台收尸线程，严禁强拆 UAF。
    audio_.stop_output();
    audio_.close_device();

    pump_.stop();
    const core::TransportSnapshot stopped = core::sync_wait(transport_.stop(admission_));
    sync_clock(stopped);
    if (session_) {
      session_->cancel_pending_prewarm();
      if (session_->graph != nullptr) {
        session_->graph->abort_in_flight(/*permanent=*/true);
      }
    }
    admission_.close();

    const bool drained = session_ ? session_->wait_all_drained(drain_timeout_) : true;
    if (drained) {
      static_cast<void>(admission_.wait_for_drain(drain_timeout_));
      if (session_) {
        session_->teardown_after_drain(/*call_surface_detach=*/true, preserve_shared_pipeline);
        session_.reset();
      }
      surface_owner_.reset();
      audio_.release_device();
      runtime_.reset();
      shutdown_status_ = {};
      return shutdown_status_;
    }

    OrphanedSession orphan;
    orphan.runtime = std::move(runtime_);
    orphan.surface_owner = std::move(surface_owner_);
    orphan.owns_surface = orphan.surface_owner != nullptr;
    orphan.preserve_shared_pipeline = preserve_shared_pipeline;
    orphan.session = std::move(session_);
    if (!orphan.owns_surface && orphan.session) {
      // 非托管裸引用 Surface：detach 返回后宿主可能销毁它，后台线程不再回调 detach_renderer。
      orphan.session->surface = nullptr;
    }
    audio_.release_device();
    retire_orphaned_session(std::move(orphan));

    shutdown_status_ = core::ErrorCode::timeout;
    return shutdown_status_;
  }

 private:
  Status attach_video_preview_sink() {
    if (session_->surface == nullptr) {
      return {};
    }
    const hal::ColorInfo display_color = session_->surface->display_color_space();
    std::shared_ptr<const core::BakedColorLut3D> readback_odt_lut;
    if (!direct_gpu_passthrough_ && runtime_->color_backend != nullptr) {
      readback_odt_lut =
          runtime_->color_backend->bake_output_lut(runtime_->working_primaries, display_color);
    }
    return session_->graph->video().attach_preview_sink(
        *session_->surface, direct_gpu_passthrough_, display_color, std::move(readback_odt_lut));
  }

  Status open_audio_output() {
    if (audio_.device == nullptr || session_->graph->audio() == nullptr) {
      return {};
    }
    const core::AudioFormat fmt = session_->graph->audio()->format();
    const Status opened =
        audio_.device->open(hal::AudioOutputConfig{fmt.sample_rate, fmt.channel_count});
    if (!opened.ok()) {
      if (!audio_.allow_silent_fallback) {
        return opened;
      }
      // 无声卡或音频设备打开失败时自动降级为纯墙钟静音播放：卸载实时音频汇点，不阻断画面预览。
      session_->graph->audio()->detach_sink();
      audio_.release_device();
      published_state_.set_silent_audio_fallback(true);
      return {};
    }
    audio_.device_open = true;
    audio_.channels = fmt.channel_count;
    return {};
  }

  // 音频设备硬件回调（严格无锁、无分配、无协程）：只读 SPSC 环缓并更新主时钟。
  static void audio_fill_callback(void* user, std::span<float> interleaved_out) noexcept {
    auto* self = static_cast<Impl*>(user);
    if (self == nullptr || !self->session_ || self->session_->graph == nullptr ||
        self->session_->graph->audio() == nullptr ||
        self->session_->graph->audio()->ring() == nullptr) {
      std::fill(interleaved_out.begin(), interleaved_out.end(), 0.0F);
      return;
    }
    const std::size_t consumed =
        self->session_->graph->audio()->ring()->read_or_silence(interleaved_out);
    const std::uint32_t channels = self->audio_.channels;
    const std::size_t requested_frames =
        channels > 0 ? (interleaved_out.size() / static_cast<std::size_t>(channels)) : 0;
    // 流尾排空阶段（audio_.eos==true）：环缓读空后补发的静音正把硬件缓冲中最后那段
    // device_latency 的真声音推出扬声器，按硬件实际拉走帧数推进时钟至时间线终点。
    const std::size_t clock_frames =
        self->audio_.eos.load(std::memory_order_acquire)
            ? std::max(consumed, requested_frames)
            : consumed;
    const std::chrono::nanoseconds latency =
        self->audio_.device != nullptr ? self->audio_.device->device_latency()
                                       : std::chrono::nanoseconds::zero();
    self->session_->clock.on_audio_consumed(clock_frames, latency);
  }

  bool audio_enabled() const noexcept {
    return audio_.device_open && audio_.device != nullptr && session_ &&
           session_->graph != nullptr && session_->graph->audio() != nullptr &&
           session_->graph->audio()->ring() != nullptr &&
           session_->graph->audio()->has_tracks();
  }

  // ---- 跨线程命令入口 --------------------------------------------------

  Status submit(PlayerCommand::Kind kind, std::chrono::nanoseconds position = {},
                bool flag = false, EditorContent content = {},
                core::EffectParamsVersion::Snapshot params = {}) {
    auto command = std::make_shared<PlayerCommand>();
    command->kind = kind;
    command->position = position;
    command->flag = flag;
    command->content = std::move(content);
    command->params = std::move(params);

    {
      std::lock_guard<std::mutex> lock(control_->mutex);
      if (std::this_thread::get_id() == control_->driver_id) {
        return core::ErrorCode::invalid_argument;
      }
      if (control_->quit) {
        return core::ErrorCode::shutting_down;
      }
      control_->commands.push_back(command);
    }
    control_->signal.notify_all();

    std::unique_lock<std::mutex> lock(command->mutex);
    command->signal.wait(lock, [&command] { return command->done; });
    return command->status;
  }

  // ---- 驱动线程（视频空槽驱动 + 音频水位驱动） ---------------------------

  struct DriverWork {
    enum class Kind : std::uint8_t { quit, command, scrub, tick };

    Kind kind = Kind::tick;
    std::shared_ptr<PlayerCommand> command;
    ScrubStepInput scrub;
  };

  DriverWork wait_next_driver_work() {
    for (;;) {
      std::unique_lock<std::mutex> lock(control_->mutex);
      if (control_->commands.empty() && control_->quit) {
        return DriverWork{DriverWork::Kind::quit, nullptr, {}};
      }
      if (!control_->commands.empty()) {
        std::shared_ptr<PlayerCommand> cmd = std::move(control_->commands.front());
        control_->commands.pop_front();
        return DriverWork{DriverWork::Kind::command, std::move(cmd), {}};
      }
      if (scrubbing_) {
        if (std::optional<ScrubStepInput> pending_scrub = control_->scrub.take_pending();
            pending_scrub.has_value()) {
          return DriverWork{DriverWork::Kind::scrub, nullptr, *pending_scrub};
        }
      }
      if (!playing_) {
        control_->signal.wait(lock);
        continue;
      }
      if (control_->refill_requested) {
        control_->refill_requested = false;
        return DriverWork{DriverWork::Kind::tick, nullptr, {}};
      }
      const Clock::time_point now = Clock::now();
      if (next_tick_ > now) {
        control_->signal.wait_until(lock, next_tick_);
        continue;
      }
      return DriverWork{DriverWork::Kind::tick, nullptr, {}};
    }
  }

  void run() {
    {
      std::lock_guard<std::mutex> lock(control_->mutex);
      control_->driver_id = std::this_thread::get_id();
    }
    for (;;) {
      DriverWork work = wait_next_driver_work();
      switch (work.kind) {
        case DriverWork::Kind::quit:
          return;
        case DriverWork::Kind::command:
          execute(*work.command);
          break;
        case DriverWork::Kind::scrub:
          static_cast<void>(do_scrub_step(work.scrub));
          publish();
          break;
        case DriverWork::Kind::tick:
          tick();
          break;
      }
    }
  }

  void execute(PlayerCommand& command) {
    switch (command.kind) {
      case PlayerCommand::Kind::play:
        command.status = do_play();
        break;
      case PlayerCommand::Kind::pause:
        command.status = do_pause();
        break;
      case PlayerCommand::Kind::seek:
        command.status = do_seek(command.position);
        break;
      case PlayerCommand::Kind::begin_scrub:
        command.status = do_begin_scrub();
        break;
      case PlayerCommand::Kind::end_scrub:
        command.status = do_end_scrub(command.flag, command.position);
        break;
      case PlayerCommand::Kind::stop:
        command.status = do_stop();
        break;
      case PlayerCommand::Kind::set_loop:
        published_state_.set_loop(command.flag);
        command.status = {};
        break;
      case PlayerCommand::Kind::rebuild:
        command.status = do_rebuild(std::move(command.content), std::move(command.params));
        break;
      case PlayerCommand::Kind::refresh_current_frame:
        command.status = do_refresh_current_frame();
        break;
    }

    publish();
    {
      std::lock_guard<std::mutex> lock(command.mutex);
      command.done = true;
    }
    command.signal.notify_all();
  }

  void pump_video_slots() {
    while (playing_ && admission_.available() > 0) {
      if (runtime_->fps.timestamp(pump_.next_index()) >= content_.duration) {
        break;
      }
      const bool force_present = session_->should_force_present(kMaxConsecutiveSkips);
      pump_.set_late_drop_threshold(
          force_present ? std::chrono::nanoseconds::zero() : normal_drop_threshold_);
      if (!pump_.pump()) {
        break;
      }
      if (force_present) {
        session_->reset_consecutive_skipped();
        pump_.set_late_drop_threshold(normal_drop_threshold_);
      }
    }
  }

  std::chrono::nanoseconds compute_next_tick_wake(const core::TransportSnapshot& state) const {
    const std::chrono::nanoseconds remaining = content_.duration - state.playhead;
    const double speed = state.speed > 0.0 ? state.speed : 1.0;
    const auto remaining_wall = std::chrono::nanoseconds{static_cast<std::chrono::nanoseconds::rep>(
        static_cast<long double>(remaining.count()) / speed)};
    std::chrono::nanoseconds max_interval = runtime_->fps.frame_interval();
    if (audio_enabled()) {
      max_interval = std::min<std::chrono::nanoseconds>(max_interval, kAudioPollInterval);
    }
    return std::min(remaining_wall > std::chrono::nanoseconds::zero()
                        ? remaining_wall
                        : std::chrono::nanoseconds{0},
                    max_interval);
  }

  void tick() {
    if (!playing_) {
      return;
    }
    if (session_->consume_failed()) {
      finish_session(/*resume_loop=*/false, /*from_failure=*/true);
      publish();
      return;
    }

    const Clock::time_point now = Clock::now();
    core::TransportSnapshot state = core::sync_wait(transport_.position(now));
    // 播放态统一以自适应主时钟（Audio Master / Wall）为准，消除控制面与视频汇点双时钟分裂。
    state.playhead = effective_playhead(state);
    if (state.playhead >= content_.duration) {
      finish_session(loop_enabled(), /*from_failure=*/false);
      publish();
      return;
    }

    // 音频水位驱动：只要 SPSC 环缓剩余空间 >= 1 块，异步预渲染下一块样本。
    pump_audio_async(state);

    // 区间前瞻有界预热：按当前播放头与倍速扫描前方活跃片段并推进 L0/L1 预热与冷却回收（稳态零开销短路）。
    dispatch_prewarm(state.playhead, /*direction=*/1, /*keyframe_scrub_mode=*/false,
                     /*include_now_clips=*/false, state.speed);

    // 长期过载追帧：如果主时钟已经越过待发视频帧号，先 skip_to 跳过尚未发出的过期帧。
    const std::uint64_t current = playback_index(state.playhead);
    if (current > pump_.next_index()) {
      pump_.skip_to(static_cast<core::TokenId>(current));
    }

    // 视频空槽驱动：只要有空槽且下一帧仍在时间线范围内，立即填满流水线槽位。
    pump_video_slots();

    next_tick_ = now + compute_next_tick_wake(state);
    publish();
  }

  // ---- 音频预渲染与设备控制 --------------------------------------------

  void stop_audio_output() noexcept { audio_.stop_output(); }

  bool abort_and_drain(bool permanent) {
    if (session_) {
      session_->cancel_pending_prewarm();
      if (session_->graph != nullptr) {
        session_->graph->abort_in_flight(permanent);
      }
      return session_->wait_all_drained(drain_timeout_);
    }
    return true;
  }

  core::AudioRequest build_audio_request(AudioPipeline& audio, std::int64_t start_sample,
                                         std::int64_t frames,
                                         const core::TransportSnapshot& state) const {
    const PublishedState::MixParams mix = published_state_.mix_params();
    return audio.make_request(core::SampleRange{start_sample, frames}, state.epoch,
                              transport_.cancel_view(), state.speed, mix.volume, mix.muted);
  }

  void start_audio_output_or_fallback(const core::TransportSnapshot& state,
                                      Clock::time_point start_at, std::uint32_t sample_rate) {
    session_->clock.reset(state.playhead, state.speed, state.epoch, /*running=*/true, start_at,
                          /*audio_expected=*/true, sample_rate);
    if (audio_.started) {
      return;
    }
    if (audio_.device->start(&Impl::audio_fill_callback, this).ok()) {
      audio_.started = true;
      return;
    }
    // 音频设备启动失败时立即切回纯墙钟，不白等启动宽限期。
    published_state_.set_silent_audio_fallback(true);
    session_->clock.reset(state.playhead, state.speed, state.epoch, /*running=*/true, start_at,
                          /*audio_expected=*/false, sample_rate);
  }

  void preroll_and_start_audio(const core::TransportSnapshot& state) {
    if (!audio_enabled()) {
      return;
    }
    AudioPipeline& audio = *session_->graph->audio();
    const core::AudioFormat fmt = audio.format();
    const std::int64_t total_samples = core::time_to_sample(content_.duration, fmt.sample_rate);
    audio_.next_sample = core::time_to_sample(state.playhead, fmt.sample_rate);
    audio_.eos.store(false, std::memory_order_release);
    audio.ring()->reset(state.epoch);

    for (std::size_t i = 0; i < kAudioPrerollBlocks; ++i) {
      if (audio_.next_sample >= total_samples ||
          audio.ring()->writable_frames() < static_cast<std::size_t>(kAudioBlockFrames)) {
        break;
      }
      const std::int64_t frames = std::min(kAudioBlockFrames, total_samples - audio_.next_sample);
      core::AudioRequest req = build_audio_request(audio, audio_.next_sample, frames, state);
      const core::AudioResult res = core::sync_wait(audio.execute(req));
      if (!res.ok()) {
        break;
      }
      audio_.next_sample += frames;
    }
    audio_.eos.store(audio_.next_sample >= total_samples, std::memory_order_release);

    start_audio_output_or_fallback(state, Clock::now(), fmt.sample_rate);
  }

  void pump_audio_async(const core::TransportSnapshot& state) {
    if (!audio_enabled() || session_->is_audio_in_flight()) {
      return;
    }

    AudioPipeline& audio = *session_->graph->audio();
    const core::AudioFormat fmt = audio.format();
    const std::int64_t total_samples = core::time_to_sample(content_.duration, fmt.sample_rate);
    if (audio_.next_sample >= total_samples) {
      audio_.eos.store(true, std::memory_order_release);
      return;
    }
    if (audio.ring()->writable_frames() < static_cast<std::size_t>(kAudioBlockFrames)) {
      return;
    }

    const std::int64_t frames = std::min(kAudioBlockFrames, total_samples - audio_.next_sample);
    core::AudioRequest req = build_audio_request(audio, audio_.next_sample, frames, state);
    audio_.next_sample += frames;
    if (audio_.next_sample >= total_samples) {
      audio_.eos.store(true, std::memory_order_release);
    }

    InFlightGuard guard(session_, InFlightKind::audio_block);
    core::dispatch_on(runtime_->audio,
                      run_audio_block(session_, std::move(guard), std::move(req)));
  }

  // ---- 会话 ------------------------------------------------------------

  void clear_scrub_state() noexcept {
    scrubbing_ = false;
    std::lock_guard<std::mutex> lock(control_->mutex);
    control_->scrub.clear();
  }

  Status do_play() {
    clear_scrub_state();
    if (content_.duration <= std::chrono::nanoseconds::zero()) {
      return core::ErrorCode::not_ready;
    }
    core::TransportSnapshot state = core::sync_wait(transport_.snapshot());
    if (state.state == core::TransportState::playing) {
      return {};
    }
    if (state.playhead >= content_.duration) {
      has_suspended_session_ = false;
      stop_audio_output();
      core::Expected<core::TransportSnapshot> rewound =
          core::sync_wait(transport_.seek(std::chrono::nanoseconds::zero(), admission_));
      if (!rewound) {
        return rewound.error();
      }
      state = rewound.value();
      if (const Status synced = drain_and_sync_epoch(state, state.playhead); !synced.ok()) {
        return synced;
      }
      // 片尾回卷重播前先同步预呈第 0 帧，确保视频解码器就位后再开音频主时钟，避免起播画滞后于声。
      static_cast<void>(refresh_frame(state, state.playhead));
    }

    const Clock::time_point now = Clock::now();
    const core::TransportSnapshot playing_state = core::sync_wait(transport_.play(now));

    if (has_suspended_session_) {
      has_suspended_session_ = false;
      if (audio_enabled() && !audio_.started) {
        const core::AudioFormat fmt = session_->graph->audio()->format();
        const std::int64_t total_samples = core::time_to_sample(content_.duration, fmt.sample_rate);
        audio_.eos.store(audio_.next_sample >= total_samples, std::memory_order_release);
        start_audio_output_or_fallback(playing_state, now, fmt.sample_rate);
      } else {
        sync_clock(playing_state, now, /*audio_expected=*/audio_.started);
      }
      pump_.resume();
      playing_ = true;
      next_tick_ = now + runtime_->fps.frame_interval();
      notify_sink_clock_changed();
      control_->request_refill();
      return {};
    }

    // 从不早于当前播放头的下一帧号起泵：避免 pause seek / end_scrub 的 refresh_frame 在同代次下
    // 已裁剪掉 playhead 之前的源帧，导致 floor 取整出的过期帧号在 ClipDecoder 里一路扫到 EOF。
    start_session(next_frame_index(playing_state.playhead), playing_state, now);
    return {};
  }

  Status do_pause() {
    clear_scrub_state();
    if (!playing_) {
      return {};
    }
    // 暂停前先采当前权威主时钟播头（含蓝牙延迟扣除），避免暂停瞬间播头跳回墙钟。
    const core::MediaClockSnapshot master = session_->clock.snapshot();
    stop_audio_output();
    pump_.stop();
    playing_ = false;
    has_suspended_session_ = true;
    const Clock::time_point now = Clock::now();
    const core::TransportSnapshot state =
        master.running
            ? core::sync_wait(transport_.pause_at(std::min(master.playhead, content_.duration)))
            : core::sync_wait(transport_.pause(now));
    sync_clock(state, now);
    notify_sink_clock_changed();
    return {};
  }

  Status do_seek(std::chrono::nanoseconds position) {
    clear_scrub_state();
    if (content_.duration <= std::chrono::nanoseconds::zero()) {
      return core::ErrorCode::not_ready;
    }
    const std::chrono::nanoseconds target =
        std::clamp(position, std::chrono::nanoseconds::zero(), content_.duration);

    const bool was_playing = playing_;
    stop_audio_output();
    pump_.stop();
    playing_ = false;
    has_suspended_session_ = false;

    const Clock::time_point now = Clock::now();
    core::Expected<core::TransportSnapshot> seeked =
        core::sync_wait(transport_.seek(target, admission_, now));
    if (!seeked) {
      return seeked.error();
    }
    const core::TransportSnapshot state = seeked.value();
    const std::chrono::nanoseconds landing =
        was_playing ? runtime_->fps.timestamp(frame_index(target)) : target;
    if (const Status synced = drain_and_sync_epoch(state, landing, now); !synced.ok()) {
      return synced;
    }

    if (was_playing) {
      const Clock::time_point restart_now = Clock::now();
      const core::TransportSnapshot fresh = core::sync_wait(transport_.position(restart_now));
      sync_clock(fresh, restart_now);
      start_session(frame_index(target), fresh, restart_now);
      return {};
    }
    if (state.state == core::TransportState::paused ||
        state.state == core::TransportState::stopped) {
      return refresh_frame(state, target);
    }
    return {};
  }

  Status do_begin_scrub() {
    if (content_.duration <= std::chrono::nanoseconds::zero()) {
      return core::ErrorCode::not_ready;
    }
    const bool was_playing = playing_;
    if (playing_) {
      static_cast<void>(do_pause());
    }
    has_suspended_session_ = false;
    {
      std::lock_guard<std::mutex> lock(control_->mutex);
      control_->scrub.clear();
    }
    if (!scrubbing_) {
      const Clock::time_point now = Clock::now();
      core::TransportSnapshot state = core::sync_wait(transport_.snapshot(now));
      const std::chrono::nanoseconds clamped =
          std::clamp(state.playhead, std::chrono::nanoseconds::zero(), content_.duration);
      // 若从播放态进入 Scrub，必须抬高硬取消下限并排空残留在 PreviewSink / AudioPipeline 中的旧播放任务，
      // 避免它们在暂停时钟下阻塞后续 scrub_advance 的 drain。
      if (was_playing) {
        core::Expected<core::TransportSnapshot> settled =
            core::sync_wait(transport_.seek(clamped, admission_, now));
        if (!settled) {
          return settled.error();
        }
        state = settled.value();
        if (const Status drained = sync_clock_and_drain(state, now); !drained.ok()) {
          return drained;
        }
      }
      last_scrub_target_ = clamped;
      scrubbing_ = true;
    }
    return {};
  }

  Status do_scrub_step(const ScrubStepInput& step) {
    if (content_.duration <= std::chrono::nanoseconds::zero()) {
      return core::ErrorCode::not_ready;
    }
    const std::chrono::nanoseconds target =
        std::clamp(step.target, std::chrono::nanoseconds::zero(), content_.duration);
    const Clock::time_point now = Clock::now();
    // 时间线轴（playhead）方向：与片段是否倒放无关，源轴方向由解码侧换算。
    const std::int64_t timeline_direction = (target >= last_scrub_target_) ? 1 : -1;

    // auto_velocity：不再按速度降级到关键帧精度。长 GOP 素材下每步注入的是 GOP 关键帧，
    // 实测造成 ±一个 GOP（4.17s）的画面跳变（草稿 10 拖动测试：155 步偏差 2.9~3.7s），
    // 代价远大于收益，因此自动模式始终用 exact；需要关键帧精度时由调用方显式指定。
    const core::SeekAccuracy accuracy =
        (step.options.accuracy == ScrubAccuracy::keyframe) ? core::SeekAccuracy::keyframe
                                                           : core::SeekAccuracy::exact;

    if (core::trace_scrub_enabled()) {
      std::fprintf(stderr,
                   "[scrub-step] target_tl=%.3fs dir=%lld ui_vel=%.2fx win_span=%.0fms "
                   "win_dt=%.0fms mode=%s\n",
                   static_cast<double>(target.count()) / 1e9,
                   static_cast<long long>(timeline_direction), step.ui_velocity,
                   static_cast<double>(step.ui_window_span.count()) / 1e6,
                   static_cast<double>(step.ui_window_dt.count()) / 1e6,
                   accuracy == core::SeekAccuracy::keyframe ? "KEYFRAME" : "EXACT");
    }

    core::ScrubHint hint;
    hint.active = true;
    hint.accuracy = accuracy;
    hint.timeline_direction = timeline_direction;

    core::Expected<core::TransportSnapshot> advanced =
        core::sync_wait(transport_.scrub_advance(target, now));
    if (!advanced) {
      return advanced.error();
    }
    const core::TransportSnapshot state = advanced.value();
    if (const Status drained = sync_clock_and_drain(state, now); !drained.ok()) {
      return drained;
    }

    session_->graph->video().set_scrub_hint(hint);
    dispatch_prewarm(target, timeline_direction >= 0 ? 1 : -1,
                     /*keyframe_scrub_mode=*/(accuracy == core::SeekAccuracy::keyframe),
                     /*include_now_clips=*/false);
    if (const Status synced = sync_epoch(state.epoch, target); !synced.ok()) {
      return synced;
    }

    const Clock::time_point refresh_begin = Clock::now();
    const Status presented = refresh_frame(state, target, hint);
    last_scrub_target_ = target;
    if (core::trace_scrub_enabled()) {
      std::fprintf(stderr, "[scrub-done] t=%.1f tl=%.3f dir=%lld acc=%s ms=%.1f ok=%d\n",
                   core::trace_elapsed_ms(), static_cast<double>(target.count()) / 1e9,
                   static_cast<long long>(timeline_direction),
                   accuracy == core::SeekAccuracy::keyframe ? "KEYFRAME" : "EXACT",
                   std::chrono::duration<double, std::milli>(Clock::now() - refresh_begin).count(),
                   presented.ok() ? 1 : 0);
    }
    return presented;
  }

  Status do_end_scrub(bool has_final_position, std::chrono::nanoseconds final_position) {
    std::optional<std::chrono::nanoseconds> pending_target;
    {
      std::lock_guard<std::mutex> lock(control_->mutex);
      pending_target = control_->scrub.take_pending_target_and_clear();
    }
    const bool had_pending = pending_target.has_value();
    const bool was_scrubbing = scrubbing_;
    scrubbing_ = false;
    has_suspended_session_ = false;

    if (!was_scrubbing && !has_final_position && !had_pending) {
      return {};
    }
    if (content_.duration <= std::chrono::nanoseconds::zero()) {
      return core::ErrorCode::not_ready;
    }

    const std::chrono::nanoseconds raw_target =
        has_final_position ? final_position : pending_target.value_or(last_scrub_target_);
    const std::chrono::nanoseconds target =
        std::clamp(raw_target, std::chrono::nanoseconds::zero(), content_.duration);

    const Clock::time_point now = Clock::now();
    // settle + 精确落定：推进硬取消下限作废过程帧，确保最终上屏的是精确帧，并保持暂停态。
    static_cast<void>(core::sync_wait(transport_.scrub_settle(admission_, now)));
    core::Expected<core::TransportSnapshot> seeked =
        core::sync_wait(transport_.seek(target, admission_, now));
    if (!seeked) {
      return seeked.error();
    }
    const core::TransportSnapshot state = seeked.value();
    if (const Status synced = drain_and_sync_epoch(state, target, now); !synced.ok()) {
      return synced;
    }
    return refresh_frame(state, target);
  }

  Status rewind_and_sync_to_zero() {
    core::sync_wait(transport_.seek(std::chrono::nanoseconds::zero(), admission_));
    const core::TransportSnapshot state = core::sync_wait(transport_.snapshot());
    sync_clock(state);
    const Status synced = sync_epoch(state.epoch, state.playhead);
    if (synced.ok()) {
      dispatch_prewarm(state.playhead, /*direction=*/1, /*keyframe_scrub_mode=*/false,
                       /*include_now_clips=*/true);
    }
    return synced;
  }

  Status do_stop() {
    clear_scrub_state();
    stop_audio_output();
    pump_.stop();
    playing_ = false;
    has_suspended_session_ = false;
    const Clock::time_point now = Clock::now();
    const core::TransportSnapshot stopped = core::sync_wait(transport_.stop(admission_, now));
    if (const Status drained = sync_clock_and_drain(stopped, now); !drained.ok()) {
      return drained;
    }
    return rewind_and_sync_to_zero();
  }

  Status do_rebuild(EditorContent content, core::EffectParamsVersion::Snapshot params) {
    clear_scrub_state();
    if (playing_) {
      return core::ErrorCode::invalid_argument;
    }
    stop_audio_output();
    has_suspended_session_ = false;
    const core::TransportSnapshot stopped = core::sync_wait(transport_.stop(admission_));
    if (const Status drained = sync_clock_and_drain(stopped); !drained.ok()) {
      return drained;
    }

    const VideoCompileResult result = session_->graph->compile(content);
    if (!result.ok()) {
      return core::ErrorCode::invalid_argument;
    }
    content_ = std::move(content);
    published_state_.update_duration_only(content_.duration);
    // 在新管线编译成功后、触发首帧同步与预热前发布新 EffectParams，
    // 消除 rebuild 首帧读到旧参数的竞态，同时保证 rebuild 失败时不污染旧参数。
    runtime_->params.publish(std::move(params));
    return rewind_and_sync_to_zero();
  }

  Status do_refresh_current_frame() {
    if (playing_ || scrubbing_) {
      return {};
    }
    const core::TransportSnapshot state = core::sync_wait(transport_.snapshot());
    return refresh_frame(state, state.playhead);
  }

  void start_session(std::uint64_t start_index, const core::TransportSnapshot& state,
                     Clock::time_point now) {
    session_->reset_consecutive_skipped();
    has_suspended_session_ = false;
    if (audio_enabled()) {
      preroll_and_start_audio(state);
    } else {
      sync_clock(state, now, /*audio_expected=*/false);
    }

    core::TokenPumpConfig config;
    config.output_kind = core::OutputKind::playback;
    config.speed = state.speed;
    config.epoch = state.epoch;
    config.deadline_budget = std::chrono::nanoseconds{-1};
    config.cancel = transport_.cancel_view();
    config.media_clock = &session_->clock;
    config.late_drop_threshold = normal_drop_threshold_;
    config.warmup_fill_all = true;

    pump_.restart(config, start_index);
    playing_ = true;
    next_tick_ = now + (audio_enabled() ? std::min<std::chrono::nanoseconds>(
                                              runtime_->fps.frame_interval(), kAudioPollInterval)
                                        : runtime_->fps.frame_interval());
  }

  void finish_session(bool resume_loop, bool from_failure) {
    stop_audio_output();
    pump_.stop();
    has_suspended_session_ = false;
    notify_sink_clock_changed();

    bool drained = false;
    if (from_failure) {
      const core::TransportSnapshot stopped = core::sync_wait(transport_.stop(admission_));
      sync_clock(stopped);
      notify_sink_clock_changed();
      drained = abort_and_drain(/*permanent=*/false);
    } else {
      drained = session_->wait_all_drained(drain_timeout_);
      if (!drained) {
        session_->graph->abort_in_flight(/*permanent=*/false);
      }
    }

    if (!drained) {
      // 在途协程未能按期排空：严禁继续调用 sync_epoch 触碰底层 Reader。
      playing_ = false;
      core::sync_wait(transport_.pause());
      return;
    }

    if (resume_loop && content_.duration > std::chrono::nanoseconds::zero()) {
      const Clock::time_point now = Clock::now();
      core::Expected<core::TransportSnapshot> rewound =
          core::sync_wait(transport_.seek(std::chrono::nanoseconds::zero(), admission_, now));
      if (rewound) {
        sync_clock(rewound.value(), now);
        if (const Status synced =
                sync_epoch(rewound.value().epoch, std::chrono::nanoseconds::zero());
            !synced.ok()) {
          playing_ = false;
          return;
        }
        const Clock::time_point restart_now = Clock::now();
        const core::TransportSnapshot fresh = core::sync_wait(transport_.position(restart_now));
        start_session(0, fresh, restart_now);
        return;
      }
    }

    playing_ = false;
    core::sync_wait(transport_.pause());
    if (!from_failure) {
      core::sync_wait(transport_.seek(content_.duration, admission_));
    }
    const core::TransportSnapshot state = core::sync_wait(transport_.snapshot());
    sync_clock(state);
    notify_sink_clock_changed();
    static_cast<void>(sync_epoch(state.epoch, state.playhead));
  }

  // ---- 视频帧发放与执行 ------------------------------------------------

  void issue(VideoToken token, core::TokenAdmission::Slot slot) {
    if (token.timeline_ts >= content_.duration) {
      slot.release();
      return;
    }
    InFlightGuard guard(session_, InFlightKind::video_token);
    core::dispatch_on(
        runtime_->token,
        run_token(session_, std::move(guard), std::move(token), std::move(slot)));
  }

  Status refresh_frame(const core::TransportSnapshot& state, std::chrono::nanoseconds target,
                       core::ScrubHint scrub_hint = {}) {
    VideoToken token;
    token.context.epoch = state.epoch;
    token.timeline_ts = target;
    token.context.speed = state.speed;
    token.context.output_kind = core::OutputKind::playback;
    token.context.deadline = {};
    token.context.cancel = transport_.cancel_view();
    token.context.clock = &session_->clock;
    token.context.immediate_present = true;
    token.scrub = scrub_hint;

    auto completion = std::make_shared<RefreshCompletion>();
    InFlightGuard guard(session_, InFlightKind::refresh);
    core::dispatch_on(
        runtime_->token,
        run_refresh(session_, std::move(guard), std::move(token), completion));

    std::unique_lock<std::mutex> lock(completion->mutex);
    if (!completion->signal.wait_for(lock, refresh_timeout_,
                                     [&completion] { return completion->done; })) {
      return core::ErrorCode::timeout;
    }
    return completion->result.status == ExecStatus::failed
               ? core::Status{core::ErrorCode::render_failed}
               : core::Status{};
  }

  // ---- 工具 ------------------------------------------------------------

  void sync_clock(const core::TransportSnapshot& state, Clock::time_point at = Clock::now(),
                  bool audio_expected = false) {
    if (!session_) {
      return;
    }
    const bool is_running = state.state == core::TransportState::playing;
    const std::uint32_t rate =
        (session_->graph != nullptr && session_->graph->audio() != nullptr)
            ? session_->graph->audio()->format().sample_rate
            : 0;
    session_->clock.reset(state.playhead, state.speed, state.epoch, is_running, at,
                          audio_expected, rate);
  }

  void notify_sink_clock_changed() noexcept {
    if (session_ && session_->graph != nullptr && session_->graph->video().sink() != nullptr) {
      session_->graph->video().sink()->notify_clock_changed();
    }
  }

  Status sync_epoch(std::uint64_t epoch, std::chrono::nanoseconds target) {
    return session_->graph->barrier().run(epoch, target);
  }

  Status sync_clock_and_drain(const core::TransportSnapshot& state,
                              Clock::time_point at = Clock::now()) {
    sync_clock(state, at);
    notify_sink_clock_changed();
    if (!abort_and_drain(/*permanent=*/false)) {
      return core::ErrorCode::timeout;
    }
    return {};
  }

  Status drain_and_sync_epoch(const core::TransportSnapshot& state,
                              std::chrono::nanoseconds landing,
                              Clock::time_point at = Clock::now()) {
    if (const Status drained = sync_clock_and_drain(state, at); !drained.ok()) {
      return drained;
    }
    return sync_epoch(state.epoch, landing);
  }

  std::chrono::nanoseconds effective_playhead(const core::TransportSnapshot& state) const noexcept {
    if (session_) {
      const core::MediaClockSnapshot master = session_->clock.snapshot();
      if (master.running && master.epoch == state.epoch) {
        return std::min(master.playhead, content_.duration);
      }
    }
    return state.playhead;
  }

  std::uint64_t frame_index(std::chrono::nanoseconds timeline_ts) const {
    const std::chrono::nanoseconds interval = runtime_->fps.frame_interval();
    return static_cast<std::uint64_t>(timeline_ts.count() / interval.count());
  }

  std::uint64_t next_frame_index(std::chrono::nanoseconds timeline_ts) const {
    if (timeline_ts <= std::chrono::nanoseconds::zero()) {
      return 0;
    }
    std::uint64_t idx = frame_index(timeline_ts);
    while (runtime_->fps.timestamp(idx) < timeline_ts) {
      ++idx;
    }
    return idx;
  }

  std::uint64_t playback_index(std::chrono::nanoseconds position) const {
    const std::chrono::nanoseconds interval = runtime_->fps.frame_interval();
    if (position <= std::chrono::nanoseconds::zero() ||
        interval <= std::chrono::nanoseconds::zero()) {
      return 0;
    }
    const long double frames = static_cast<long double>(position.count()) /
                               static_cast<long double>(interval.count());
    return static_cast<std::uint64_t>(std::llround(frames));
  }

  void publish() {
    core::TransportSnapshot state = core::sync_wait(transport_.snapshot());
    state.playhead = std::clamp(effective_playhead(state), std::chrono::nanoseconds::zero(),
                                content_.duration);
    state.duration = content_.duration;
    if (content_.duration > std::chrono::nanoseconds::zero()) {
      state.progress = (state.playhead >= content_.duration)
                           ? 1.0
                           : std::clamp(static_cast<double>(state.playhead.count()) /
                                            static_cast<double>(content_.duration.count()),
                                        0.0, 1.0);
    } else {
      state.progress = 0.0;
    }
    published_state_.publish_and_notify(state);
  }

  std::shared_ptr<EditorRuntime> runtime_;
  std::shared_ptr<hal::VideoSurface> surface_owner_;
  AudioOutputState audio_;
  bool direct_gpu_passthrough_ = true;

  std::chrono::milliseconds drain_timeout_{kDefaultDrainTimeout};
  std::chrono::milliseconds refresh_timeout_{kDefaultRefreshTimeout};
  std::atomic<bool> shut_down_{false};
  Status shutdown_status_{};

  EditorContent content_;
  std::shared_ptr<ControlChannel> control_;
  std::shared_ptr<PlayerSession> session_;
  core::TokenAdmission admission_;
  core::Transport& transport_;
  core::TokenPump pump_;

  std::thread driver_;
  bool playing_ = false;
  bool scrubbing_ = false;
  std::chrono::nanoseconds last_scrub_target_{0};
  bool has_suspended_session_ = false;
  Clock::time_point next_tick_{};
  std::chrono::nanoseconds normal_drop_threshold_{0};
  PublishedState published_state_;
};

YACutPlayer::YACutPlayer() = default;

YACutPlayer::YACutPlayer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

YACutPlayer::~YACutPlayer() { static_cast<void>(shutdown(false)); }

core::Status YACutPlayer::prepare(PrepareOptions options) {
  if (!impl_) {
    return core::ErrorCode::not_ready;
  }
  return impl_->prepare(options);
}

core::Status YACutPlayer::play() {
  if (!impl_) {
    return core::ErrorCode::not_ready;
  }
  return impl_->play();
}

core::Status YACutPlayer::pause() {
  if (!impl_) {
    return core::ErrorCode::not_ready;
  }
  return impl_->pause();
}

core::Status YACutPlayer::seek(std::chrono::nanoseconds position) {
  if (!impl_) {
    return core::ErrorCode::not_ready;
  }
  return impl_->seek(position);
}

core::Status YACutPlayer::begin_scrub() {
  if (!impl_) {
    return core::ErrorCode::not_ready;
  }
  return impl_->begin_scrub();
}

core::Status YACutPlayer::scrub_to(std::chrono::nanoseconds position, ScrubOptions options) {
  if (!impl_) {
    return core::ErrorCode::not_ready;
  }
  return impl_->scrub_to(position, options);
}

core::Status YACutPlayer::end_scrub(std::optional<std::chrono::nanoseconds> final_position) {
  if (!impl_) {
    return core::ErrorCode::not_ready;
  }
  return impl_->end_scrub(final_position);
}

core::Status YACutPlayer::stop() {
  if (!impl_) {
    return core::ErrorCode::not_ready;
  }
  return impl_->stop();
}

core::Status YACutPlayer::set_loop(bool enabled) {
  saved_loop_ = enabled;
  if (!impl_) {
    return core::ErrorCode::not_ready;
  }
  return impl_->set_loop(enabled);
}

core::Status YACutPlayer::set_volume(float volume) {
  saved_volume_ = volume < 0.0F ? 0.0F : volume;
  if (!impl_) {
    return {};
  }
  return impl_->set_volume(volume);
}

core::Status YACutPlayer::set_mute(bool mute) {
  saved_muted_ = mute;
  if (!impl_) {
    return {};
  }
  return impl_->set_mute(mute);
}

void YACutPlayer::set_progress_callback(ProgressCallback callback) {
  saved_progress_callback_ = callback;
  if (impl_) {
    impl_->set_progress_callback(std::move(callback));
  }
}

core::TransportSnapshot YACutPlayer::snapshot() const {
  if (impl_) {
    return impl_->snapshot();
  }
  return frozen_snapshot_;
}

bool YACutPlayer::loop_enabled() const noexcept {
  if (impl_) {
    return impl_->loop_enabled();
  }
  return saved_loop_;
}

std::chrono::nanoseconds YACutPlayer::duration() const noexcept {
  if (impl_) {
    return impl_->duration();
  }
  return frozen_duration_;
}

bool YACutPlayer::active() const noexcept { return impl_ != nullptr; }

bool YACutPlayer::silent_audio_fallback() const noexcept {
  return impl_ != nullptr && impl_->silent_audio_fallback();
}

core::Status YACutPlayer::rebuild(EditorContent content,
                                  core::EffectParamsVersion::Snapshot params) {
  if (!impl_) {
    return core::ErrorCode::not_ready;
  }
  return impl_->rebuild(std::move(content), std::move(params));
}

core::Status YACutPlayer::refresh_current_frame() {
  if (!impl_) {
    return core::ErrorCode::not_ready;
  }
  return impl_->refresh_current_frame();
}

core::Status YACutPlayer::shutdown(bool preserve_shared_pipeline) {
  if (!impl_) {
    return {};
  }
  const core::TransportSnapshot snap = impl_->snapshot();
  const std::chrono::nanoseconds dur = impl_->duration();
  const core::Status st = impl_->shutdown(preserve_shared_pipeline);
  if (st.error() == core::ErrorCode::invalid_argument) {
    return st;
  }
  frozen_snapshot_ = snap;
  frozen_snapshot_.state = core::TransportState::stopped;
  frozen_duration_ = dur;
  impl_.reset();
  return st;
}

core::Status YACutPlayer::activate(std::shared_ptr<EditorRuntime> runtime,
                                       std::shared_ptr<hal::VideoSurface> surface,
                                       EditorContent content,
                                       std::shared_ptr<EditorPipeline> shared_pipeline,
                                       std::shared_ptr<hal::IAudioOutput> audio_output,
                                       std::chrono::milliseconds drain_timeout,
                                       std::chrono::milliseconds refresh_timeout,
                                       bool direct_gpu_passthrough,
                                       bool allow_silent_audio_fallback) {
  if (impl_ || runtime == nullptr || surface == nullptr || shared_pipeline == nullptr) {
    return core::ErrorCode::invalid_argument;
  }
  auto next = std::make_unique<Impl>(std::move(runtime), std::move(surface), std::move(content),
                                     std::move(shared_pipeline), std::move(audio_output),
                                     drain_timeout, refresh_timeout, direct_gpu_passthrough,
                                     allow_silent_audio_fallback);
  static_cast<void>(next->set_volume(saved_volume_));
  static_cast<void>(next->set_mute(saved_muted_));
  if (saved_progress_callback_) {
    next->set_progress_callback(saved_progress_callback_);
  }
  if (const core::Status initialized = next->initialize(); !initialized.ok()) {
    static_cast<void>(next->shutdown(/*preserve_shared_pipeline=*/true));
    return initialized;
  }
  next->start();
  if (saved_loop_) {
    static_cast<void>(next->set_loop(true));
  }
  impl_ = std::move(next);
  return {};
}

}  // namespace yacut::editor
