// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/ohos/ohos_audio_output.hpp"

#include <ohaudio/native_audiorenderer.h>
#include <ohaudio/native_audiostreambuilder.h>
#include <time.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

namespace yacut::platform::ohos {
namespace {

constexpr std::uint32_t kFadeInMs = 5U;
constexpr std::array<int, 3> kReconnectBackoffMs = {50, 150, 300};
constexpr std::size_t kScratchFallbackFrames = 4096U;
constexpr std::uint32_t kTimestampPollStride = 8U;

// 软膝限幅 + NaN/Inf 净化（与 AAudioOutput / IosAudioOutput 保持完全一致曲线）：
// <= 0.85 1:1 透传，> 0.85 平滑 tanh 压缩至 [-0.985, +0.985]，防止扬声器 DAC 硬削波破音。
inline float soft_limit_sample(float x) noexcept {
  if (!std::isfinite(x)) {
    return 0.0F;
  }
  constexpr float kKnee = 0.85F;
  constexpr float kHeadroom = 0.135F;
  const float ax = std::fabs(x);
  if (ax <= kKnee) {
    return x;
  }
  const float compressed = kKnee + kHeadroom * std::tanh((ax - kKnee) / kHeadroom);
  return std::copysign(std::min(compressed, 0.99F), x);
}

inline std::int16_t float_to_s16(float x) noexcept {
  const float clamped = std::clamp(x, -1.0F, 1.0F);
  return static_cast<std::int16_t>(std::lrint(clamped * 32767.0F));
}

inline std::int64_t monotonic_now_ns() noexcept {
  struct timespec ts{};
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
    return 0;
  }
  return static_cast<std::int64_t>(ts.tv_sec) * 1'000'000'000LL +
         static_cast<std::int64_t>(ts.tv_nsec);
}

}  // namespace

class OhosAudioOutput::Impl {
 public:
  Impl() = default;
  ~Impl() { close(); }

  core::Status open(const hal::AudioOutputConfig& config) {
    if (config.sample_rate == 0U || config.channel_count == 0U || config.channel_count > 8U) {
      return core::ErrorCode::invalid_argument;
    }
    if (!config.channel_layout.unspecified() &&
        (!config.channel_layout.valid() ||
         config.channel_layout.channels != config.channel_count)) {
      return core::ErrorCode::invalid_argument;
    }

    close();

    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    config_ = config;
    config_.channel_layout = config.effective_layout();
    fade_total_frames_ =
        std::max<std::uint32_t>(1U, (config_.sample_rate * kFadeInMs) / 1000U);
    i16_scratch_.assign(kScratchFallbackFrames * static_cast<std::size_t>(config_.channel_count),
                        0.0F);

    if (!open_renderer_locked()) {
      config_ = {};
      i16_scratch_.clear();
      return core::ErrorCode::audio_failed;
    }

    opened_ = true;
    interrupted_.store(false, std::memory_order_release);
    start_recovery_thread_locked();
    return {};
  }

  core::Status start(hal::AudioFillCallback fill, void* user) {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (!opened_) {
      return core::ErrorCode::not_ready;
    }
    if (fill == nullptr || running_.load(std::memory_order_acquire)) {
      return core::ErrorCode::invalid_argument;
    }

    if (renderer_ == nullptr) {
      if (!open_renderer_locked()) {
        latency_ns_.store(0, std::memory_order_release);
        return core::ErrorCode::audio_failed;
      }
    }

    fill_.store(fill, std::memory_order_release);
    user_.store(user, std::memory_order_release);
    fade_remaining_frames_.store(fade_total_frames_, std::memory_order_release);
    interrupted_.store(false, std::memory_order_release);
    paused_.store(false, std::memory_order_release);
    callback_count_.store(0U, std::memory_order_relaxed);
    running_.store(true, std::memory_order_release);

    OH_AudioStream_Result res = OH_AudioRenderer_Start(renderer_);
    if (res != AUDIOSTREAM_SUCCESS) {
      // 音频路由切换或焦点变更可能导致既有流失效：原地重建一次再启动。
      close_renderer_locked();
      if (open_renderer_locked()) {
        fade_remaining_frames_.store(fade_total_frames_, std::memory_order_release);
        res = OH_AudioRenderer_Start(renderer_);
      }
    }
    if (res != AUDIOSTREAM_SUCCESS) {
      running_.store(false, std::memory_order_release);
      fill_.store(nullptr, std::memory_order_release);
      user_.store(nullptr, std::memory_order_release);
      return core::ErrorCode::audio_failed;
    }
    return {};
  }

  void stop() noexcept {
    {
      std::lock_guard<std::mutex> rlock(recovery_mutex_);
      running_.store(false, std::memory_order_release);
      paused_.store(false, std::memory_order_release);
      interrupted_.store(false, std::memory_order_release);
      recovery_action_ = RecoveryAction::none;
    }
    recovery_cv_.notify_all();

    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    stop_renderer_locked();
    fill_.store(nullptr, std::memory_order_release);
    user_.store(nullptr, std::memory_order_release);
  }

  core::Status pause() noexcept {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (!opened_ || renderer_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    if (!running_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire)) {
      return {};
    }
    const OH_AudioStream_Result res = OH_AudioRenderer_Pause(renderer_);
    if (res != AUDIOSTREAM_SUCCESS) {
      return core::ErrorCode::audio_failed;
    }
    paused_.store(true, std::memory_order_release);
    return {};
  }

  core::Status resume() noexcept {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (!opened_ || renderer_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    if (!running_.load(std::memory_order_acquire)) {
      return core::ErrorCode::not_ready;
    }
    fade_remaining_frames_.store(fade_total_frames_, std::memory_order_release);
    interrupted_.store(false, std::memory_order_release);
    const OH_AudioStream_Result res = OH_AudioRenderer_Start(renderer_);
    if (res != AUDIOSTREAM_SUCCESS) {
      return core::ErrorCode::audio_failed;
    }
    paused_.store(false, std::memory_order_release);
    return {};
  }

  core::Status flush() noexcept {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (!opened_ || renderer_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    const OH_AudioStream_Result res = OH_AudioRenderer_Flush(renderer_);
    if (res != AUDIOSTREAM_SUCCESS) {
      return core::ErrorCode::audio_failed;
    }
    fade_remaining_frames_.store(fade_total_frames_, std::memory_order_release);
    return {};
  }

  core::Status set_volume(float vol) noexcept {
    if (!std::isfinite(vol)) {
      return core::ErrorCode::invalid_argument;
    }
    const float clamped = std::clamp(vol, 0.0F, 1.0F);
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    volume_.store(clamped, std::memory_order_release);
    if (renderer_ != nullptr) {
      const OH_AudioStream_Result res = OH_AudioRenderer_SetVolume(renderer_, clamped);
      if (res != AUDIOSTREAM_SUCCESS) {
        return core::ErrorCode::audio_failed;
      }
    }
    return {};
  }

  float volume() const noexcept { return volume_.load(std::memory_order_acquire); }

  std::chrono::nanoseconds device_latency() const noexcept {
    return std::chrono::nanoseconds{latency_ns_.load(std::memory_order_acquire)};
  }

  hal::AudioOutputConfig format() const noexcept {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    return opened_ ? config_ : hal::AudioOutputConfig{};
  }

  void close() noexcept {
    stop();
    stop_recovery_thread();

    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    close_renderer_locked();
    i16_scratch_.clear();
    opened_ = false;
    use_i16_ = false;
    config_ = {};
    latency_ns_.store(0, std::memory_order_release);
  }

 private:
  enum class RecoveryAction : std::uint8_t {
    none = 0,
    rebuild,
    resume_after_interrupt,
  };

  bool open_renderer_with_format_locked(OH_AudioStream_SampleFormat sample_fmt,
                                        OH_AudioStream_LatencyMode latency_mode) noexcept {
    OH_AudioStreamBuilder* builder = nullptr;
    if (OH_AudioStreamBuilder_Create(&builder, AUDIOSTREAM_TYPE_RENDERER) != AUDIOSTREAM_SUCCESS ||
        builder == nullptr) {
      return false;
    }

    OH_AudioStreamBuilder_SetSamplingRate(builder, static_cast<std::int32_t>(config_.sample_rate));
    OH_AudioStreamBuilder_SetChannelCount(builder,
                                          static_cast<std::int32_t>(config_.channel_count));
    OH_AudioStreamBuilder_SetSampleFormat(builder, sample_fmt);
    OH_AudioStreamBuilder_SetEncodingType(builder, AUDIOSTREAM_ENCODING_TYPE_RAW);
    OH_AudioStreamBuilder_SetRendererInfo(builder, AUDIOSTREAM_USAGE_MOVIE);
    OH_AudioStreamBuilder_SetLatencyMode(builder, latency_mode);

    OH_AudioRenderer_Callbacks callbacks{};
    callbacks.OH_AudioRenderer_OnWriteData = &Impl::on_write_data_cb;
    callbacks.OH_AudioRenderer_OnStreamEvent = &Impl::on_stream_event_cb;
    callbacks.OH_AudioRenderer_OnInterruptEvent = &Impl::on_interrupt_event_cb;
    callbacks.OH_AudioRenderer_OnError = &Impl::on_error_cb;
    if (OH_AudioStreamBuilder_SetRendererCallback(builder, callbacks, this) !=
        AUDIOSTREAM_SUCCESS) {
      static_cast<void>(OH_AudioStreamBuilder_Destroy(builder));
      return false;
    }

    OH_AudioRenderer* renderer = nullptr;
    const OH_AudioStream_Result res = OH_AudioStreamBuilder_GenerateRenderer(builder, &renderer);
    static_cast<void>(OH_AudioStreamBuilder_Destroy(builder));
    if (res != AUDIOSTREAM_SUCCESS || renderer == nullptr) {
      return false;
    }

    OH_AudioStream_SampleFormat actual_fmt = sample_fmt;
    static_cast<void>(OH_AudioRenderer_GetSampleFormat(renderer, &actual_fmt));
    if (actual_fmt != AUDIOSTREAM_SAMPLE_F32LE && actual_fmt != AUDIOSTREAM_SAMPLE_S16LE) {
      static_cast<void>(OH_AudioRenderer_Release(renderer));
      return false;
    }

    static_cast<void>(OH_AudioRenderer_SetVolume(renderer, volume_.load(std::memory_order_acquire)));

    renderer_ = renderer;
    use_i16_ = (actual_fmt == AUDIOSTREAM_SAMPLE_S16LE);

    std::int32_t actual_rate = static_cast<std::int32_t>(config_.sample_rate);
    static_cast<void>(OH_AudioRenderer_GetSamplingRate(renderer_, &actual_rate));
    const std::int32_t eff_rate =
        actual_rate > 0 ? actual_rate : static_cast<std::int32_t>(config_.sample_rate);

    std::int32_t cb_frames = 0;
    static_cast<void>(OH_AudioRenderer_GetFrameSizeInCallback(renderer_, &cb_frames));
    const std::int32_t est_frames = cb_frames > 0 ? cb_frames * 2 : (eff_rate / 50);
    const std::int64_t est_latency_ns =
        static_cast<std::int64_t>(est_frames) * 1'000'000'000LL / static_cast<std::int64_t>(eff_rate);
    latency_ns_.store(std::max<std::int64_t>(0, est_latency_ns), std::memory_order_release);
    return true;
  }

  bool open_renderer_locked() noexcept {
    // 优先 F32LE + FAST 低延迟；设备不支持时依次降级至 NORMAL 或 S16LE。
    if (open_renderer_with_format_locked(AUDIOSTREAM_SAMPLE_F32LE, AUDIOSTREAM_LATENCY_MODE_FAST)) {
      return true;
    }
    if (open_renderer_with_format_locked(AUDIOSTREAM_SAMPLE_F32LE,
                                         AUDIOSTREAM_LATENCY_MODE_NORMAL)) {
      return true;
    }
    if (open_renderer_with_format_locked(AUDIOSTREAM_SAMPLE_S16LE, AUDIOSTREAM_LATENCY_MODE_FAST)) {
      return true;
    }
    return open_renderer_with_format_locked(AUDIOSTREAM_SAMPLE_S16LE,
                                            AUDIOSTREAM_LATENCY_MODE_NORMAL);
  }

  void stop_renderer_locked() noexcept {
    if (renderer_ == nullptr) {
      return;
    }
    OH_AudioStream_State state = AUDIOSTREAM_STATE_INVALID;
    if (OH_AudioRenderer_GetCurrentState(renderer_, &state) == AUDIOSTREAM_SUCCESS) {
      if (state == AUDIOSTREAM_STATE_RUNNING || state == AUDIOSTREAM_STATE_PAUSED) {
        static_cast<void>(OH_AudioRenderer_Stop(renderer_));
      }
    } else {
      static_cast<void>(OH_AudioRenderer_Stop(renderer_));
    }
  }

  void close_renderer_locked() noexcept {
    if (renderer_ != nullptr) {
      stop_renderer_locked();
      static_cast<void>(OH_AudioRenderer_Release(renderer_));
      renderer_ = nullptr;
    }
  }

  void start_recovery_thread_locked() {
    {
      std::lock_guard<std::mutex> rlock(recovery_mutex_);
      recovery_stop_ = false;
      recovery_action_ = RecoveryAction::none;
    }
    if (!recovery_thread_.joinable()) {
      recovery_thread_ = std::thread([this] { recovery_loop(); });
    }
  }

  void stop_recovery_thread() noexcept {
    try {
      {
        std::lock_guard<std::mutex> rlock(recovery_mutex_);
        recovery_stop_ = true;
        recovery_action_ = RecoveryAction::none;
      }
      recovery_cv_.notify_all();
      if (recovery_thread_.joinable()) {
        recovery_thread_.join();
      }
    } catch (...) {
      return;
    }
  }

  void schedule_recovery(RecoveryAction action) noexcept {
    {
      std::lock_guard<std::mutex> rlock(recovery_mutex_);
      // rebuild 优先级高于 resume_after_interrupt
      if (recovery_action_ != RecoveryAction::rebuild) {
        recovery_action_ = action;
      }
    }
    recovery_cv_.notify_one();
  }

  void recovery_loop() {
    for (;;) {
      RecoveryAction action = RecoveryAction::none;
      {
        std::unique_lock<std::mutex> rlock(recovery_mutex_);
        recovery_cv_.wait(rlock, [this] {
          return recovery_stop_ || recovery_action_ != RecoveryAction::none;
        });
        if (recovery_stop_) {
          return;
        }
        action = recovery_action_;
        recovery_action_ = RecoveryAction::none;
      }

      if (action == RecoveryAction::resume_after_interrupt) {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        if (opened_ && running_.load(std::memory_order_acquire) &&
            !paused_.load(std::memory_order_acquire) && renderer_ != nullptr) {
          fade_remaining_frames_.store(fade_total_frames_, std::memory_order_release);
          if (OH_AudioRenderer_Start(renderer_) == AUDIOSTREAM_SUCCESS) {
            continue;
          }
          // 恢复失败时回退到完整重建流程
          action = RecoveryAction::rebuild;
        } else {
          continue;
        }
      }

      // OHAudio 断连/错误自愈：严禁在回调线程内 Release/Stop；在恢复线程执行有界退避重建。
      bool recovered = false;
      for (const int delay_ms : kReconnectBackoffMs) {
        {
          std::unique_lock<std::mutex> rlock(recovery_mutex_);
          recovery_cv_.wait_for(rlock, std::chrono::milliseconds(delay_ms), [this] {
            return recovery_stop_ || !running_.load(std::memory_order_acquire);
          });
          if (recovery_stop_ || !running_.load(std::memory_order_acquire)) {
            break;
          }
        }

        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        if (!opened_ || !running_.load(std::memory_order_acquire)) {
          break;
        }
        close_renderer_locked();
        if (!open_renderer_locked()) {
          continue;
        }
        if (paused_.load(std::memory_order_acquire)) {
          recovered = true;
          break;
        }
        fade_remaining_frames_.store(fade_total_frames_, std::memory_order_release);
        if (OH_AudioRenderer_Start(renderer_) == AUDIOSTREAM_SUCCESS) {
          recovered = true;
          break;
        }
        close_renderer_locked();
      }

      if (!recovered) {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        if (running_.load(std::memory_order_acquire)) {
          close_renderer_locked();
          latency_ns_.store(0, std::memory_order_release);
        }
      }
    }
  }

  void update_latency_from_renderer(OH_AudioRenderer* renderer) noexcept {
    // 降低 GetTimestamp 调用频率，避免音频回调热路径额外 IPC 开销。
    if ((callback_count_.fetch_add(1U, std::memory_order_relaxed) % kTimestampPollStride) != 0U) {
      return;
    }
    std::int32_t rate = 0;
    if (OH_AudioRenderer_GetSamplingRate(renderer, &rate) != AUDIOSTREAM_SUCCESS || rate <= 0) {
      return;
    }
    std::int64_t frame_pos = 0;
    std::int64_t time_ns = 0;
    std::int64_t written = 0;
    if (OH_AudioRenderer_GetTimestamp(renderer, CLOCK_MONOTONIC, &frame_pos, &time_ns) ==
            AUDIOSTREAM_SUCCESS &&
        OH_AudioRenderer_GetFramesWritten(renderer, &written) == AUDIOSTREAM_SUCCESS) {
      const std::int64_t now_ns = monotonic_now_ns();
      if (written >= frame_pos && now_ns > 0) {
        const std::int64_t pending_frames = written - frame_pos;
        const std::int64_t pending_ns =
            pending_frames * 1'000'000'000LL / static_cast<std::int64_t>(rate);
        const std::int64_t total_ns = pending_ns + (time_ns - now_ns);
        if (total_ns >= 0 && total_ns < 2'000'000'000LL) {
          latency_ns_.store(total_ns, std::memory_order_release);
          return;
        }
      }
    }
  }

  void process_float_samples(float* out, std::size_t frames, std::size_t channels) noexcept {
    const std::size_t sample_count = frames * channels;
    const hal::AudioFillCallback fill = fill_.load(std::memory_order_acquire);
    void* user = user_.load(std::memory_order_acquire);
    if (fill != nullptr) {
      fill(user, std::span<float>(out, sample_count));
    } else {
      std::fill(out, out + sample_count, 0.0F);
    }

    std::uint32_t fade_rem = fade_remaining_frames_.load(std::memory_order_relaxed);
    const std::uint32_t fade_total = fade_total_frames_;
    for (std::size_t f = 0; f < frames; ++f) {
      float ramp = 1.0F;
      if (fade_rem > 0U && fade_total > 0U) {
        const std::uint32_t done = fade_total - fade_rem;
        ramp = static_cast<float>(done) / static_cast<float>(fade_total);
        --fade_rem;
      }
      const std::size_t base = f * channels;
      for (std::size_t c = 0; c < channels; ++c) {
        out[base + c] = soft_limit_sample(out[base + c] * ramp);
      }
    }
    fade_remaining_frames_.store(fade_rem, std::memory_order_relaxed);
  }

  std::int32_t on_write_data(OH_AudioRenderer* renderer, void* buffer,
                             std::int32_t length_bytes) noexcept {
    if (buffer == nullptr || length_bytes <= 0) {
      return 0;
    }
    const std::size_t channels = static_cast<std::size_t>(config_.channel_count);
    const std::size_t bytes_per_sample = use_i16_ ? sizeof(std::int16_t) : sizeof(float);
    const std::size_t frame_bytes = channels * bytes_per_sample;
    if (frame_bytes == 0U) {
      return 0;
    }
    const std::size_t frames = static_cast<std::size_t>(length_bytes) / frame_bytes;
    const std::size_t sample_count = frames * channels;

    if (!running_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire) ||
        interrupted_.load(std::memory_order_acquire)) {
      if (use_i16_) {
        std::fill_n(static_cast<std::int16_t*>(buffer), sample_count, std::int16_t{0});
      } else {
        std::fill_n(static_cast<float*>(buffer), sample_count, 0.0F);
      }
      return 0;
    }

    if (!use_i16_) {
      process_float_samples(static_cast<float*>(buffer), frames, channels);
    } else {
      auto* dst = static_cast<std::int16_t*>(buffer);
      const std::size_t chunk_cap_frames =
          channels > 0 ? (i16_scratch_.size() / channels) : 0U;
      if (chunk_cap_frames == 0U) {
        std::fill_n(dst, sample_count, std::int16_t{0});
      } else {
        std::size_t offset = 0;
        while (offset < frames) {
          const std::size_t chunk = std::min(chunk_cap_frames, frames - offset);
          process_float_samples(i16_scratch_.data(), chunk, channels);
          const std::size_t chunk_samples = chunk * channels;
          std::int16_t* dst_chunk = dst + offset * channels;
          for (std::size_t i = 0; i < chunk_samples; ++i) {
            dst_chunk[i] = float_to_s16(i16_scratch_[i]);
          }
          offset += chunk;
        }
      }
    }

    update_latency_from_renderer(renderer);
    return 0;
  }

  std::int32_t on_stream_event(OH_AudioStream_Event event) noexcept {
    if (event == AUDIOSTREAM_EVENT_ROUTING_CHANGED) {
      // 路由切换时重新应用淡入，避免切换瞬间爆音。
      fade_remaining_frames_.store(fade_total_frames_, std::memory_order_release);
    }
    return 0;
  }

  std::int32_t on_interrupt_event(OH_AudioInterrupt_ForceType /*type*/,
                                  OH_AudioInterrupt_Hint hint) noexcept {
    // 严格遵守 OHAudio 线程约束：绝不在回调内调用 Stop/Release/Start。
    switch (hint) {
      case AUDIOSTREAM_INTERRUPT_HINT_PAUSE:
      case AUDIOSTREAM_INTERRUPT_HINT_STOP:
        interrupted_.store(true, std::memory_order_release);
        break;
      case AUDIOSTREAM_INTERRUPT_HINT_RESUME:
        interrupted_.store(false, std::memory_order_release);
        if (running_.load(std::memory_order_acquire) &&
            !paused_.load(std::memory_order_acquire)) {
          schedule_recovery(RecoveryAction::resume_after_interrupt);
        }
        break;
      default:
        break;
    }
    return 0;
  }

  std::int32_t on_error(OH_AudioStream_Result error) noexcept {
    if (error != AUDIOSTREAM_SUCCESS && running_.load(std::memory_order_acquire)) {
      schedule_recovery(RecoveryAction::rebuild);
    }
    return 0;
  }

  static std::int32_t on_write_data_cb(OH_AudioRenderer* renderer, void* user_data, void* buffer,
                                       std::int32_t length) noexcept {
    auto* self = static_cast<Impl*>(user_data);
    return self != nullptr ? self->on_write_data(renderer, buffer, length) : 0;
  }

  static std::int32_t on_stream_event_cb(OH_AudioRenderer* /*renderer*/, void* user_data,
                                         OH_AudioStream_Event event) noexcept {
    auto* self = static_cast<Impl*>(user_data);
    return self != nullptr ? self->on_stream_event(event) : 0;
  }

  static std::int32_t on_interrupt_event_cb(OH_AudioRenderer* /*renderer*/, void* user_data,
                                            OH_AudioInterrupt_ForceType type,
                                            OH_AudioInterrupt_Hint hint) noexcept {
    auto* self = static_cast<Impl*>(user_data);
    return self != nullptr ? self->on_interrupt_event(type, hint) : 0;
  }

  static std::int32_t on_error_cb(OH_AudioRenderer* /*renderer*/, void* user_data,
                                  OH_AudioStream_Result error) noexcept {
    auto* self = static_cast<Impl*>(user_data);
    return self != nullptr ? self->on_error(error) : 0;
  }

  mutable std::mutex lifecycle_mutex_;
  OH_AudioRenderer* renderer_ = nullptr;
  hal::AudioOutputConfig config_{};
  bool opened_ = false;
  bool use_i16_ = false;
  std::uint32_t fade_total_frames_ = 240U;
  std::vector<float> i16_scratch_;

  std::atomic<bool> running_{false};
  std::atomic<bool> paused_{false};
  std::atomic<bool> interrupted_{false};
  std::atomic<float> volume_{1.0F};
  std::atomic<std::uint32_t> fade_remaining_frames_{0U};
  std::atomic<std::uint32_t> callback_count_{0U};
  std::atomic<hal::AudioFillCallback> fill_{nullptr};
  std::atomic<void*> user_{nullptr};
  std::atomic<std::int64_t> latency_ns_{0};

  std::mutex recovery_mutex_;
  std::condition_variable recovery_cv_;
  RecoveryAction recovery_action_ = RecoveryAction::none;
  bool recovery_stop_ = false;
  std::thread recovery_thread_;
};

OhosAudioOutput::OhosAudioOutput() : impl_(std::make_unique<Impl>()) {}
OhosAudioOutput::~OhosAudioOutput() = default;

core::Status OhosAudioOutput::open(const hal::AudioOutputConfig& config) {
  return impl_->open(config);
}
core::Status OhosAudioOutput::start(hal::AudioFillCallback fill, void* user) {
  return impl_->start(fill, user);
}
void OhosAudioOutput::stop() noexcept { impl_->stop(); }
std::chrono::nanoseconds OhosAudioOutput::device_latency() const noexcept {
  return impl_->device_latency();
}
hal::AudioOutputConfig OhosAudioOutput::format() const noexcept { return impl_->format(); }
void OhosAudioOutput::close() noexcept { impl_->close(); }
core::Status OhosAudioOutput::pause() noexcept { return impl_->pause(); }
core::Status OhosAudioOutput::resume() noexcept { return impl_->resume(); }
core::Status OhosAudioOutput::flush() noexcept { return impl_->flush(); }
core::Status OhosAudioOutput::set_volume(float volume) noexcept {
  return impl_->set_volume(volume);
}
float OhosAudioOutput::volume() const noexcept { return impl_->volume(); }

}  // namespace yacut::platform::ohos
