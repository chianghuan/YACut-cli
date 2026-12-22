// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/linux/alsa_audio_output.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <cerrno>
#include <dlfcn.h>
#endif

namespace yacut::platform::linux_platform {
namespace {

#if defined(__linux__)

struct snd_pcm_t;

// ALSA PCM 稳定 C ABI 常量（libasound.so.2 自 1.0 起保持 ABI 兼容）。
constexpr int kAlsaStreamPlayback = 0;         // SND_PCM_STREAM_PLAYBACK
constexpr int kAlsaAccessRwInterleaved = 3;    // SND_PCM_ACCESS_RW_INTERLEAVED
constexpr int kAlsaFormatS16Le = 2;            // SND_PCM_FORMAT_S16_LE
constexpr int kAlsaFormatFloatLe = 14;         // SND_PCM_FORMAT_FLOAT_LE
constexpr unsigned int kTargetLatencyUs = 40000U;  // 40 ms 缓冲
constexpr std::uint32_t kPeriodMs = 10U;           // 10 ms 拉取周期
constexpr int kMaxSuspendResumeRetries = 50;       // -ESTRPIPE 轮询 snd_pcm_resume 上限（约 500ms）
constexpr int kMaxWriteRetriesPerPeriod = 8;       // 单周期内欠载/信号重试上限
constexpr std::array<int, 3> kReopenBackoffMs = {50, 150, 300};

struct AlsaApi {
  void* lib = nullptr;
  int (*pcm_open)(snd_pcm_t**, const char*, int, int) = nullptr;
  int (*pcm_close)(snd_pcm_t*) = nullptr;
  int (*pcm_set_params)(snd_pcm_t*, int, int, unsigned int, unsigned int, int,
                        unsigned int) = nullptr;
  int (*pcm_prepare)(snd_pcm_t*) = nullptr;
  int (*pcm_resume)(snd_pcm_t*) = nullptr;
  int (*pcm_drop)(snd_pcm_t*) = nullptr;
  int (*pcm_delay)(snd_pcm_t*, long*) = nullptr;
  long (*pcm_writei)(snd_pcm_t*, const void*, unsigned long) = nullptr;
  int (*pcm_recover)(snd_pcm_t*, int, int) = nullptr;

  template <typename Fn>
  static bool load_sym(void* handle, const char* symbol, Fn& out) noexcept {
    void* raw = dlsym(handle, symbol);
    if (raw == nullptr) {
      return false;
    }
    static_assert(sizeof(out) == sizeof(raw));
    // NOLINTNEXTLINE(bugprone-bitwise-pointer-cast) — POSIX dlsym void* to typed fn ptr
    std::memcpy(static_cast<void*>(&out), static_cast<const void*>(&raw), sizeof(Fn));
    return true;
  }

  bool load() noexcept {
    if (lib != nullptr) {
      return true;
    }
    lib = dlopen("libasound.so.2", RTLD_LAZY | RTLD_LOCAL);
    if (lib == nullptr) {
      lib = dlopen("libasound.so", RTLD_LAZY | RTLD_LOCAL);
    }
    if (lib == nullptr) {
      return false;
    }
    const bool ok = load_sym(lib, "snd_pcm_open", pcm_open) &&
                    load_sym(lib, "snd_pcm_close", pcm_close) &&
                    load_sym(lib, "snd_pcm_set_params", pcm_set_params) &&
                    load_sym(lib, "snd_pcm_prepare", pcm_prepare) &&
                    load_sym(lib, "snd_pcm_drop", pcm_drop) &&
                    load_sym(lib, "snd_pcm_delay", pcm_delay) &&
                    load_sym(lib, "snd_pcm_writei", pcm_writei) &&
                    load_sym(lib, "snd_pcm_recover", pcm_recover);
    if (!ok) {
      unload();
      return false;
    }
    // snd_pcm_resume 用于 -ESTRPIPE 系统休眠恢复；若极端环境缺失则允许回退到 snd_pcm_prepare。
    (void)load_sym(lib, "snd_pcm_resume", pcm_resume);
    return true;
  }

  void unload() noexcept {
    if (lib != nullptr) {
      dlclose(lib);
      lib = nullptr;
    }
    pcm_open = nullptr;
    pcm_close = nullptr;
    pcm_set_params = nullptr;
    pcm_prepare = nullptr;
    pcm_resume = nullptr;
    pcm_drop = nullptr;
    pcm_delay = nullptr;
    pcm_writei = nullptr;
    pcm_recover = nullptr;
  }
};

inline std::int16_t float_to_s16(float sample) noexcept {
  const float clamped = std::clamp(sample, -1.0F, 1.0F);
  return static_cast<std::int16_t>(std::lrint(clamped * 32767.0F));
}

#endif  // defined(__linux__)

}  // namespace

class LinuxAlsaAudioOutput::Impl {
 public:
  ~Impl() { close(); }

  core::Status open(const hal::AudioOutputConfig& config) {
    if (config.sample_rate == 0 || config.channel_count == 0 || config.channel_count > 8U) {
      return core::ErrorCode::invalid_argument;
    }
    if (!config.channel_layout.unspecified() &&
        (!config.channel_layout.valid() ||
         config.channel_layout.channels != config.channel_count)) {
      return core::ErrorCode::invalid_argument;
    }
#if !defined(__linux__)
    (void)config;
    return core::ErrorCode::audio_failed;
#else
    close();
    if (!api_.load()) {
      return core::ErrorCode::audio_failed;
    }

    snd_pcm_t* handle = nullptr;
    bool use_s16 = false;
    if (!open_pcm_device(config, handle, use_s16)) {
      api_.unload();
      return core::ErrorCode::audio_failed;
    }

    pcm_ = handle;
    use_s16_ = use_s16;
    config_ = config;
    config_.channel_layout = config.effective_layout();
    latency_ns_.store(static_cast<std::int64_t>(kTargetLatencyUs) * 1000LL,
                      std::memory_order_release);
    opened_ = true;
    return {};
#endif
  }

  core::Status start(hal::AudioFillCallback fill, void* user) {
#if !defined(__linux__)
    (void)fill;
    (void)user;
    return core::ErrorCode::audio_failed;
#else
    if (!opened_) {
      return core::ErrorCode::not_ready;
    }
    if (fill == nullptr || running_.load(std::memory_order_acquire)) {
      return core::ErrorCode::invalid_argument;
    }
    if (device_thread_.joinable()) {
      device_thread_.join();
    }

    if (pcm_ == nullptr) {
      if (!open_pcm_device(config_, pcm_, use_s16_)) {
        latency_ns_.store(0, std::memory_order_release);
        return core::ErrorCode::audio_failed;
      }
      latency_ns_.store(static_cast<std::int64_t>(kTargetLatencyUs) * 1000LL,
                        std::memory_order_release);
    }

    int prep_err = api_.pcm_prepare(pcm_);
    if (prep_err < 0) {
      if (prep_err == -ENODEV || prep_err == -EBADFD) {
        close_pcm_handle();
        if (!open_pcm_device(config_, pcm_, use_s16_) || api_.pcm_prepare(pcm_) < 0) {
          close_pcm_handle();
          latency_ns_.store(0, std::memory_order_release);
          return core::ErrorCode::audio_failed;
        }
        latency_ns_.store(static_cast<std::int64_t>(kTargetLatencyUs) * 1000LL,
                          std::memory_order_release);
      } else {
        return core::ErrorCode::audio_failed;
      }
    }

    const std::size_t period_frames =
        std::max<std::size_t>(128U, (static_cast<std::size_t>(config_.sample_rate) * kPeriodMs) /
                                        1000U);
    float_buf_.assign(period_frames * config_.channel_count, 0.0F);
    // 预分配 S16 转换缓冲，避免运行期重开设备降级 S16_LE 时在音频线程内触发堆分配。
    s16_buf_.assign(period_frames * config_.channel_count, 0);

    fill_ = fill;
    user_ = user;
    period_frames_ = period_frames;
    running_.store(true, std::memory_order_release);
    device_thread_ = std::thread([this] { run_device_loop(); });
    return {};
#endif
  }

  void stop() noexcept {
#if defined(__linux__)
    try {
      {
        std::lock_guard<std::mutex> lock(sleep_mutex_);
        running_.store(false, std::memory_order_release);
      }
      sleep_cv_.notify_all();
      if (device_thread_.joinable()) {
        device_thread_.join();
      }
      if (pcm_ != nullptr && api_.pcm_drop != nullptr) {
        (void)api_.pcm_drop(pcm_);
      }
      fill_ = nullptr;
      user_ = nullptr;
    } catch (...) {
      running_.store(false, std::memory_order_release);
      fill_ = nullptr;
      user_ = nullptr;
      return;
    }
#endif
  }

  std::chrono::nanoseconds device_latency() const noexcept {
    return std::chrono::nanoseconds{latency_ns_.load(std::memory_order_acquire)};
  }

  hal::AudioOutputConfig format() const noexcept {
    return opened_ ? config_ : hal::AudioOutputConfig{};
  }

  void close() noexcept {
    stop();
#if defined(__linux__)
    if (pcm_ != nullptr && api_.pcm_close != nullptr) {
      (void)api_.pcm_close(pcm_);
      pcm_ = nullptr;
    }
    api_.unload();
    float_buf_.clear();
    s16_buf_.clear();
    use_s16_ = false;
    opened_ = false;
    config_ = hal::AudioOutputConfig{};
    latency_ns_.store(0, std::memory_order_release);
#endif
  }

 private:
#if defined(__linux__)
  bool open_pcm_device(const hal::AudioOutputConfig& cfg, snd_pcm_t*& out_pcm,
                       bool& out_use_s16) noexcept {
    const char* env_dev = std::getenv("YACUT_ALSA_DEVICE");
    const char* device_name = (env_dev != nullptr && env_dev[0] != '\0') ? env_dev : "default";

    snd_pcm_t* handle = nullptr;
    if (api_.pcm_open(&handle, device_name, kAlsaStreamPlayback, 0) < 0 || handle == nullptr) {
      return false;
    }

    bool use_s16 = false;
    int err = api_.pcm_set_params(handle, kAlsaFormatFloatLe, kAlsaAccessRwInterleaved,
                                  cfg.channel_count, cfg.sample_rate, /*soft_resample=*/1,
                                  kTargetLatencyUs);
    if (err < 0) {
      err = api_.pcm_set_params(handle, kAlsaFormatS16Le, kAlsaAccessRwInterleaved,
                                cfg.channel_count, cfg.sample_rate, /*soft_resample=*/1,
                                kTargetLatencyUs);
      if (err < 0) {
        (void)api_.pcm_close(handle);
        return false;
      }
      use_s16 = true;
    }

    out_pcm = handle;
    out_use_s16 = use_s16;
    return true;
  }

  void close_pcm_handle() noexcept {
    if (pcm_ != nullptr && api_.pcm_close != nullptr) {
      (void)api_.pcm_close(pcm_);
      pcm_ = nullptr;
    }
  }

  bool sleep_interruptible(std::chrono::milliseconds duration) {
    std::unique_lock<std::mutex> lock(sleep_mutex_);
    sleep_cv_.wait_for(lock, duration, [this] {
      return !running_.load(std::memory_order_acquire);
    });
    return running_.load(std::memory_order_acquire);
  }

  // -ESTRPIPE 系统休眠恢复：有界轮询 snd_pcm_resume，若返回 -ENOSYS 或失败则回落 snd_pcm_prepare。
  int recover_suspend() {
    int res = -ENOSYS;
    if (api_.pcm_resume != nullptr) {
      for (int attempt = 0;
           attempt < kMaxSuspendResumeRetries && running_.load(std::memory_order_acquire);
           ++attempt) {
        res = api_.pcm_resume(pcm_);
        if (res != -EAGAIN) {
          break;
        }
        if (!sleep_interruptible(std::chrono::milliseconds(10))) {
          return -EINTR;
        }
      }
      if (res == 0) {
        return 0;
      }
      if (res == -ENODEV || res == -EBADFD) {
        return res;
      }
    }
    if (!running_.load(std::memory_order_acquire)) {
      return -EINTR;
    }
    return api_.pcm_prepare(pcm_);
  }

  // -ENODEV / -EBADFD 设备移除或失效：关闭旧句柄并执行有界退避重开，期间严格响应 stop()。
  bool reopen_pcm_bounded() {
    close_pcm_handle();
    for (const int delay_ms : kReopenBackoffMs) {
      if (!running_.load(std::memory_order_acquire)) {
        return false;
      }
      if (!sleep_interruptible(std::chrono::milliseconds(delay_ms))) {
        return false;
      }
      snd_pcm_t* reopened = nullptr;
      bool reopened_s16 = false;
      if (!open_pcm_device(config_, reopened, reopened_s16)) {
        continue;
      }
      if (api_.pcm_prepare(reopened) < 0) {
        (void)api_.pcm_close(reopened);
        continue;
      }
      pcm_ = reopened;
      use_s16_ = reopened_s16;
      latency_ns_.store(static_cast<std::int64_t>(kTargetLatencyUs) * 1000LL,
                        std::memory_order_release);
      return true;
    }
    latency_ns_.store(0, std::memory_order_release);
    return false;
  }

  void run_device_loop() {
    const std::size_t channels = config_.channel_count;
    const std::uint32_t sample_rate = config_.sample_rate;
    int consecutive_fatal_errors = 0;

    while (running_.load(std::memory_order_acquire)) {
      if (pcm_ == nullptr) {
        running_.store(false, std::memory_order_release);
        break;
      }

      std::fill(float_buf_.begin(), float_buf_.end(), 0.0F);
      fill_(user_, std::span<float>(float_buf_.data(), float_buf_.size()));

      const void* payload = float_buf_.data();
      std::size_t elem_bytes = sizeof(float);
      if (use_s16_) {
        for (std::size_t i = 0; i < float_buf_.size(); ++i) {
          s16_buf_[i] = float_to_s16(float_buf_[i]);
        }
        payload = s16_buf_.data();
        elem_bytes = sizeof(std::int16_t);
      }

      std::size_t written_frames = 0;
      int period_retries = 0;
      const auto* raw_bytes = static_cast<const std::uint8_t*>(payload);
      while (written_frames < period_frames_ && running_.load(std::memory_order_acquire) &&
             pcm_ != nullptr) {
        const unsigned long remaining =
            static_cast<unsigned long>(period_frames_ - written_frames);
        const void* ptr = raw_bytes + written_frames * channels * elem_bytes;
        const long ret = api_.pcm_writei(pcm_, ptr, remaining);
        if (ret > 0) {
          written_frames += static_cast<std::size_t>(ret);
          consecutive_fatal_errors = 0;
          continue;
        }
        if (ret == 0) {
          if (!sleep_interruptible(std::chrono::milliseconds(5))) {
            break;
          }
          if (++period_retries >= kMaxWriteRetriesPerPeriod) {
            break;
          }
          continue;
        }

        const int err = static_cast<int>(ret);
        if (err == -EINTR) {
          if (++period_retries >= kMaxWriteRetriesPerPeriod) {
            break;
          }
          continue;
        }

        if (err == -EPIPE) {
          const int prep = api_.pcm_prepare(pcm_);
          if (prep == 0) {
            if (++period_retries < kMaxWriteRetriesPerPeriod) {
              continue;
            }
            break;
          }
          if (prep == -ENODEV || prep == -EBADFD) {
            if (!reopen_pcm_bounded()) {
              running_.store(false, std::memory_order_release);
            }
            break;
          }
          if (++consecutive_fatal_errors >= 3) {
            if (!reopen_pcm_bounded()) {
              running_.store(false, std::memory_order_release);
            }
          }
          break;
        }

        if (err == -ESTRPIPE) {
          const int resumed = recover_suspend();
          if (resumed == 0) {
            if (++period_retries < kMaxWriteRetriesPerPeriod) {
              continue;
            }
            break;
          }
          if (!running_.load(std::memory_order_acquire)) {
            break;
          }
          if (resumed == -ENODEV || resumed == -EBADFD) {
            if (!reopen_pcm_bounded()) {
              running_.store(false, std::memory_order_release);
            }
            break;
          }
          if (++consecutive_fatal_errors >= 3) {
            if (!reopen_pcm_bounded()) {
              running_.store(false, std::memory_order_release);
            }
          }
          break;
        }

        if (err == -ENODEV || err == -EBADFD) {
          if (!reopen_pcm_bounded()) {
            // 设备不可用且退避重开失败：干净退出音频线程，避免空转并允许上层切回静音墙钟。
            running_.store(false, std::memory_order_release);
          }
          break;
        }

        const int recovered = api_.pcm_recover(pcm_, err, /*silent=*/1);
        if (recovered == 0) {
          if (++period_retries < kMaxWriteRetriesPerPeriod) {
            continue;
          }
          break;
        }
        if (recovered == -ENODEV || recovered == -EBADFD || ++consecutive_fatal_errors >= 3) {
          if (!reopen_pcm_bounded()) {
            running_.store(false, std::memory_order_release);
          }
        }
        break;
      }

      if (pcm_ != nullptr && running_.load(std::memory_order_acquire)) {
        long delay_frames = 0;
        if (sample_rate > 0 && api_.pcm_delay(pcm_, &delay_frames) == 0 && delay_frames >= 0) {
          const std::int64_t delay_ns =
              static_cast<std::int64_t>(delay_frames) * 1'000'000'000LL /
              static_cast<std::int64_t>(sample_rate);
          latency_ns_.store(delay_ns, std::memory_order_release);
        }
      }
    }
  }

  AlsaApi api_;
  snd_pcm_t* pcm_ = nullptr;
  std::thread device_thread_;
  std::mutex sleep_mutex_;
  std::condition_variable sleep_cv_;
  std::vector<float> float_buf_;
  std::vector<std::int16_t> s16_buf_;
  hal::AudioFillCallback fill_ = nullptr;
  void* user_ = nullptr;
  std::size_t period_frames_ = 0;
  bool use_s16_ = false;
#endif
  hal::AudioOutputConfig config_{};
  bool opened_ = false;
  std::atomic<bool> running_{false};
  std::atomic<std::int64_t> latency_ns_{0};
};

LinuxAlsaAudioOutput::LinuxAlsaAudioOutput() : impl_(std::make_unique<Impl>()) {}

LinuxAlsaAudioOutput::~LinuxAlsaAudioOutput() = default;

core::Status LinuxAlsaAudioOutput::open(const hal::AudioOutputConfig& config) {
  return impl_->open(config);
}

core::Status LinuxAlsaAudioOutput::start(hal::AudioFillCallback fill, void* user) {
  return impl_->start(fill, user);
}

void LinuxAlsaAudioOutput::stop() noexcept { impl_->stop(); }

std::chrono::nanoseconds LinuxAlsaAudioOutput::device_latency() const noexcept {
  return impl_->device_latency();
}

hal::AudioOutputConfig LinuxAlsaAudioOutput::format() const noexcept { return impl_->format(); }

void LinuxAlsaAudioOutput::close() noexcept { impl_->close(); }

}  // namespace yacut::platform::linux_platform
