// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/player_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <utility>

#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/debug_trace.hpp"

namespace yacut::editor {

using detail::Clock;
using detail::ControlChannel;
using detail::ExecStatus;
using detail::InFlightGuard;
using detail::InFlightKind;
using detail::kAdmissionCapacity;
using detail::kAudioPollInterval;
using detail::kDefaultDrainTimeout;
using detail::kDefaultRefreshTimeout;
using detail::kMaxConsecutiveSkips;
using detail::OrphanedSession;
using detail::PlayerCommand;
using detail::PlayerSession;
using detail::RefreshCompletion;
using detail::retire_orphaned_session;
using detail::run_prewarm_loop;
using detail::run_refresh;
using detail::run_token;
using detail::ScrubStepInput;
using detail::Status;
using detail::VideoToken;

YACutPlayer::Impl::Impl(std::shared_ptr<EditorRuntime> runtime,
                        std::shared_ptr<hal::VideoSurface> surface, EditorContent content,
                        std::shared_ptr<EditorPipeline> shared_pipeline,
                        std::shared_ptr<hal::IAudioOutput> audio_output,
                        std::chrono::milliseconds drain_timeout,
                        std::chrono::milliseconds refresh_timeout, bool direct_gpu_passthrough,
                        bool allow_silent_audio_fallback)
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
              issue(token, std::move(slot));
            }) {
  audio_.owner = std::move(audio_output);
  audio_.device = audio_.owner.get();
  audio_.allow_silent_fallback = allow_silent_audio_fallback;
  published_state_.set_duration(content_.duration);
  // 严重迟到早停阈值：超过 2 帧间隔时后半段 Stage（色转/上传/合成）与预览汇点短路跳过。
  normal_drop_threshold_ = runtime_->fps.frame_interval() * 2;
}

YACutPlayer::Impl::~Impl() { static_cast<void>(shutdown(false)); }

Status YACutPlayer::Impl::initialize() {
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

void YACutPlayer::Impl::dispatch_prewarm_on(const std::shared_ptr<PlayerSession>& session,
                                            const std::shared_ptr<EditorRuntime>& runtime,
                                            std::chrono::nanoseconds playhead, int direction,
                                            bool keyframe_scrub_mode, bool include_now_clips,
                                            double speed) {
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

void YACutPlayer::Impl::dispatch_prewarm(std::chrono::nanoseconds playhead, int direction,
                                         bool keyframe_scrub_mode, bool include_now_clips,
                                         double speed) {
  dispatch_prewarm_on(session_, runtime_, playhead, direction, keyframe_scrub_mode,
                      include_now_clips, speed);
}

void YACutPlayer::Impl::start() {
  driver_ = std::thread([this] { run(); });
  {
    std::lock_guard<std::mutex> lock(control_->mutex);
    control_->driver_id = driver_.get_id();
  }
  // 激活播放器即自动向 runtime_->prewarm Strand 异步投递首拍预热（不阻塞主线程，受 Epoch 治理）。
  dispatch_prewarm(snapshot().playhead, /*direction=*/1, /*keyframe_scrub_mode=*/false,
                   /*include_now_clips=*/true);
}

Status YACutPlayer::Impl::prepare(PrepareOptions options) {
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

Status YACutPlayer::Impl::play() { return submit(PlayerCommand::Kind::play); }
Status YACutPlayer::Impl::pause() { return submit(PlayerCommand::Kind::pause); }
Status YACutPlayer::Impl::stop() { return submit(PlayerCommand::Kind::stop); }
Status YACutPlayer::Impl::set_loop(bool enabled) {
  return submit(PlayerCommand::Kind::set_loop, {}, enabled);
}

Status YACutPlayer::Impl::set_speed(double speed) {
  return submit(PlayerCommand::Kind::set_speed, {}, false, {}, {}, speed);
}

Status YACutPlayer::Impl::seek(std::chrono::nanoseconds position) {
  return submit(PlayerCommand::Kind::seek, position);
}

Status YACutPlayer::Impl::begin_scrub() { return submit(PlayerCommand::Kind::begin_scrub); }

Status YACutPlayer::Impl::scrub_to(std::chrono::nanoseconds position, ScrubOptions options) {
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

Status YACutPlayer::Impl::end_scrub(std::optional<std::chrono::nanoseconds> final_position) {
  return submit(PlayerCommand::Kind::end_scrub,
                final_position.value_or(std::chrono::nanoseconds::zero()),
                final_position.has_value());
}

Status YACutPlayer::Impl::rebuild(EditorContent content,
                                  core::EffectParamsVersion::Snapshot params) {
  return submit(PlayerCommand::Kind::rebuild, {}, false, std::move(content), std::move(params));
}

Status YACutPlayer::Impl::refresh_current_frame() {
  return submit(PlayerCommand::Kind::refresh_current_frame, {}, false);
}

Status YACutPlayer::Impl::set_volume(float volume) noexcept {
  published_state_.set_volume(volume);
  return {};
}

Status YACutPlayer::Impl::set_mute(bool mute) noexcept {
  published_state_.set_mute(mute);
  return {};
}

void YACutPlayer::Impl::set_progress_callback(YACutPlayer::ProgressCallback callback) {
  published_state_.set_progress_callback(std::move(callback));
}

void YACutPlayer::Impl::set_runtime_event_callback(RuntimeEventCallback callback) {
  published_state_.set_runtime_event_callback(std::move(callback));
}

bool YACutPlayer::Impl::paused_by_runtime_error() const noexcept {
  return paused_by_runtime_error_.load(std::memory_order_acquire);
}

core::ErrorCode YACutPlayer::Impl::consume_runtime_error() noexcept {
  core::ErrorCode surface_err =
      session_ ? session_->consume_surface_error() : core::ErrorCode::none;
  core::ErrorCode render_err =
      (session_ && session_->graph != nullptr) ? session_->graph->consume_runtime_error()
                                               : core::ErrorCode::none;
  if (surface_err == core::ErrorCode::device_lost || render_err == core::ErrorCode::device_lost) {
    return core::ErrorCode::device_lost;
  }
  if (surface_err == core::ErrorCode::surface_lost || render_err == core::ErrorCode::surface_lost) {
    return core::ErrorCode::surface_lost;
  }
  return core::ErrorCode::none;
}

void YACutPlayer::Impl::clear_runtime_errors() noexcept {
  if (session_) {
    session_->clear_surface_error();
    if (session_->graph != nullptr) {
      session_->graph->clear_runtime_error();
    }
  }
}

void YACutPlayer::Impl::emit_runtime_event(const RuntimeEvent& event) {
  published_state_.notify_runtime_event(event);
}

void YACutPlayer::Impl::emit_runtime_event_for_error(core::ErrorCode code) {
  if (code == core::ErrorCode::surface_lost) {
    emit_runtime_event(RuntimeEvent{RuntimeEventKind::surface_lost, core::Status{code}});
  } else if (code == core::ErrorCode::device_lost) {
    emit_runtime_event(RuntimeEvent{RuntimeEventKind::device_lost, core::Status{code}});
  }
}

void YACutPlayer::Impl::pause_on_runtime_error() {
  const core::MediaClockSnapshot master = session_->clock.snapshot();
  const core::TransportSnapshot snap = core::sync_wait(transport_.snapshot());
  const std::chrono::nanoseconds pause_pos =
      std::clamp(master.running ? master.playhead : snap.playhead, std::chrono::nanoseconds::zero(),
                 content_.duration);
  stop_audio_output();
  pump_.stop();
  playing_ = false;
  has_suspended_session_ = false;
  notify_sink_clock_changed();

  core::sync_wait(transport_.pause_at(pause_pos));
  core::Expected<core::TransportSnapshot> settled =
      core::sync_wait(transport_.seek(pause_pos, admission_));
  const core::TransportSnapshot state =
      settled.has_value() ? settled.value() : core::sync_wait(transport_.snapshot());
  sync_clock(state);
  notify_sink_clock_changed();
  if (abort_and_drain(/*permanent=*/false)) {
    static_cast<void>(sync_epoch(state.epoch, state.playhead));
  }
}

core::TransportSnapshot YACutPlayer::Impl::snapshot() const { return published_state_.snapshot(); }

bool YACutPlayer::Impl::loop_enabled() const noexcept { return published_state_.loop_enabled(); }

std::chrono::nanoseconds YACutPlayer::Impl::duration() const noexcept {
  return published_state_.duration();
}

bool YACutPlayer::Impl::silent_audio_fallback() const noexcept {
  return published_state_.silent_audio_fallback();
}

Status YACutPlayer::Impl::shutdown(bool preserve_shared_pipeline) {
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
      // 预览汇点将在排空后经 detach_sink() 卸载重建，无论是否保留共享管线都必须先打断汇点等待，
      // 防止在途 PreviewSink::consume() 阻塞至 drain_timeout_；底层解码会话则按 preserve_shared_pipeline 决定是否保留热缓存。
      if (core::PreviewSink* sink = session_->graph->video().sink(); sink != nullptr) {
        sink->abort();
      }
      session_->graph->abort_in_flight(/*permanent=*/!preserve_shared_pipeline);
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

Status YACutPlayer::Impl::attach_video_preview_sink() {
  if (session_->surface == nullptr) {
    return {};
  }
  const hal::ColorInfo display_color = session_->surface->display_color_space();
  std::shared_ptr<const core::BakedColorLut3D> readback_odt_lut;
  if (!direct_gpu_passthrough_ && runtime_->color_backend != nullptr) {
    readback_odt_lut =
        runtime_->color_backend->bake_output_lut(runtime_->working_primaries, display_color);
  }
  core::IFramePresenter& presenter =
      session_->surface_observer != nullptr
          ? static_cast<core::IFramePresenter&>(*session_->surface_observer)
          : static_cast<core::IFramePresenter&>(*session_->surface);
  return session_->graph->video().attach_preview_sink(
      presenter, direct_gpu_passthrough_, display_color, std::move(readback_odt_lut));
}

// ---- 跨线程命令入口 --------------------------------------------------

Status YACutPlayer::Impl::submit(PlayerCommand::Kind kind, std::chrono::nanoseconds position,
                                 bool flag, EditorContent content,
                                 core::EffectParamsVersion::Snapshot params, double speed) {
  auto command = std::make_shared<PlayerCommand>();
  command->kind = kind;
  command->position = position;
  command->flag = flag;
  command->speed = speed;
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

YACutPlayer::Impl::DriverWork YACutPlayer::Impl::wait_next_driver_work() {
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

void YACutPlayer::Impl::run() {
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

void YACutPlayer::Impl::execute(PlayerCommand& command) {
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
    case PlayerCommand::Kind::set_speed:
      command.status = do_set_speed(command.speed);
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

void YACutPlayer::Impl::pump_video_slots() {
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

std::chrono::nanoseconds YACutPlayer::Impl::compute_next_tick_wake(
    const core::TransportSnapshot& state) const {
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

void YACutPlayer::Impl::tick() {
  if (!playing_) {
    return;
  }
  if (session_->consume_failed()) {
    const core::ErrorCode runtime_err = consume_runtime_error();
    if (runtime_err == core::ErrorCode::surface_lost ||
        runtime_err == core::ErrorCode::device_lost) {
      pause_on_runtime_error();
      paused_by_runtime_error_.store(true, std::memory_order_release);
      publish();
      emit_runtime_event_for_error(runtime_err);
      return;
    }
    finish_session(/*resume_loop=*/false, /*from_failure=*/true);
    publish();
    return;
  }

  check_audio_clock_fallback();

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

bool YACutPlayer::Impl::abort_and_drain(bool permanent) {
  if (session_) {
    session_->cancel_pending_prewarm();
    if (session_->graph != nullptr) {
      session_->graph->abort_in_flight(permanent);
    }
    return session_->wait_all_drained(drain_timeout_);
  }
  return true;
}

// ---- 会话 ------------------------------------------------------------

Status YACutPlayer::Impl::do_play() {
  clear_scrub_state();
  paused_by_runtime_error_.store(false, std::memory_order_release);
  clear_runtime_errors();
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

Status YACutPlayer::Impl::do_pause() {
  clear_scrub_state();
  paused_by_runtime_error_.store(false, std::memory_order_release);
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

Status YACutPlayer::Impl::do_seek(std::chrono::nanoseconds position) {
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

Status YACutPlayer::Impl::do_set_speed(double speed) {
  if (!std::isfinite(speed) || speed < 0.25 || speed > 4.0) {
    return core::ErrorCode::invalid_argument;
  }

  const bool was_playing = playing_;
  std::chrono::nanoseconds anchor{0};
  if (was_playing) {
    const core::MediaClockSnapshot master = session_->clock.snapshot();
    stop_audio_output();
    pump_.stop();
    playing_ = false;
    has_suspended_session_ = false;
    anchor = std::clamp(master.playhead, std::chrono::nanoseconds::zero(), content_.duration);
    if (master.running) {
      static_cast<void>(core::sync_wait(transport_.pause_at(anchor)));
    } else {
      static_cast<void>(core::sync_wait(transport_.pause(Clock::now())));
    }
  }

  const Clock::time_point now = Clock::now();
  core::Expected<core::TransportSnapshot> updated =
      core::sync_wait(transport_.set_speed(speed, admission_, now));
  if (!updated) {
    return updated.error();
  }

  if (was_playing && content_.duration > std::chrono::nanoseconds::zero() &&
      anchor < content_.duration) {
    const core::TransportSnapshot playing_state = core::sync_wait(transport_.play(now));
    if (const Status synced = drain_and_sync_epoch(playing_state, anchor, now); !synced.ok()) {
      return synced;
    }
    const Clock::time_point restart_now = Clock::now();
    const core::TransportSnapshot fresh = core::sync_wait(transport_.position(restart_now));
    sync_clock(fresh, restart_now);
    start_session(frame_index(anchor), fresh, restart_now);
    return {};
  }

  sync_clock(updated.value(), now);
  notify_sink_clock_changed();
  return {};
}

Status YACutPlayer::Impl::rewind_and_sync_to_zero() {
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

Status YACutPlayer::Impl::do_stop() {
  clear_scrub_state();
  paused_by_runtime_error_.store(false, std::memory_order_release);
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

Status YACutPlayer::Impl::do_rebuild(EditorContent content,
                                     core::EffectParamsVersion::Snapshot params) {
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

Status YACutPlayer::Impl::do_refresh_current_frame() {
  if (playing_ || scrubbing_) {
    return {};
  }
  const core::TransportSnapshot state = core::sync_wait(transport_.snapshot());
  return refresh_frame(state, state.playhead);
}

void YACutPlayer::Impl::start_session(std::uint64_t start_index,
                                      const core::TransportSnapshot& state,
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

void YACutPlayer::Impl::finish_session(bool resume_loop, bool from_failure) {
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

void YACutPlayer::Impl::issue(VideoToken token, core::TokenAdmission::Slot slot) {
  if (token.timeline_ts >= content_.duration) {
    slot.release();
    return;
  }
  InFlightGuard guard(session_, InFlightKind::video_token);
  core::dispatch_on(
      runtime_->token,
      run_token(session_, std::move(guard), token, std::move(slot)));
}

Status YACutPlayer::Impl::refresh_frame(const core::TransportSnapshot& state,
                                        std::chrono::nanoseconds target,
                                        core::ScrubHint scrub_hint) {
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

  clear_runtime_errors();
  auto completion = std::make_shared<RefreshCompletion>();
  InFlightGuard guard(session_, InFlightKind::refresh);
  core::dispatch_on(
      runtime_->token,
      run_refresh(session_, std::move(guard), token, completion));

  std::unique_lock<std::mutex> lock(completion->mutex);
  if (!completion->signal.wait_for(lock, refresh_timeout_,
                                   [&completion] { return completion->done; })) {
    return core::ErrorCode::timeout;
  }
  if (completion->result.status == ExecStatus::failed) {
    const core::ErrorCode runtime_err = consume_runtime_error();
    if (runtime_err == core::ErrorCode::surface_lost ||
        runtime_err == core::ErrorCode::device_lost) {
      emit_runtime_event_for_error(runtime_err);
      return core::Status{runtime_err};
    }
    return core::Status{core::ErrorCode::render_failed};
  }
  return core::Status{};
}

// ---- 工具 ------------------------------------------------------------

void YACutPlayer::Impl::sync_clock(const core::TransportSnapshot& state, Clock::time_point at,
                                   bool audio_expected) {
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

void YACutPlayer::Impl::notify_sink_clock_changed() noexcept {
  if (session_ && session_->graph != nullptr && session_->graph->video().sink() != nullptr) {
    session_->graph->video().sink()->notify_clock_changed();
  }
}

Status YACutPlayer::Impl::sync_epoch(std::uint64_t epoch, std::chrono::nanoseconds target) {
  return session_->graph->barrier().run(epoch, target);
}

Status YACutPlayer::Impl::sync_clock_and_drain(const core::TransportSnapshot& state,
                                               Clock::time_point at) {
  sync_clock(state, at);
  notify_sink_clock_changed();
  if (!abort_and_drain(/*permanent=*/false)) {
    return core::ErrorCode::timeout;
  }
  return {};
}

Status YACutPlayer::Impl::drain_and_sync_epoch(const core::TransportSnapshot& state,
                                               std::chrono::nanoseconds landing,
                                               Clock::time_point at) {
  if (const Status drained = sync_clock_and_drain(state, at); !drained.ok()) {
    return drained;
  }
  return sync_epoch(state.epoch, landing);
}

std::chrono::nanoseconds YACutPlayer::Impl::effective_playhead(
    const core::TransportSnapshot& state) const noexcept {
  if (session_) {
    const core::MediaClockSnapshot master = session_->clock.snapshot();
    if (master.running && master.epoch == state.epoch) {
      return std::min(master.playhead, content_.duration);
    }
  }
  return state.playhead;
}

std::uint64_t YACutPlayer::Impl::frame_index(std::chrono::nanoseconds timeline_ts) const {
  const std::chrono::nanoseconds interval = runtime_->fps.frame_interval();
  return static_cast<std::uint64_t>(timeline_ts.count() / interval.count());
}

std::uint64_t YACutPlayer::Impl::next_frame_index(std::chrono::nanoseconds timeline_ts) const {
  if (timeline_ts <= std::chrono::nanoseconds::zero()) {
    return 0;
  }
  std::uint64_t idx = frame_index(timeline_ts);
  while (runtime_->fps.timestamp(idx) < timeline_ts) {
    ++idx;
  }
  return idx;
}

std::uint64_t YACutPlayer::Impl::playback_index(std::chrono::nanoseconds position) const {
  const std::chrono::nanoseconds interval = runtime_->fps.frame_interval();
  if (position <= std::chrono::nanoseconds::zero() ||
      interval <= std::chrono::nanoseconds::zero()) {
    return 0;
  }
  const long double frames = static_cast<long double>(position.count()) /
                             static_cast<long double>(interval.count());
  return static_cast<std::uint64_t>(std::llround(frames));
}

void YACutPlayer::Impl::publish() {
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

// ---- YACutPlayer 门面 ------------------------------------------------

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

core::Status YACutPlayer::set_speed(double speed) {
  if (!std::isfinite(speed) || speed < 0.25 || speed > 4.0) {
    return core::ErrorCode::invalid_argument;
  }
  saved_speed_ = speed;
  if (!impl_) {
    return {};
  }
  return impl_->set_speed(speed);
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

void YACutPlayer::set_runtime_event_callback(RuntimeEventCallback callback) {
  saved_runtime_event_callback_ = callback;
  if (impl_) {
    impl_->set_runtime_event_callback(std::move(callback));
  }
}

bool YACutPlayer::paused_by_runtime_error() const noexcept {
  return impl_ != nullptr && impl_->paused_by_runtime_error();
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
  if (saved_runtime_event_callback_) {
    next->set_runtime_event_callback(saved_runtime_event_callback_);
  }
  if (const core::Status initialized = next->initialize(); !initialized.ok()) {
    static_cast<void>(next->shutdown(/*preserve_shared_pipeline=*/true));
    return initialized;
  }
  next->start();
  if (saved_loop_) {
    static_cast<void>(next->set_loop(true));
  }
  if (saved_speed_ != 1.0) {
    static_cast<void>(next->set_speed(saved_speed_));
  }
  impl_ = std::move(next);
  return {};
}

}  // namespace yacut::editor
