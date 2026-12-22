// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/ios/ios_audio_output.hpp"

#import <AVFoundation/AVFoundation.h>
#import <AudioToolbox/AudioQueue.h>
#import <AudioToolbox/AudioToolbox.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>

#include "yacut/platform/apple/apple_audio_layout.hpp"

namespace yacut::platform::ios {
namespace {

// 3 块 × 20ms = 60ms 队列缓冲：相比裸 RemoteIO 10ms 硬实时回调，AudioQueue 内置
// Apple AudioConverter 硬件重采样（兼容 44.1k/48k/蓝牙/模拟器）并吸收 GPU/硬解抖动，彻底消除欠载破音。
constexpr std::size_t kBufferCount = 3;
constexpr std::uint32_t kBufferDurationMs = 20;
constexpr std::uint32_t kMinBufferFrames = 512;
constexpr std::uint32_t kFadeInMs = 5;

AudioStreamBasicDescription make_interleaved_float_asbd(
    const hal::AudioOutputConfig& config) noexcept {
  AudioStreamBasicDescription desc{};
  desc.mSampleRate = static_cast<Float64>(config.sample_rate);
  desc.mFormatID = kAudioFormatLinearPCM;
  desc.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
  desc.mFramesPerPacket = 1;
  desc.mChannelsPerFrame = config.channel_count;
  desc.mBitsPerChannel = 32;
  desc.mBytesPerFrame = config.channel_count * static_cast<UInt32>(sizeof(float));
  desc.mBytesPerPacket = desc.mBytesPerFrame;
  return desc;
}

std::int64_t query_session_hw_latency_ns() noexcept {
  @autoreleasepool {
    AVAudioSession* session = [AVAudioSession sharedInstance];
    if (session == nil) {
      return 0;
    }
    const double total_sec =
        std::max(0.0, session.outputLatency) + std::max(0.0, session.IOBufferDuration);
    return static_cast<std::int64_t>(total_sec * 1'000'000'000.0);
  }
}

// 软膝限幅 + NaN/Inf 净化：<= 0.85 保持 1:1 透传，> 0.85 平滑 tanh 压缩至 [-0.985, +0.985]，
// 防止多轨混音或高音量增益在 iPhone 扬声器 DAC 处触发数字硬削波破音。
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

}  // namespace

class IosAudioOutput::Impl {
 public:
  Impl() = default;
  ~Impl() { close(); }

  core::Status open(const hal::AudioOutputConfig& config) {
    if (config.sample_rate == 0U || config.channel_count == 0U || config.channel_count > 8U) {
      return core::ErrorCode::invalid_argument;
    }
    close();

    {
      std::lock_guard<std::mutex> lock(lifecycle_mutex_);
      configure_audio_session_locked(config);
      if (!create_queue_locked(config)) {
        return core::ErrorCode::audio_failed;
      }
      config_ = config;
      opened_ = true;
      refresh_latency();
    }

    register_session_observers();
    return {};
  }

  core::Status start(hal::AudioFillCallback fill, void* user) {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (!opened_ || queue_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    if (fill == nullptr || running_.load(std::memory_order_acquire)) {
      return core::ErrorCode::invalid_argument;
    }

    @autoreleasepool {
      NSError* err = nil;
      [[AVAudioSession sharedInstance] setActive:YES error:&err];
    }
    refresh_latency();

    if (enqueue_and_start_locked(fill, user)) {
      return {};
    }

    // 音频队列可能已在系统挂起/路由异常后失效：原地重建一次再重试启动。
    dispose_queue_locked();
    configure_audio_session_locked(config_);
    if (create_queue_locked(config_)) {
      refresh_latency();
      if (enqueue_and_start_locked(fill, user)) {
        return {};
      }
    }
    fill_.store(nullptr, std::memory_order_release);
    user_.store(nullptr, std::memory_order_release);
    return core::ErrorCode::audio_failed;
  }

  void stop() noexcept {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    stop_locked();
  }

  std::chrono::nanoseconds device_latency() const noexcept {
    return std::chrono::nanoseconds{latency_ns_.load(std::memory_order_acquire)};
  }

  hal::AudioOutputConfig format() const noexcept {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    return opened_ ? config_ : hal::AudioOutputConfig{};
  }

  void close() noexcept {
    // 必须先摘除通知监听并排空在途回调，再拿 lifecycle_mutex_ 销毁队列，杜绝锁序反转或 UAF。
    remove_session_observers();
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    stop_locked();
    dispose_queue_locked();
    buffer_frames_ = 0U;
    buffer_bytes_ = 0U;
    queued_latency_ns_.store(0, std::memory_order_release);
    last_hw_sample_rate_ = 0.0;
    opened_ = false;
    config_ = {};
    latency_ns_.store(0, std::memory_order_release);
  }

 private:
  struct ObserverGate {
    std::mutex mutex;
    Impl* owner = nullptr;
  };

  void configure_audio_session_locked(const hal::AudioOutputConfig& config) noexcept {
    @autoreleasepool {
      AVAudioSession* session = [AVAudioSession sharedInstance];
      NSError* err = nil;
      [session setCategory:AVAudioSessionCategoryPlayback
                      mode:AVAudioSessionModeMoviePlayback
                   options:0
                     error:&err];
      err = nil;
      [session setPreferredSampleRate:static_cast<double>(config.sample_rate) error:&err];
      err = nil;
      [session setActive:YES error:&err];
      const double hw_rate = session.sampleRate;
      if (hw_rate > 0.0) {
        last_hw_sample_rate_ = hw_rate;
      }
    }
  }

  bool create_queue_locked(const hal::AudioOutputConfig& config) noexcept {
    const AudioStreamBasicDescription asbd = make_interleaved_float_asbd(config);
    AudioQueueRef queue = nullptr;
    // inCallbackRunLoop 传 nullptr：由 AudioToolbox 内部专用高优先级音频线程调度，不受主线程 UI 阻塞。
    if (AudioQueueNewOutput(&asbd, &Impl::audio_callback, this, nullptr, nullptr, 0, &queue) !=
            noErr ||
        queue == nullptr) {
      return false;
    }

    if (config.channel_count > 2U || config.channel_layout.mask != 0U) {
      const AudioChannelLayout acl = apple::to_apple_channel_layout(config.effective_layout());
      (void)AudioQueueSetProperty(queue, kAudioQueueProperty_ChannelLayout, &acl,
                                  static_cast<UInt32>(sizeof(acl)));
    }

    const std::uint32_t frames =
        std::max(kMinBufferFrames, (config.sample_rate * kBufferDurationMs) / 1000U);
    const UInt32 bytes = frames * asbd.mBytesPerFrame;

    std::array<AudioQueueBufferRef, kBufferCount> buffers{};
    for (std::size_t idx = 0; idx < kBufferCount; ++idx) {
      if (AudioQueueAllocateBuffer(queue, bytes, &buffers[idx]) != noErr ||
          buffers[idx] == nullptr) {
        (void)AudioQueueDispose(queue, true);
        return false;
      }
    }

    queue_ = queue;
    buffers_ = buffers;
    buffer_frames_ = frames;
    buffer_bytes_ = bytes;
    fade_total_frames_ =
        std::max<std::uint32_t>(1U, (config.sample_rate * kFadeInMs) / 1000U);
    queued_latency_ns_.store(
        static_cast<std::int64_t>(
            static_cast<long double>(static_cast<std::uint64_t>(frames) * kBufferCount) *
            1'000'000'000.0L / static_cast<long double>(config.sample_rate)),
        std::memory_order_release);
    return true;
  }

  void stop_locked() noexcept {
    if (!opened_ || queue_ == nullptr || !running_.load(std::memory_order_acquire)) {
      return;
    }
    running_.store(false, std::memory_order_release);
    interrupted_.store(false, std::memory_order_release);
    // inImmediate = true 同步停止，保证返回后不会再有进行中的回调访问 fill_/user_。
    (void)AudioQueueStop(queue_, true);
    (void)AudioQueueReset(queue_);
    fill_.store(nullptr, std::memory_order_release);
    user_.store(nullptr, std::memory_order_release);
  }

  void dispose_queue_locked() noexcept {
    running_.store(false, std::memory_order_release);
    interrupted_.store(false, std::memory_order_release);
    if (queue_ != nullptr) {
      (void)AudioQueueStop(queue_, true);
      (void)AudioQueueDispose(queue_, true);
      queue_ = nullptr;
    }
    buffers_.fill(nullptr);
  }

  bool enqueue_and_start_locked(hal::AudioFillCallback fill, void* user) noexcept {
    if (queue_ == nullptr || fill == nullptr) {
      return false;
    }
    fill_.store(fill, std::memory_order_release);
    user_.store(user, std::memory_order_release);
    interrupted_.store(false, std::memory_order_release);
    fade_remaining_frames_.store(fade_total_frames_, std::memory_order_release);
    running_.store(true, std::memory_order_release);

    for (AudioQueueBufferRef buffer : buffers_) {
      fill_and_process_buffer(buffer);
      if (AudioQueueEnqueueBuffer(queue_, buffer, 0, nullptr) != noErr) {
        running_.store(false, std::memory_order_release);
        (void)AudioQueueReset(queue_);
        return false;
      }
    }

    if (AudioQueueStart(queue_, nullptr) != noErr) {
      running_.store(false, std::memory_order_release);
      (void)AudioQueueReset(queue_);
      return false;
    }
    return true;
  }

  void rebuild_and_restart_locked(bool restart_if_running) noexcept {
    if (!opened_) {
      return;
    }
    const bool was_running = running_.load(std::memory_order_acquire);
    const hal::AudioFillCallback saved_fill = fill_.load(std::memory_order_acquire);
    void* saved_user = user_.load(std::memory_order_acquire);

    dispose_queue_locked();
    configure_audio_session_locked(config_);
    if (!create_queue_locked(config_)) {
      fill_.store(nullptr, std::memory_order_release);
      user_.store(nullptr, std::memory_order_release);
      return;
    }
    refresh_latency();

    if (restart_if_running && was_running && saved_fill != nullptr) {
      if (!enqueue_and_start_locked(saved_fill, saved_user)) {
        fill_.store(nullptr, std::memory_order_release);
        user_.store(nullptr, std::memory_order_release);
      }
    }
  }

  void refresh_latency() noexcept {
    const std::int64_t hw_ns = std::max<std::int64_t>(0, query_session_hw_latency_ns());
    latency_ns_.store(hw_ns + queued_latency_ns_.load(std::memory_order_acquire),
                      std::memory_order_release);
  }

  void fill_and_process_buffer(AudioQueueBufferRef buffer) noexcept {
    if (buffer == nullptr || buffer->mAudioData == nullptr) {
      return;
    }
    auto* out = static_cast<float*>(buffer->mAudioData);
    const std::size_t channels = static_cast<std::size_t>(config_.channel_count);
    const std::size_t frames = static_cast<std::size_t>(buffer_frames_);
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
    buffer->mAudioDataByteSize = buffer_bytes_;
  }

  void handle_interruption(NSNotification* note) noexcept {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (!opened_ || queue_ == nullptr) {
      return;
    }
    NSNumber* type_num = note.userInfo[AVAudioSessionInterruptionTypeKey];
    if (type_num == nil) {
      return;
    }
    const auto type = static_cast<AVAudioSessionInterruptionType>(type_num.unsignedIntegerValue);
    if (type == AVAudioSessionInterruptionTypeBegan) {
      if (running_.load(std::memory_order_acquire)) {
        interrupted_.store(true, std::memory_order_release);
        (void)AudioQueuePause(queue_);
      }
    } else if (type == AVAudioSessionInterruptionTypeEnded) {
      if (interrupted_.exchange(false, std::memory_order_acq_rel) &&
          running_.load(std::memory_order_acquire)) {
        @autoreleasepool {
          NSError* err = nil;
          [[AVAudioSession sharedInstance] setActive:YES error:&err];
        }
        refresh_latency();
        fade_remaining_frames_.store(fade_total_frames_, std::memory_order_release);
        if (AudioQueueStart(queue_, nullptr) != noErr) {
          rebuild_and_restart_locked(/*restart_if_running=*/true);
        }
      }
    }
  }

  void handle_route_change(NSNotification* note) noexcept {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (!opened_) {
      return;
    }

    AVAudioSessionRouteChangeReason reason = AVAudioSessionRouteChangeReasonUnknown;
    NSNumber* reason_num = note.userInfo[AVAudioSessionRouteChangeReasonKey];
    if (reason_num != nil) {
      reason = static_cast<AVAudioSessionRouteChangeReason>(reason_num.unsignedIntegerValue);
    }

    double hw_rate = 0.0;
    @autoreleasepool {
      hw_rate = [AVAudioSession sharedInstance].sampleRate;
    }
    const bool rate_changed =
        (hw_rate > 0.0 && last_hw_sample_rate_ > 0.0 && std::fabs(hw_rate - last_hw_sample_rate_) > 1.0);
    if (hw_rate > 0.0) {
      last_hw_sample_rate_ = hw_rate;
    }

    refresh_latency();

    const bool old_device_unavailable =
        (reason == AVAudioSessionRouteChangeReasonOldDeviceUnavailable);
    if (!old_device_unavailable && !rate_changed) {
      return;
    }

    if (!running_.load(std::memory_order_acquire) || interrupted_.load(std::memory_order_acquire)) {
      return;
    }

    // 拔出耳机/蓝牙断连或硬件采样率切换：施加 5ms 淡入防爆音，必要时唤醒或重建停滞的 AudioQueue。
    fade_remaining_frames_.store(fade_total_frames_, std::memory_order_release);
    @autoreleasepool {
      NSError* err = nil;
      [[AVAudioSession sharedInstance] setActive:YES error:&err];
    }
    refresh_latency();

    if (queue_ == nullptr) {
      rebuild_and_restart_locked(/*restart_if_running=*/true);
      return;
    }

    UInt32 is_running = 0;
    UInt32 prop_size = sizeof(is_running);
    const OSStatus prop_st =
        AudioQueueGetProperty(queue_, kAudioQueueProperty_IsRunning, &is_running, &prop_size);
    if (prop_st != noErr || is_running == 0U) {
      if (AudioQueueStart(queue_, nullptr) != noErr) {
        rebuild_and_restart_locked(/*restart_if_running=*/true);
      }
    }
  }

  void handle_media_services_reset() noexcept {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    // mediaserverd 重启后原有 AudioQueue 实例彻底失效：销毁旧队列、重建 AVAudioSession 与队列，
    // 若先前在播放则带 5ms 淡入自动无缝重启。
    rebuild_and_restart_locked(/*restart_if_running=*/true);
  }

  void register_session_observers() noexcept {
    auto gate = std::make_shared<ObserverGate>();
    gate->owner = this;
    observer_gate_ = gate;

    @autoreleasepool {
      NSNotificationCenter* nc = [NSNotificationCenter defaultCenter];
      AVAudioSession* session = [AVAudioSession sharedInstance];
      interruption_obs_ = [nc addObserverForName:AVAudioSessionInterruptionNotification
                                          object:session
                                           queue:nil
                                      usingBlock:^(NSNotification* note) {
                                        std::lock_guard<std::mutex> glock(gate->mutex);
                                        if (gate->owner != nullptr) {
                                          gate->owner->handle_interruption(note);
                                        }
                                      }];
      route_obs_ = [nc addObserverForName:AVAudioSessionRouteChangeNotification
                                   object:session
                                    queue:nil
                               usingBlock:^(NSNotification* note) {
                                 std::lock_guard<std::mutex> glock(gate->mutex);
                                 if (gate->owner != nullptr) {
                                   gate->owner->handle_route_change(note);
                                 }
                               }];
      media_reset_obs_ = [nc addObserverForName:AVAudioSessionMediaServicesWereResetNotification
                                         object:session
                                          queue:nil
                                     usingBlock:^(NSNotification* /*note*/) {
                                       std::lock_guard<std::mutex> glock(gate->mutex);
                                       if (gate->owner != nullptr) {
                                         gate->owner->handle_media_services_reset();
                                       }
                                     }];
    }
  }

  void remove_session_observers() noexcept {
    if (observer_gate_ != nullptr) {
      std::lock_guard<std::mutex> glock(observer_gate_->mutex);
      observer_gate_->owner = nullptr;
    }
    @autoreleasepool {
      NSNotificationCenter* nc = [NSNotificationCenter defaultCenter];
      if (interruption_obs_ != nil) {
        [nc removeObserver:interruption_obs_];
        interruption_obs_ = nil;
      }
      if (route_obs_ != nil) {
        [nc removeObserver:route_obs_];
        route_obs_ = nil;
      }
      if (media_reset_obs_ != nil) {
        [nc removeObserver:media_reset_obs_];
        media_reset_obs_ = nil;
      }
    }
    observer_gate_.reset();
  }

  static void audio_callback(void* user_data, AudioQueueRef queue, AudioQueueBufferRef buffer) {
    auto* self = static_cast<Impl*>(user_data);
    if (self == nullptr || !self->running_.load(std::memory_order_acquire)) {
      return;
    }
    self->fill_and_process_buffer(buffer);
    (void)AudioQueueEnqueueBuffer(queue, buffer, 0, nullptr);
  }

  mutable std::mutex lifecycle_mutex_;
  std::shared_ptr<ObserverGate> observer_gate_;
  AudioQueueRef queue_ = nullptr;
  std::array<AudioQueueBufferRef, kBufferCount> buffers_{};
  std::uint32_t buffer_frames_ = 0U;
  UInt32 buffer_bytes_ = 0U;
  std::uint32_t fade_total_frames_ = 240U;
  std::atomic<std::int64_t> queued_latency_ns_{0};
  double last_hw_sample_rate_ = 0.0;
  hal::AudioOutputConfig config_{};
  bool opened_ = false;
  std::atomic<bool> running_{false};
  std::atomic<bool> interrupted_{false};
  std::atomic<std::uint32_t> fade_remaining_frames_{0U};
  std::atomic<hal::AudioFillCallback> fill_{nullptr};
  std::atomic<void*> user_{nullptr};
  std::atomic<std::int64_t> latency_ns_{0};
  id<NSObject> interruption_obs_ = nil;
  id<NSObject> route_obs_ = nil;
  id<NSObject> media_reset_obs_ = nil;
};

IosAudioOutput::IosAudioOutput() : impl_(std::make_unique<Impl>()) {}
IosAudioOutput::~IosAudioOutput() = default;

core::Status IosAudioOutput::open(const hal::AudioOutputConfig& config) {
  return impl_->open(config);
}
core::Status IosAudioOutput::start(hal::AudioFillCallback fill, void* user) {
  return impl_->start(fill, user);
}
void IosAudioOutput::stop() noexcept { impl_->stop(); }
std::chrono::nanoseconds IosAudioOutput::device_latency() const noexcept {
  return impl_->device_latency();
}
hal::AudioOutputConfig IosAudioOutput::format() const noexcept { return impl_->format(); }
void IosAudioOutput::close() noexcept { impl_->close(); }

}  // namespace yacut::platform::ios
