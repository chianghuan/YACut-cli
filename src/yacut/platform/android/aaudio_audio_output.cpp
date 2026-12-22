// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/android/aaudio_audio_output.hpp"

#include <aaudio/AAudio.h>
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

namespace yacut::platform::android {
namespace {

constexpr std::uint32_t kFadeInMs = 5U;
constexpr std::int64_t kStateWaitTimeoutNs = 200'000'000LL;  // 200 ms
constexpr std::array<int, 3> kReconnectBackoffMs = {50, 150, 300};
constexpr std::size_t kScratchFallbackFrames = 4096U;

// 软膝限幅 + NaN/Inf 净化（与 IosAudioOutput 保持完全一致曲线）：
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

class AAudioOutput::Impl {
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

    if (!open_stream_locked()) {
      config_ = {};
      i16_scratch_.clear();
      return core::ErrorCode::audio_failed;
    }

    opened_ = true;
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

    if (stream_ == nullptr) {
      if (!open_stream_locked()) {
        latency_ns_.store(0, std::memory_order_release);
        return core::ErrorCode::audio_failed;
      }
    }

    fill_.store(fill, std::memory_order_release);
    user_.store(user, std::memory_order_release);
    fade_remaining_frames_.store(fade_total_frames_, std::memory_order_release);
    running_.store(true, std::memory_order_release);

    aaudio_result_t res = AAudioStream_requestStart(stream_);
    if (res != AAUDIO_OK) {
      // 流可能已在休眠/路由切换中失效：原地重建一次再重试启动。
      close_stream_locked();
      if (open_stream_locked()) {
        fade_remaining_frames_.store(fade_total_frames_, std::memory_order_release);
        res = AAudioStream_requestStart(stream_);
      }
    }
    if (res != AAUDIO_OK) {
      running_.store(false, std::memory_order_release);
      fill_.store(nullptr, std::memory_order_release);
      user_.store(nullptr, std::memory_order_release);
      return core::ErrorCode::audio_failed;
    }
    return {};
  }

  void stop() noexcept {
    // 先通知恢复线程取消任何等待中的退避重试，再拿 lifecycle_mutex_ 停止流，避免死锁。
    {
      std::lock_guard<std::mutex> rlock(recovery_mutex_);
      running_.store(false, std::memory_order_release);
      disconnect_pending_ = false;
    }
    recovery_cv_.notify_all();

    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    stop_stream_locked();
    fill_.store(nullptr, std::memory_order_release);
    user_.store(nullptr, std::memory_order_release);
  }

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
    close_stream_locked();
    i16_scratch_.clear();
    opened_ = false;
    use_i16_ = false;
    config_ = {};
    latency_ns_.store(0, std::memory_order_release);
  }

 private:
  bool open_stream_with_format_locked(aaudio_format_t pcm_format,
                                      aaudio_performance_mode_t perf_mode) noexcept {
    AAudioStreamBuilder* builder = nullptr;
    if (AAudio_createStreamBuilder(&builder) != AAUDIO_OK || builder == nullptr) {
      return false;
    }

    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setSampleRate(builder, static_cast<std::int32_t>(config_.sample_rate));
    AAudioStreamBuilder_setChannelCount(builder, static_cast<std::int32_t>(config_.channel_count));
    AAudioStreamBuilder_setFormat(builder, pcm_format);
    AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setPerformanceMode(builder, perf_mode);
    AAudioStreamBuilder_setDataCallback(builder, &Impl::data_callback, this);
    AAudioStreamBuilder_setErrorCallback(builder, &Impl::error_callback, this);

    AAudioStream* stream = nullptr;
    const aaudio_result_t res = AAudioStreamBuilder_openStream(builder, &stream);
    static_cast<void>(AAudioStreamBuilder_delete(builder));
    if (res != AAUDIO_OK || stream == nullptr) {
      return false;
    }

    const std::int32_t actual_format = AAudioStream_getFormat(stream);
    if (actual_format != AAUDIO_FORMAT_PCM_FLOAT && actual_format != AAUDIO_FORMAT_PCM_I16) {
      static_cast<void>(AAudioStream_close(stream));
      return false;
    }

    // 目标缓冲大小设为 2 × burst（兼顾低延迟与抗抖动，限制在容量范围内）。
    const std::int32_t burst = std::max<std::int32_t>(1, AAudioStream_getFramesPerBurst(stream));
    const std::int32_t capacity = AAudioStream_getBufferCapacityInFrames(stream);
    if (capacity > 0) {
      const std::int32_t target_buf = std::min(capacity, burst * 2);
      static_cast<void>(AAudioStream_setBufferSizeInFrames(stream, target_buf));
    }

    stream_ = stream;
    use_i16_ = (actual_format == AAUDIO_FORMAT_PCM_I16);

    const std::int32_t actual_rate = AAudioStream_getSampleRate(stream_);
    const std::int32_t eff_rate =
        actual_rate > 0 ? actual_rate : static_cast<std::int32_t>(config_.sample_rate);
    const std::int32_t buf_frames =
        std::max<std::int32_t>(burst, AAudioStream_getBufferSizeInFrames(stream_));
    const std::int64_t est_latency_ns =
        static_cast<std::int64_t>(buf_frames) * 1'000'000'000LL / static_cast<std::int64_t>(eff_rate);
    latency_ns_.store(std::max<std::int64_t>(0, est_latency_ns), std::memory_order_release);
    return true;
  }

  bool open_stream_locked() noexcept {
    // 优先 float32 + LOW_LATENCY；若特定设备/模拟器不支持则依次降级 perf mode 或 PCM_I16。
    if (open_stream_with_format_locked(AAUDIO_FORMAT_PCM_FLOAT,
                                       AAUDIO_PERFORMANCE_MODE_LOW_LATENCY)) {
      return true;
    }
    if (open_stream_with_format_locked(AAUDIO_FORMAT_PCM_FLOAT, AAUDIO_PERFORMANCE_MODE_NONE)) {
      return true;
    }
    if (open_stream_with_format_locked(AAUDIO_FORMAT_PCM_I16,
                                       AAUDIO_PERFORMANCE_MODE_LOW_LATENCY)) {
      return true;
    }
    return open_stream_with_format_locked(AAUDIO_FORMAT_PCM_I16, AAUDIO_PERFORMANCE_MODE_NONE);
  }

  void stop_stream_locked() noexcept {
    if (stream_ == nullptr) {
      return;
    }
    const aaudio_stream_state_t cur_state = AAudioStream_getState(stream_);
    if (cur_state == AAUDIO_STREAM_STATE_STARTED || cur_state == AAUDIO_STREAM_STATE_STARTING) {
      static_cast<void>(AAudioStream_requestStop(stream_));
      aaudio_stream_state_t next_state = cur_state;
      static_cast<void>(AAudioStream_waitForStateChange(stream_, cur_state, &next_state,
                                                        kStateWaitTimeoutNs));
    }
  }

  void close_stream_locked() noexcept {
    if (stream_ != nullptr) {
      stop_stream_locked();
      static_cast<void>(AAudioStream_close(stream_));
      stream_ = nullptr;
    }
  }

  void start_recovery_thread_locked() {
    {
      std::lock_guard<std::mutex> rlock(recovery_mutex_);
      recovery_stop_ = false;
      disconnect_pending_ = false;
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
        disconnect_pending_ = false;
      }
      recovery_cv_.notify_all();
      if (recovery_thread_.joinable()) {
        recovery_thread_.join();
      }
    } catch (...) {
      return;
    }
  }

  void recovery_loop() {
    for (;;) {
      {
        std::unique_lock<std::mutex> rlock(recovery_mutex_);
        recovery_cv_.wait(rlock, [this] { return recovery_stop_ || disconnect_pending_; });
        if (recovery_stop_) {
          return;
        }
        disconnect_pending_ = false;
      }

      // AAudio 断连自愈：严禁在 error_callback 线程内 close；在本恢复线程执行有界退避重建。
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
        close_stream_locked();
        if (!open_stream_locked()) {
          continue;
        }
        fade_remaining_frames_.store(fade_total_frames_, std::memory_order_release);
        if (AAudioStream_requestStart(stream_) == AAUDIO_OK) {
          recovered = true;
          break;
        }
        close_stream_locked();
      }

      if (!recovered) {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        if (running_.load(std::memory_order_acquire)) {
          // 全部重试失败（如无可用输出设备）：干净释放流，交由 PlaybackClock 切墙钟静音兜底。
          close_stream_locked();
          latency_ns_.store(0, std::memory_order_release);
        }
      }
    }
  }

  void update_latency_from_stream(AAudioStream* stream) noexcept {
    const std::int32_t rate = AAudioStream_getSampleRate(stream);
    if (rate <= 0) {
      return;
    }
    std::int64_t frame_pos = 0;
    std::int64_t time_ns = 0;
    if (AAudioStream_getTimestamp(stream, CLOCK_MONOTONIC, &frame_pos, &time_ns) == AAUDIO_OK) {
      const std::int64_t written = AAudioStream_getFramesWritten(stream);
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
    const std::int32_t buf_frames = AAudioStream_getBufferSizeInFrames(stream);
    if (buf_frames > 0) {
      const std::int64_t est_ns =
          static_cast<std::int64_t>(buf_frames) * 1'000'000'000LL / static_cast<std::int64_t>(rate);
      latency_ns_.store(est_ns, std::memory_order_release);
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

  aaudio_data_callback_result_t on_data(AAudioStream* stream, void* audio_data,
                                        std::int32_t num_frames) noexcept {
    if (audio_data == nullptr || num_frames <= 0) {
      return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }
    const std::size_t channels = static_cast<std::size_t>(config_.channel_count);
    const std::size_t frames = static_cast<std::size_t>(num_frames);
    const std::size_t sample_count = frames * channels;

    if (!running_.load(std::memory_order_acquire)) {
      if (use_i16_) {
        std::fill_n(static_cast<std::int16_t*>(audio_data), sample_count, std::int16_t{0});
      } else {
        std::fill_n(static_cast<float*>(audio_data), sample_count, 0.0F);
      }
      return AAUDIO_CALLBACK_RESULT_STOP;
    }

    if (!use_i16_) {
      process_float_samples(static_cast<float*>(audio_data), frames, channels);
    } else {
      auto* dst = static_cast<std::int16_t*>(audio_data);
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

    update_latency_from_stream(stream);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
  }

  void on_error(aaudio_result_t error) noexcept {
    // 严格遵守 AAudio 约束：绝不在此回调线程调用 AAudioStream_close / requestStop！
    if (error == AAUDIO_ERROR_DISCONNECTED || error < 0) {
      if (running_.load(std::memory_order_acquire)) {
        {
          std::lock_guard<std::mutex> rlock(recovery_mutex_);
          disconnect_pending_ = true;
        }
        recovery_cv_.notify_one();
      }
    }
  }

  static aaudio_data_callback_result_t data_callback(AAudioStream* stream, void* user_data,
                                                     void* audio_data,
                                                     std::int32_t num_frames) noexcept {
    auto* self = static_cast<Impl*>(user_data);
    if (self == nullptr) {
      return AAUDIO_CALLBACK_RESULT_STOP;
    }
    return self->on_data(stream, audio_data, num_frames);
  }

  static void error_callback(AAudioStream* /*stream*/, void* user_data,
                             aaudio_result_t error) noexcept {
    auto* self = static_cast<Impl*>(user_data);
    if (self != nullptr) {
      self->on_error(error);
    }
  }

  mutable std::mutex lifecycle_mutex_;
  AAudioStream* stream_ = nullptr;
  hal::AudioOutputConfig config_{};
  bool opened_ = false;
  bool use_i16_ = false;
  std::uint32_t fade_total_frames_ = 240U;
  std::vector<float> i16_scratch_;

  std::atomic<bool> running_{false};
  std::atomic<std::uint32_t> fade_remaining_frames_{0U};
  std::atomic<hal::AudioFillCallback> fill_{nullptr};
  std::atomic<void*> user_{nullptr};
  std::atomic<std::int64_t> latency_ns_{0};

  std::mutex recovery_mutex_;
  std::condition_variable recovery_cv_;
  bool disconnect_pending_ = false;
  bool recovery_stop_ = false;
  std::thread recovery_thread_;
};

AAudioOutput::AAudioOutput() : impl_(std::make_unique<Impl>()) {}
AAudioOutput::~AAudioOutput() = default;

core::Status AAudioOutput::open(const hal::AudioOutputConfig& config) {
  return impl_->open(config);
}
core::Status AAudioOutput::start(hal::AudioFillCallback fill, void* user) {
  return impl_->start(fill, user);
}
void AAudioOutput::stop() noexcept { impl_->stop(); }
std::chrono::nanoseconds AAudioOutput::device_latency() const noexcept {
  return impl_->device_latency();
}
hal::AudioOutputConfig AAudioOutput::format() const noexcept { return impl_->format(); }
void AAudioOutput::close() noexcept { impl_->close(); }

}  // namespace yacut::platform::android
