// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/macos/coreaudio_output.hpp"

#include <AudioToolbox/AudioQueue.h>
#include <CoreAudio/CoreAudio.h>
#include <CoreAudio/CoreAudioTypes.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>

#include "yacut/platform/apple/apple_audio_layout.hpp"

namespace yacut::platform::macos {
namespace {

constexpr std::size_t kBufferCount = 3;
// 单块缓冲约 15ms，3 块合计 ~45ms，兼顾抗抖动与低延迟。
constexpr std::uint32_t kBufferDurationMs = 15;
constexpr std::uint32_t kMinBufferFrames = 256;

AudioStreamBasicDescription make_float_asbd(const hal::AudioOutputConfig& config) noexcept {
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

std::int64_t query_hardware_latency_ns() noexcept {
  AudioDeviceID device_id = kAudioObjectUnknown;
  UInt32 size = sizeof(device_id);
  const AudioObjectPropertyAddress default_addr{
      kAudioHardwarePropertyDefaultOutputDevice,
      kAudioObjectPropertyScopeGlobal,
      kAudioObjectPropertyElementMain,
  };
  if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &default_addr, 0, nullptr, &size,
                                 &device_id) != noErr ||
      device_id == kAudioObjectUnknown) {
    return 0;
  }

  Float64 nominal_rate = 0.0;
  size = sizeof(nominal_rate);
  const AudioObjectPropertyAddress rate_addr{
      kAudioDevicePropertyNominalSampleRate,
      kAudioObjectPropertyScopeGlobal,
      kAudioObjectPropertyElementMain,
  };
  if (AudioObjectGetPropertyData(device_id, &rate_addr, 0, nullptr, &size, &nominal_rate) !=
          noErr ||
      nominal_rate <= 0.0) {
    return 0;
  }

  UInt32 latency_frames = 0;
  size = sizeof(latency_frames);
  const AudioObjectPropertyAddress latency_addr{
      kAudioDevicePropertyLatency,
      kAudioDevicePropertyScopeOutput,
      kAudioObjectPropertyElementMain,
  };
  (void)AudioObjectGetPropertyData(device_id, &latency_addr, 0, nullptr, &size, &latency_frames);

  UInt32 safety_offset = 0;
  size = sizeof(safety_offset);
  const AudioObjectPropertyAddress safety_addr{
      kAudioDevicePropertySafetyOffset,
      kAudioDevicePropertyScopeOutput,
      kAudioObjectPropertyElementMain,
  };
  (void)AudioObjectGetPropertyData(device_id, &safety_addr, 0, nullptr, &size, &safety_offset);

  UInt32 io_buffer_frames = 0;
  size = sizeof(io_buffer_frames);
  const AudioObjectPropertyAddress buffer_addr{
      kAudioDevicePropertyBufferFrameSize,
      kAudioDevicePropertyScopeOutput,
      kAudioObjectPropertyElementMain,
  };
  (void)AudioObjectGetPropertyData(device_id, &buffer_addr, 0, nullptr, &size, &io_buffer_frames);

  const std::uint64_t total_frames =
      static_cast<std::uint64_t>(latency_frames) + safety_offset + io_buffer_frames;
  return static_cast<std::int64_t>(static_cast<long double>(total_frames) * 1'000'000'000.0L /
                                   static_cast<long double>(nominal_rate));
}

}  // namespace

class DesktopAudioOutput::Impl {
 public:
  Impl() = default;
  ~Impl() { close(); }

  core::Status open(const hal::AudioOutputConfig& config) {
    if (config.sample_rate == 0 || config.channel_count == 0 || config.channel_count > 8) {
      return core::ErrorCode::invalid_argument;
    }
    close();

    {
      std::lock_guard<std::mutex> lock(lifecycle_mutex_);
      if (!create_queue_locked(config)) {
        return core::ErrorCode::audio_failed;
      }
      config_ = config;
      opened_ = true;
      refresh_latency();
    }

    register_device_listener();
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

    refresh_latency();
    if (enqueue_and_start_locked(fill, user)) {
      return {};
    }

    // 休眠唤醒或声卡热插拔后 AudioQueueStart 可能失败：原地销毁并重建 AudioQueue 重试一次。
    dispose_queue_locked();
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
    unregister_device_listener();
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    stop_locked();
    dispose_queue_locked();
    buffer_frames_ = 0;
    buffer_bytes_ = 0;
    queued_latency_ns_.store(0, std::memory_order_release);
    opened_ = false;
    fill_.store(nullptr, std::memory_order_release);
    user_.store(nullptr, std::memory_order_release);
    latency_ns_.store(0, std::memory_order_release);
  }

 private:
  bool create_queue_locked(const hal::AudioOutputConfig& config) noexcept {
    const AudioStreamBasicDescription asbd = make_float_asbd(config);
    AudioQueueRef queue = nullptr;
    // inCallbackRunLoop 传 nullptr：让 AudioToolbox 在内部专用音频线程调度回调，
    // 不依赖宿主 RunLoop，也不与 UI 主线程互相阻塞。
    const OSStatus status =
        AudioQueueNewOutput(&asbd, &Impl::audio_callback, this, nullptr, nullptr, 0, &queue);
    if (status != noErr || queue == nullptr) {
      return false;
    }

    if (config.channel_count > 2 || config.channel_layout.mask != 0) {
      const AudioChannelLayout acl = apple::to_apple_channel_layout(config.effective_layout());
      (void)AudioQueueSetProperty(queue, kAudioQueueProperty_ChannelLayout, &acl,
                                  static_cast<UInt32>(sizeof(acl)));
    }

    const std::uint32_t frames =
        std::max(kMinBufferFrames, (config.sample_rate * kBufferDurationMs) / 1000U);
    const UInt32 bytes = frames * asbd.mBytesPerFrame;

    std::array<AudioQueueBufferRef, kBufferCount> buffers{};
    for (std::size_t index = 0; index < kBufferCount; ++index) {
      if (AudioQueueAllocateBuffer(queue, bytes, &buffers[index]) != noErr ||
          buffers[index] == nullptr) {
        (void)AudioQueueDispose(queue, true);
        return false;
      }
    }

    queue_ = queue;
    buffers_ = buffers;
    buffer_frames_ = frames;
    buffer_bytes_ = bytes;
    queued_latency_ns_.store(
        static_cast<std::int64_t>(
            static_cast<long double>(static_cast<std::uint64_t>(frames) * kBufferCount) *
            1'000'000'000.0L / static_cast<long double>(config.sample_rate)),
        std::memory_order_release);
    return true;
  }

  bool enqueue_and_start_locked(hal::AudioFillCallback fill, void* user) noexcept {
    if (queue_ == nullptr || fill == nullptr) {
      return false;
    }
    fill_.store(fill, std::memory_order_release);
    user_.store(user, std::memory_order_release);
    running_.store(true, std::memory_order_release);

    const std::size_t sample_count =
        static_cast<std::size_t>(buffer_frames_) * static_cast<std::size_t>(config_.channel_count);
    for (AudioQueueBufferRef buffer : buffers_) {
      fill(user, std::span<float>(static_cast<float*>(buffer->mAudioData), sample_count));
      buffer->mAudioDataByteSize = buffer_bytes_;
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

  void stop_locked() noexcept {
    if (!opened_ || queue_ == nullptr || !running_.load(std::memory_order_acquire)) {
      return;
    }
    running_.store(false, std::memory_order_release);
    // inImmediate = true：同步停止，保证返回前不会再有进行中的回调访问 fill_/user_。
    (void)AudioQueueStop(queue_, true);
    (void)AudioQueueReset(queue_);
  }

  void dispose_queue_locked() noexcept {
    running_.store(false, std::memory_order_release);
    if (queue_ != nullptr) {
      (void)AudioQueueStop(queue_, true);
      (void)AudioQueueDispose(queue_, true);
      queue_ = nullptr;
    }
    buffers_.fill(nullptr);
  }

  void refresh_latency() noexcept {
    const std::int64_t hw_ns = std::max<std::int64_t>(0, query_hardware_latency_ns());
    latency_ns_.store(hw_ns + queued_latency_ns_.load(std::memory_order_acquire),
                      std::memory_order_release);
  }

  void register_device_listener() noexcept {
    if (device_listener_registered_) {
      return;
    }
    const AudioObjectPropertyAddress default_addr{
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain,
    };
    if (AudioObjectAddPropertyListener(kAudioObjectSystemObject, &default_addr,
                                       &Impl::default_device_changed, this) == noErr) {
      device_listener_registered_ = true;
    }
  }

  void unregister_device_listener() noexcept {
    if (!device_listener_registered_) {
      return;
    }
    const AudioObjectPropertyAddress default_addr{
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain,
    };
    (void)AudioObjectRemovePropertyListener(kAudioObjectSystemObject, &default_addr,
                                            &Impl::default_device_changed, this);
    device_listener_registered_ = false;
  }

  static OSStatus default_device_changed(AudioObjectID /*object_id*/, UInt32 /*num_addresses*/,
                                         const AudioObjectPropertyAddress* /*addresses*/,
                                         void* client_data) {
    auto* self = static_cast<Impl*>(client_data);
    if (self != nullptr) {
      self->refresh_latency();
    }
    return noErr;
  }

  static void audio_callback(void* user_data, AudioQueueRef queue, AudioQueueBufferRef buffer) {
    auto* self = static_cast<Impl*>(user_data);
    if (self == nullptr || !self->running_.load(std::memory_order_acquire)) {
      return;
    }
    const hal::AudioFillCallback fill = self->fill_.load(std::memory_order_acquire);
    void* user = self->user_.load(std::memory_order_acquire);
    const std::size_t sample_count = static_cast<std::size_t>(self->buffer_frames_) *
                                     static_cast<std::size_t>(self->config_.channel_count);
    if (fill != nullptr) {
      fill(user, std::span<float>(static_cast<float*>(buffer->mAudioData), sample_count));
    } else {
      std::fill(static_cast<float*>(buffer->mAudioData),
                static_cast<float*>(buffer->mAudioData) + sample_count, 0.0F);
    }
    buffer->mAudioDataByteSize = self->buffer_bytes_;
    (void)AudioQueueEnqueueBuffer(queue, buffer, 0, nullptr);
  }

  mutable std::mutex lifecycle_mutex_;
  AudioQueueRef queue_ = nullptr;
  std::array<AudioQueueBufferRef, kBufferCount> buffers_{};
  std::uint32_t buffer_frames_ = 0;
  UInt32 buffer_bytes_ = 0;
  hal::AudioOutputConfig config_{};
  std::atomic<std::int64_t> queued_latency_ns_{0};
  std::atomic<std::int64_t> latency_ns_{0};
  std::atomic<bool> running_{false};
  bool opened_ = false;
  bool device_listener_registered_ = false;
  std::atomic<hal::AudioFillCallback> fill_{nullptr};
  std::atomic<void*> user_{nullptr};
};

DesktopAudioOutput::DesktopAudioOutput() : impl_(std::make_unique<Impl>()) {}
DesktopAudioOutput::~DesktopAudioOutput() = default;

core::Status DesktopAudioOutput::open(const hal::AudioOutputConfig& config) {
  return impl_->open(config);
}
core::Status DesktopAudioOutput::start(hal::AudioFillCallback fill, void* user) {
  return impl_->start(fill, user);
}
void DesktopAudioOutput::stop() noexcept { impl_->stop(); }
std::chrono::nanoseconds DesktopAudioOutput::device_latency() const noexcept {
  return impl_->device_latency();
}
hal::AudioOutputConfig DesktopAudioOutput::format() const noexcept { return impl_->format(); }
void DesktopAudioOutput::close() noexcept { impl_->close(); }

}  // namespace yacut::platform::macos
