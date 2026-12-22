// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/windows/wasapi_audio_output.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <ksmedia.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <span>
#include <thread>

#include "yacut/platform/windows/win32_com.hpp"

namespace yacut::platform::windows {
namespace {

#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
constexpr DWORD kStreamFlagAutoConvertPcm = 0x80000000U;
#else
constexpr DWORD kStreamFlagAutoConvertPcm = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM;
#endif

#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
constexpr DWORD kStreamFlagSrcDefaultQuality = 0x08000000U;
#else
constexpr DWORD kStreamFlagSrcDefaultQuality = AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
#endif

#ifndef AUDCLNT_E_DEVICE_INVALIDATED
constexpr HRESULT kAudclntDeviceInvalidated = static_cast<HRESULT>(0x88890004UL);
#else
constexpr HRESULT kAudclntDeviceInvalidated = AUDCLNT_E_DEVICE_INVALIDATED;
#endif

#ifndef AUDCLNT_E_SERVICE_NOT_RUNNING
constexpr HRESULT kAudclntServiceNotRunning = static_cast<HRESULT>(0x88890010UL);
#else
constexpr HRESULT kAudclntServiceNotRunning = AUDCLNT_E_SERVICE_NOT_RUNNING;
#endif

inline bool is_device_lost_hr(HRESULT hr) noexcept {
  return hr == kAudclntDeviceInvalidated || hr == kAudclntServiceNotRunning;
}

// 音频端点失效后的有界退避重试间隔（最多 3 次，总计 <= 500ms，期间响应 stop/close 立即中断）。
constexpr std::array<DWORD, 3> kRecoveryBackoffMs = {50U, 150U, 300U};

// 标准 COM / WASAPI GUID（独立定义以避免 MinGW 与 MSVC 之间 __uuidof / uuid 库差异）。
constexpr GUID kClsidMmDeviceEnumerator = {
    0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}};
constexpr GUID kIidImmDeviceEnumerator = {
    0xa95664d2, 0x9614, 0x4f35, {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}};
constexpr GUID kIidIAudioClient = {
    0x1cb9ad4c, 0xdbfa, 0x4c32, {0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2}};
constexpr GUID kIidIAudioRenderClient = {
    0xf294acfc, 0x3146, 0x4483, {0xa7, 0xbf, 0xad, 0xdc, 0xa7, 0xc2, 0x60, 0xe2}};
constexpr GUID kSubtypeIeeeFloat = {
    0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

// 请求 40ms 共享模式硬件缓冲（单位 100ns REFTIME）。
constexpr REFERENCE_TIME kRequestedBufferDuration = 400'000;

static_assert(core::channel_bit::front_left == SPEAKER_FRONT_LEFT);
static_assert(core::channel_bit::front_right == SPEAKER_FRONT_RIGHT);
static_assert(core::channel_bit::front_center == SPEAKER_FRONT_CENTER);
static_assert(core::channel_bit::low_frequency == SPEAKER_LOW_FREQUENCY);
static_assert(core::channel_bit::back_left == SPEAKER_BACK_LEFT);
static_assert(core::channel_bit::back_right == SPEAKER_BACK_RIGHT);
static_assert(core::channel_bit::side_left == SPEAKER_SIDE_LEFT);
static_assert(core::channel_bit::side_right == SPEAKER_SIDE_RIGHT);

WAVEFORMATEXTENSIBLE make_float_format(const hal::AudioOutputConfig& config) noexcept {
  WAVEFORMATEXTENSIBLE fmt{};
  fmt.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
  fmt.Format.nChannels = static_cast<WORD>(config.channel_count);
  fmt.Format.nSamplesPerSec = static_cast<DWORD>(config.sample_rate);
  fmt.Format.wBitsPerSample = 32;
  fmt.Format.nBlockAlign = static_cast<WORD>(config.channel_count * sizeof(float));
  fmt.Format.nAvgBytesPerSec = fmt.Format.nSamplesPerSec * fmt.Format.nBlockAlign;
  fmt.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
  fmt.Samples.wValidBitsPerSample = 32;
  fmt.dwChannelMask = static_cast<DWORD>(config.effective_layout().effective_mask());
  fmt.SubFormat = kSubtypeIeeeFloat;
  return fmt;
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

    control_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (control_event_ == nullptr) {
      return core::ErrorCode::audio_failed;
    }

    config_ = config;
    quit_ = false;
    open_done_ = false;
    open_status_ = core::ErrorCode::audio_failed;

    thread_ = std::thread([this] { run(); });

    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait(lock, [this] { return open_done_; });
    const core::Status status = open_status_;
    lock.unlock();

    if (!status.ok()) {
      close();
      return status;
    }
    opened_ = true;
    return {};
  }

  core::Status start(hal::AudioFillCallback fill, void* user) {
    if (!opened_) {
      return core::ErrorCode::not_ready;
    }
    if (fill == nullptr) {
      return core::ErrorCode::invalid_argument;
    }

    std::unique_lock<std::mutex> lock(mutex_);
    if (running_) {
      return core::ErrorCode::invalid_argument;
    }
    fill_ = fill;
    user_ = user;
    pending_cmd_ = Cmd::start;
    cmd_done_ = false;
    SetEvent(control_event_);
    cv_.wait(lock, [this] { return cmd_done_; });
    return cmd_status_;
  }

  void stop() noexcept {
    if (!opened_) {
      return;
    }
    std::unique_lock<std::mutex> lock(mutex_);
    if (!running_) {
      return;
    }
    pending_cmd_ = Cmd::stop;
    cmd_done_ = false;
    SetEvent(control_event_);
    cv_.wait(lock, [this] { return cmd_done_; });
  }

  std::chrono::nanoseconds device_latency() const noexcept {
    return std::chrono::nanoseconds{latency_ns_.load(std::memory_order_acquire)};
  }

  hal::AudioOutputConfig format() const noexcept {
    return opened_ ? config_ : hal::AudioOutputConfig{};
  }

  void close() noexcept {
    if (thread_.joinable()) {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        quit_ = true;
        pending_cmd_ = Cmd::close;
      }
      if (control_event_ != nullptr) {
        SetEvent(control_event_);
      }
      thread_.join();
    }
    if (control_event_ != nullptr) {
      CloseHandle(control_event_);
      control_event_ = nullptr;
    }
    opened_ = false;
    running_ = false;
    fill_ = nullptr;
    user_ = nullptr;
    latency_ns_.store(0, std::memory_order_release);
  }

 private:
  enum class Cmd : std::uint8_t { none, start, stop, close };

  void run() {
    ComScope com_scope;

    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IMMDevice> device;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> render_client;
    HANDLE audio_event = nullptr;
    UINT32 buffer_frames = 0;

    auto teardown_endpoint = [&]() noexcept {
      if (client) {
        (void)client->Stop();
      }
      render_client.reset();
      client.reset();
      device.reset();
      enumerator.reset();
      if (audio_event != nullptr) {
        CloseHandle(audio_event);
        audio_event = nullptr;
      }
      buffer_frames = 0;
    };

    auto open_endpoint = [&]() noexcept -> bool {
      teardown_endpoint();

      if (FAILED(CoCreateInstance(kClsidMmDeviceEnumerator, nullptr, CLSCTX_ALL,
                                  kIidImmDeviceEnumerator,
                                  reinterpret_cast<void**>(enumerator.put()))) ||
          !enumerator) {
        teardown_endpoint();
        return false;
      }

      if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.put())) || !device) {
        teardown_endpoint();
        return false;
      }

      if (FAILED(device->Activate(kIidIAudioClient, CLSCTX_ALL, nullptr,
                                  reinterpret_cast<void**>(client.put()))) ||
          !client) {
        teardown_endpoint();
        return false;
      }

      WAVEFORMATEXTENSIBLE wf = make_float_format(config_);
      const DWORD stream_flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | kStreamFlagAutoConvertPcm |
                                 kStreamFlagSrcDefaultQuality;
      if (FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, stream_flags,
                                    kRequestedBufferDuration, 0, &wf.Format, nullptr))) {
        teardown_endpoint();
        return false;
      }

      audio_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      if (audio_event == nullptr || FAILED(client->SetEventHandle(audio_event))) {
        teardown_endpoint();
        return false;
      }

      if (FAILED(client->GetBufferSize(&buffer_frames)) || buffer_frames == 0) {
        teardown_endpoint();
        return false;
      }

      if (FAILED(client->GetService(kIidIAudioRenderClient,
                                    reinterpret_cast<void**>(render_client.put()))) ||
          !render_client) {
        teardown_endpoint();
        return false;
      }

      REFERENCE_TIME stream_latency = 0;
      (void)client->GetStreamLatency(&stream_latency);
      const std::int64_t buffer_ns = static_cast<std::int64_t>(
          static_cast<long double>(buffer_frames) * 1'000'000'000.0L /
          static_cast<long double>(config_.sample_rate));
      const std::int64_t total_latency_ns =
          std::max<std::int64_t>(0, static_cast<std::int64_t>(stream_latency) * 100) + buffer_ns;
      latency_ns_.store(total_latency_ns, std::memory_order_release);
      return true;
    };

    const auto fail_open = [&]() {
      teardown_endpoint();
      {
        std::lock_guard<std::mutex> lock(mutex_);
        open_status_ = core::ErrorCode::audio_failed;
        open_done_ = true;
      }
      cv_.notify_all();
    };

    if (!com_scope.ok() || !open_endpoint()) {
      fail_open();
      return;
    }

    {
      std::lock_guard<std::mutex> lock(mutex_);
      open_status_ = core::Status{};
      open_done_ = true;
    }
    cv_.notify_all();

    auto fill_available = [&](UINT32 frames_to_write, hal::AudioFillCallback cb,
                              void* user) noexcept -> HRESULT {
      if (frames_to_write == 0 || cb == nullptr) {
        return S_OK;
      }
      if (!render_client) {
        return kAudclntDeviceInvalidated;
      }
      BYTE* raw = nullptr;
      const HRESULT get_hr = render_client->GetBuffer(frames_to_write, &raw);
      if (FAILED(get_hr)) {
        return get_hr;
      }
      if (raw == nullptr) {
        (void)render_client->ReleaseBuffer(0, 0);
        return E_POINTER;
      }
      const std::size_t sample_count =
          static_cast<std::size_t>(frames_to_write) * static_cast<std::size_t>(config_.channel_count);
      cb(user, std::span<float>(reinterpret_cast<float*>(raw), sample_count));
      return render_client->ReleaseBuffer(frames_to_write, 0);
    };

    auto should_abort_recovery = [&]() noexcept -> bool {
      std::lock_guard<std::mutex> lock(mutex_);
      return quit_ || pending_cmd_ == Cmd::close || pending_cmd_ == Cmd::stop;
    };

    auto recover_and_start = [&](hal::AudioFillCallback cb, void* user) noexcept -> bool {
      // 严禁在旧 COM 接口未释放前重开：先彻底释放旧对象，再按有界退避重枚举默认端点。
      teardown_endpoint();
      for (const DWORD delay_ms : kRecoveryBackoffMs) {
        if (should_abort_recovery()) {
          return false;
        }
        (void)WaitForSingleObject(control_event_, delay_ms);
        if (should_abort_recovery()) {
          return false;
        }
        if (!open_endpoint()) {
          continue;
        }
        (void)client->Reset();
        const HRESULT fill_hr = fill_available(buffer_frames, cb, user);
        if (FAILED(fill_hr)) {
          teardown_endpoint();
          continue;
        }
        if (SUCCEEDED(client->Start())) {
          return true;
        }
        teardown_endpoint();
      }
      return false;
    };

    bool active = false;
    int consecutive_errors = 0;
    hal::AudioFillCallback active_fill = nullptr;
    void* active_user = nullptr;

    for (;;) {
      // 处理挂起控制命令。
      Cmd cmd = Cmd::none;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (quit_ || pending_cmd_ == Cmd::close) {
          break;
        }
        cmd = pending_cmd_;
        pending_cmd_ = Cmd::none;
        if (cmd == Cmd::start) {
          active_fill = fill_;
          active_user = user_;
        }
      }

      if (cmd == Cmd::start) {
        core::Status start_status{};
        if (!active) {
          HRESULT hr = S_OK;
          if (!client) {
            hr = open_endpoint() ? S_OK : kAudclntDeviceInvalidated;
          }
          if (SUCCEEDED(hr)) {
            (void)client->Reset();
            hr = fill_available(buffer_frames, active_fill, active_user);
            if (SUCCEEDED(hr)) {
              hr = client->Start();
            }
          }
          if (SUCCEEDED(hr)) {
            active = true;
            consecutive_errors = 0;
          } else if (is_device_lost_hr(hr) && recover_and_start(active_fill, active_user)) {
            active = true;
            consecutive_errors = 0;
          } else {
            if (is_device_lost_hr(hr)) {
              teardown_endpoint();
              latency_ns_.store(0, std::memory_order_release);
            }
            start_status = core::ErrorCode::audio_failed;
          }
        }
        {
          std::lock_guard<std::mutex> lock(mutex_);
          running_ = active;
          cmd_status_ = start_status;
          cmd_done_ = true;
        }
        cv_.notify_all();
      } else if (cmd == Cmd::stop) {
        if (active) {
          if (client) {
            (void)client->Stop();
            (void)client->Reset();
          }
          active = false;
        }
        {
          std::lock_guard<std::mutex> lock(mutex_);
          running_ = false;
          cmd_status_ = {};
          cmd_done_ = true;
        }
        cv_.notify_all();
      }

      if (!active) {
        (void)WaitForSingleObject(control_event_, INFINITE);
        continue;
      }

      if (!client || audio_event == nullptr) {
        teardown_endpoint();
        active = false;
        latency_ns_.store(0, std::memory_order_release);
        std::lock_guard<std::mutex> lock(mutex_);
        running_ = false;
        continue;
      }

      HANDLE handles[2] = {control_event_, audio_event};
      const DWORD waited = WaitForMultipleObjects(2, handles, FALSE, 100);
      if (waited == WAIT_OBJECT_0) {
        continue;  // 收到控制命令（stop / close）
      }
      if (waited == WAIT_FAILED) {
        teardown_endpoint();
        active = false;
        latency_ns_.store(0, std::memory_order_release);
        std::lock_guard<std::mutex> lock(mutex_);
        running_ = false;
        continue;
      }
      if (waited == WAIT_OBJECT_0 + 1 || waited == WAIT_TIMEOUT) {
        UINT32 padding = 0;
        HRESULT hr = client->GetCurrentPadding(&padding);
        if (SUCCEEDED(hr) && padding < buffer_frames) {
          hr = fill_available(buffer_frames - padding, active_fill, active_user);
        }
        if (SUCCEEDED(hr)) {
          consecutive_errors = 0;
        } else if (is_device_lost_hr(hr)) {
          if (recover_and_start(active_fill, active_user)) {
            consecutive_errors = 0;
          } else {
            // 全部重试失败或收到停机命令：彻底清理旧 COM 接口并退出活跃态，绝不空转音频线程。
            teardown_endpoint();
            active = false;
            consecutive_errors = 0;
            latency_ns_.store(0, std::memory_order_release);
            std::lock_guard<std::mutex> lock(mutex_);
            running_ = false;
          }
        } else if (++consecutive_errors >= 5) {
          // 连续不可恢复错误：退避降级停摆，防止音频事件持续触发导致线程空转。
          teardown_endpoint();
          active = false;
          consecutive_errors = 0;
          latency_ns_.store(0, std::memory_order_release);
          std::lock_guard<std::mutex> lock(mutex_);
          running_ = false;
        }
      }
    }

    teardown_endpoint();
  }

  hal::AudioOutputConfig config_{};
  std::atomic<std::int64_t> latency_ns_{0};
  HANDLE control_event_ = nullptr;
  std::thread thread_;

  std::mutex mutex_;
  std::condition_variable cv_;
  bool opened_ = false;
  bool running_ = false;
  bool quit_ = false;
  bool open_done_ = false;
  core::Status open_status_{};
  Cmd pending_cmd_ = Cmd::none;
  bool cmd_done_ = false;
  core::Status cmd_status_{};
  hal::AudioFillCallback fill_ = nullptr;
  void* user_ = nullptr;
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

}  // namespace yacut::platform::windows
