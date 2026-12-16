// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/linux/alsa_audio_output.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <span>
#include <thread>
#include <vector>

#if defined(__linux__)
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

struct AlsaApi {
  void* lib = nullptr;
  int (*pcm_open)(snd_pcm_t**, const char*, int, int) = nullptr;
  int (*pcm_close)(snd_pcm_t*) = nullptr;
  int (*pcm_set_params)(snd_pcm_t*, int, int, unsigned int, unsigned int, int,
                        unsigned int) = nullptr;
  int (*pcm_prepare)(snd_pcm_t*) = nullptr;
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
    std::memcpy(&out, &raw, sizeof(Fn));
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

    const char* env_dev = std::getenv("YACUT_ALSA_DEVICE");
    const char* device_name = (env_dev != nullptr && env_dev[0] != '\0') ? env_dev : "default";

    snd_pcm_t* handle = nullptr;
    if (api_.pcm_open(&handle, device_name, kAlsaStreamPlayback, 0) < 0 || handle == nullptr) {
      api_.unload();
      return core::ErrorCode::audio_failed;
    }

    bool use_s16 = false;
    int err = api_.pcm_set_params(handle, kAlsaFormatFloatLe, kAlsaAccessRwInterleaved,
                                  config.channel_count, config.sample_rate, /*soft_resample=*/1,
                                  kTargetLatencyUs);
    if (err < 0) {
      err = api_.pcm_set_params(handle, kAlsaFormatS16Le, kAlsaAccessRwInterleaved,
                                config.channel_count, config.sample_rate, /*soft_resample=*/1,
                                kTargetLatencyUs);
      if (err < 0) {
        (void)api_.pcm_close(handle);
        api_.unload();
        return core::ErrorCode::audio_failed;
      }
      use_s16 = true;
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
    if (!opened_ || pcm_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    if (fill == nullptr || running_.load(std::memory_order_acquire)) {
      return core::ErrorCode::invalid_argument;
    }

    if (api_.pcm_prepare(pcm_) < 0) {
      return core::ErrorCode::audio_failed;
    }

    const std::size_t period_frames =
        std::max<std::size_t>(128U, (static_cast<std::size_t>(config_.sample_rate) * kPeriodMs) /
                                        1000U);
    float_buf_.assign(period_frames * config_.channel_count, 0.0F);
    if (use_s16_) {
      s16_buf_.assign(period_frames * config_.channel_count, 0);
    } else {
      s16_buf_.clear();
    }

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
    running_.store(false, std::memory_order_release);
    if (device_thread_.joinable()) {
      device_thread_.join();
    }
    if (pcm_ != nullptr && api_.pcm_drop != nullptr) {
      (void)api_.pcm_drop(pcm_);
    }
    fill_ = nullptr;
    user_ = nullptr;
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
  void run_device_loop() noexcept {
    const std::size_t channels = config_.channel_count;
    const std::uint32_t sample_rate = config_.sample_rate;

    while (running_.load(std::memory_order_acquire)) {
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
      const auto* raw_bytes = static_cast<const std::uint8_t*>(payload);
      while (written_frames < period_frames_ && running_.load(std::memory_order_acquire)) {
        const unsigned long remaining =
            static_cast<unsigned long>(period_frames_ - written_frames);
        const void* ptr = raw_bytes + written_frames * channels * elem_bytes;
        const long ret = api_.pcm_writei(pcm_, ptr, remaining);
        if (ret > 0) {
          written_frames += static_cast<std::size_t>(ret);
        } else if (ret < 0) {
          const int recovered = api_.pcm_recover(pcm_, static_cast<int>(ret), /*silent=*/1);
          if (recovered < 0) {
            break;
          }
        }
      }

      long delay_frames = 0;
      if (sample_rate > 0 && api_.pcm_delay(pcm_, &delay_frames) == 0 && delay_frames >= 0) {
        const std::int64_t delay_ns =
            static_cast<std::int64_t>(delay_frames) * 1'000'000'000LL /
            static_cast<std::int64_t>(sample_rate);
        latency_ns_.store(delay_ns, std::memory_order_release);
      }
    }
  }

  AlsaApi api_;
  snd_pcm_t* pcm_ = nullptr;
  std::thread device_thread_;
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
