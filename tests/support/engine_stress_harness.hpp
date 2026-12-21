// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 引擎全契约冒烟与压力测试共享底座：
// - StressSession：每用例硬超时死锁看门狗（超时立即打印全量轨迹/计数器/种子并以退出码 99 终止）+ 失败自动转储；
// - StressAssetOpener：线程安全素材打开器（支持 clone() 多线程并发）；
// - ObservingSurface：可配置直通/回读、慢渲染、确定性阻塞门（压测排空超时与 OrphanedSession 收尸）、末帧留存；
// - ThreadedFakeAudioOutput：独立拉取线程模拟真实声卡硬件回调（检测 NaN/Inf、欠载、停机排空）；
// - ObservingMetricsSink：线程安全阶段打点观察器；
// - 真实测试媒体与草稿构造助手 + 确定性种子 PRNG（可用 YACUT_STRESS_SEED 精确复现）。

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yacut/config.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/runtime/frame_ref.hpp"
#include "yacut/core/runtime/video_token.hpp"
#include "yacut/core/trace/metrics.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/hal/audio_output.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/hal/surface.hpp"
#if defined(_WIN32) && YACUT_HAS_VULKAN
#include "yacut/platform/windows/windows_backends.hpp"
#endif
#include "support/test_framework.hpp"

namespace yacut::test::stress {

inline bool verbose_logging_enabled() noexcept {
  static const bool enabled = [] {
    const char* env = std::getenv("YACUT_STRESS_VERBOSE");
    return env != nullptr && env[0] != '\0' && env[0] != '0';
  }();
  return enabled;
}

inline std::uint64_t resolve_seed(std::uint64_t salt) noexcept {
  if (const char* env = std::getenv("YACUT_STRESS_SEED"); env != nullptr && env[0] != '\0') {
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(env, &end, 10);
    if (end != env) {
      return static_cast<std::uint64_t>(parsed) ^ (salt * 0x9E3779B97F4A7C15ULL);
    }
  }
  const auto now_ns = std::chrono::steady_clock::now().time_since_epoch().count();
  return static_cast<std::uint64_t>(now_ns) ^ (salt * 0x9E3779B97F4A7C15ULL);
}

inline std::chrono::seconds resolve_timeout(std::chrono::seconds fallback) noexcept {
  if (const char* env = std::getenv("YACUT_STRESS_TIMEOUT_SEC"); env != nullptr && env[0] != '\0') {
    char* end = nullptr;
    const long parsed = std::strtol(env, &end, 10);
    if (end != env && parsed > 0) {
      return std::chrono::seconds{parsed};
    }
  }
  return fallback;
}

inline std::uint64_t current_tid_hash() noexcept {
  return static_cast<std::uint64_t>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
}

// 观察日志 + 死锁看门狗：用例开始构造，结束析构。
// 超时未退出立即向 stderr 打印最后 128 条带时间戳轨迹与注册状态并 std::_Exit(99)。
class StressSession {
 public:
  using StatusDumper = std::function<std::string()>;

  StressSession(std::string test_name, std::chrono::seconds timeout = std::chrono::seconds{30},
                std::uint64_t seed_salt = 1)
      : name_(std::move(test_name)),
        timeout_(resolve_timeout(timeout)),
        seed_(resolve_seed(seed_salt)),
        started_at_(std::chrono::steady_clock::now()),
        failures_at_start_(yacut::test::failure_count()) {
    step("session.start seed=" + std::to_string(seed_) +
         " timeout_s=" + std::to_string(timeout_.count()));
    watchdog_ = std::thread([this]() { watchdog_loop(); });
  }

  ~StressSession() {
    try {
      {
        std::lock_guard<std::mutex> lock(watchdog_mutex_);
        finished_ = true;
      }
      watchdog_cv_.notify_all();
      if (watchdog_.joinable()) {
        watchdog_.join();
      }
      if (yacut::test::failure_count() != failures_at_start_) {
        dump_forensics("TEST_FAILED");
      } else if (verbose_logging_enabled()) {
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - started_at_)
                                    .count();
        std::fprintf(stderr, "[stress-ok] %s elapsed=%lldms seed=%llu\n", name_.c_str(),
                     static_cast<long long>(elapsed_ms), static_cast<unsigned long long>(seed_));
      }
    } catch (...) {
      std::fprintf(stderr, "[stress-warn] ~StressSession caught exception during teardown\n");
    }
  }

  StressSession(const StressSession&) = delete;
  StressSession& operator=(const StressSession&) = delete;

  std::uint64_t seed() const noexcept { return seed_; }

  void step(std::string msg) {
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - started_at_)
                                .count();
    const std::uint64_t tid = current_tid_hash();
    if (verbose_logging_enabled()) {
      std::fprintf(stderr, "[+%6lldms tid=%08llx] [%s] %s\n", static_cast<long long>(elapsed_ms),
                   static_cast<unsigned long long>(tid & 0xFFFFFFFFULL), name_.c_str(),
                   msg.c_str());
    }
    std::lock_guard<std::mutex> lock(trace_mutex_);
    ring_[ring_head_ % kRingCapacity] = Entry{elapsed_ms, tid, std::move(msg)};
    ++ring_head_;
  }

  void add_dumper(std::string label, StatusDumper dumper) {
    std::lock_guard<std::mutex> lock(dumper_mutex_);
    dumpers_.emplace_back(std::move(label), std::move(dumper));
  }

  void clear_dumpers() {
    std::lock_guard<std::mutex> lock(dumper_mutex_);
    dumpers_.clear();
  }

  void dump_forensics(const char* reason) {
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - started_at_)
                                .count();
    std::fprintf(stderr,
                 "\n==================== STRESS FORENSICS (%s) ====================\n"
                 "Test      : %s\n"
                 "Elapsed   : %lld ms (timeout=%lld s)\n"
                 "Seed      : %llu  (repro: YACUT_STRESS_SEED=%llu YACUT_STRESS_VERBOSE=1)\n",
                 reason, name_.c_str(), static_cast<long long>(elapsed_ms),
                 static_cast<long long>(timeout_.count()),
                 static_cast<unsigned long long>(seed_),
                 static_cast<unsigned long long>(seed_));

    {
      std::lock_guard<std::mutex> lock(dumper_mutex_);
      for (const auto& [label, fn] : dumpers_) {
        if (fn) {
          std::fprintf(stderr, "Observer[%s]: %s\n", label.c_str(), fn().c_str());
        }
      }
    }

    std::fprintf(stderr, "--- Recent Breadcrumbs (newest last) ---\n");
    {
      std::lock_guard<std::mutex> lock(trace_mutex_);
      const std::size_t total = ring_head_;
      const std::size_t count = std::min<std::size_t>(total, kRingCapacity);
      const std::size_t start = total - count;
      for (std::size_t i = start; i < total; ++i) {
        const Entry& e = ring_[i % kRingCapacity];
        std::fprintf(stderr, "  #%04zu [+%6lldms tid=%08llx] %s\n", i,
                     static_cast<long long>(e.elapsed_ms),
                     static_cast<unsigned long long>(e.tid & 0xFFFFFFFFULL), e.message.c_str());
      }
    }
    std::fprintf(stderr, "================================================================\n");
    std::fflush(stderr);
  }

 private:
  struct Entry {
    std::int64_t elapsed_ms = 0;
    std::uint64_t tid = 0;
    std::string message;
  };

  static constexpr std::size_t kRingCapacity = 192;

  void watchdog_loop() {
    std::unique_lock<std::mutex> lock(watchdog_mutex_);
    const auto deadline = started_at_ + timeout_;
    while (!finished_) {
      if (watchdog_cv_.wait_until(lock, deadline, [this]() { return finished_; })) {
        return;
      }
      if (!finished_ && std::chrono::steady_clock::now() >= deadline) {
        lock.unlock();
        dump_forensics("WATCHDOG_DEADLOCK_TIMEOUT");
        std::_Exit(99);
      }
    }
  }

  std::string name_;
  std::chrono::seconds timeout_;
  std::uint64_t seed_;
  std::chrono::steady_clock::time_point started_at_;
  int failures_at_start_ = 0;

  std::mutex trace_mutex_;
  std::array<Entry, kRingCapacity> ring_{};
  std::size_t ring_head_ = 0;

  std::mutex dumper_mutex_;
  std::vector<std::pair<std::string, StatusDumper>> dumpers_;

  std::mutex watchdog_mutex_;
  std::condition_variable watchdog_cv_;
  bool finished_ = false;
  std::thread watchdog_;
};

// 线程安全素材打开器：支持多 clone() 并发加载。
class StressAssetOpener final : public yacut::draft::AssetOpener {
 public:
  yacut::core::Status open(std::string_view /*asset_id*/, std::string_view path) override {
    open_calls_.fetch_add(1, std::memory_order_relaxed);
    std::error_code ec;
    if (!std::filesystem::exists(std::filesystem::path(path), ec)) {
      return yacut::core::ErrorCode::container_open_failed;
    }
    return {};
  }

  std::size_t open_calls() const noexcept { return open_calls_.load(std::memory_order_relaxed); }

 private:
  std::atomic<std::size_t> open_calls_{0};
};

// 可观测输出面：支持直通/回读、人工延迟、阻塞门（触发排空超时与收尸）、末帧保活。
class ObservingSurface final : public yacut::hal::VideoSurface {
 public:
  struct Options {
    std::uint32_t width = 640;
    std::uint32_t height = 360;
    bool support_passthrough = false;
    bool retain_last_frame = false;
    std::chrono::milliseconds present_delay{0};
  };

  ObservingSurface() : options_{} {}
  explicit ObservingSurface(Options options) : options_(options) {}

  yacut::core::Status present(const yacut::core::VideoToken& token,
                              const yacut::core::FrameRef& frame) override {
    in_present_.fetch_add(1, std::memory_order_acq_rel);
    struct InPresentGuard {
      std::atomic<int>& counter;
      ~InPresentGuard() { counter.fetch_sub(1, std::memory_order_acq_rel); }
    } guard{in_present_};

    {
      std::unique_lock<std::mutex> lock(block_mutex_);
      if (block_armed_) {
        blocked_count_.fetch_add(1, std::memory_order_acq_rel);
        blocked_cv_.notify_all();
        block_cv_.wait(lock, [this]() { return !block_armed_; });
      }
    }

    if (options_.present_delay.count() > 0) {
      std::this_thread::sleep_for(options_.present_delay);
    }

    if (fail_present_.load(std::memory_order_acquire)) {
      return yacut::core::ErrorCode::render_failed;
    }

    last_pts_ns_.store(token.timeline_ts.count(), std::memory_order_release);
    if (frame.valid()) {
      if (const auto* tex = frame.as<yacut::hal::GpuTexture>(); tex != nullptr) {
        last_width_.store(tex->width, std::memory_order_relaxed);
        last_height_.store(tex->height, std::memory_order_relaxed);
        if (tex->kind == yacut::hal::TextureKind::cpu_buffer && tex->native_texture != nullptr) {
          cpu_frames_.fetch_add(1, std::memory_order_relaxed);
        } else if (tex->kind == yacut::hal::TextureKind::native_texture) {
          gpu_frames_.fetch_add(1, std::memory_order_relaxed);
        }
      }
    }
    if (options_.retain_last_frame) {
      std::lock_guard<std::mutex> lock(frame_mutex_);
      retained_frame_ = frame;
    }

    const std::size_t n = presented_.fetch_add(1, std::memory_order_acq_rel) + 1;
    {
      std::lock_guard<std::mutex> lock(present_cv_mutex_);
    }
    present_cv_.notify_all();

    std::function<void(std::size_t, std::chrono::nanoseconds)> hook;
    {
      std::lock_guard<std::mutex> lock(hook_mutex_);
      hook = on_present_;
    }
    if (hook) {
      hook(n, token.timeline_ts);
    }
    return {};
  }

  yacut::hal::SurfaceInfo info() const override {
    return yacut::hal::SurfaceInfo{options_.width, options_.height};
  }

  void set_fill_mode(yacut::core::FillMode mode) noexcept override {
    fill_mode_.store(static_cast<std::uint8_t>(mode), std::memory_order_relaxed);
  }

  yacut::core::FillMode fill_mode() const noexcept override {
    return static_cast<yacut::core::FillMode>(fill_mode_.load(std::memory_order_relaxed));
  }

  bool attach_renderer(std::shared_ptr<yacut::hal::IRenderer> renderer) override {
    attach_calls_.fetch_add(1, std::memory_order_acq_rel);
    if (!options_.support_passthrough) {
      return false;
    }
    std::lock_guard<std::mutex> lock(renderer_mutex_);
    attached_renderer_ = std::move(renderer);
    return true;
  }

  void detach_renderer() noexcept override {
    detach_calls_.fetch_add(1, std::memory_order_acq_rel);
    std::shared_ptr<yacut::hal::IRenderer> old;
    {
      std::lock_guard<std::mutex> lock(renderer_mutex_);
      old = std::move(attached_renderer_);
    }
    old.reset();
  }

  void arm_block() {
    std::lock_guard<std::mutex> lock(block_mutex_);
    block_armed_ = true;
  }

  bool wait_blocked(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(block_mutex_);
    return blocked_cv_.wait_for(lock, timeout, [this]() {
      return blocked_count_.load(std::memory_order_acquire) > 0;
    });
  }

  void unblock() {
    {
      std::lock_guard<std::mutex> lock(block_mutex_);
      block_armed_ = false;
    }
    block_cv_.notify_all();
  }

  void set_fail_present(bool fail) noexcept { fail_present_.store(fail, std::memory_order_release); }

  void set_on_present(std::function<void(std::size_t, std::chrono::nanoseconds)> hook) {
    std::lock_guard<std::mutex> lock(hook_mutex_);
    on_present_ = std::move(hook);
  }

  bool wait_for_frames(std::size_t target, std::chrono::milliseconds timeout) {
#if defined(__SANITIZE_THREAD__)
    timeout *= 3;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
    timeout *= 3;
#endif
#endif
    std::unique_lock<std::mutex> lock(present_cv_mutex_);
    return present_cv_.wait_for(lock, timeout, [this, target]() {
      return presented_.load(std::memory_order_acquire) >= target;
    });
  }

  yacut::core::FrameRef take_retained_frame() {
    std::lock_guard<std::mutex> lock(frame_mutex_);
    return std::move(retained_frame_);
  }

  std::size_t presented() const noexcept { return presented_.load(std::memory_order_acquire); }
  std::size_t attach_calls() const noexcept { return attach_calls_.load(std::memory_order_acquire); }
  std::size_t detach_calls() const noexcept { return detach_calls_.load(std::memory_order_acquire); }
  std::size_t cpu_frames() const noexcept { return cpu_frames_.load(std::memory_order_relaxed); }
  std::size_t gpu_frames() const noexcept { return gpu_frames_.load(std::memory_order_relaxed); }
  int in_present() const noexcept { return in_present_.load(std::memory_order_acquire); }
  std::chrono::nanoseconds last_pts() const noexcept {
    return std::chrono::nanoseconds{last_pts_ns_.load(std::memory_order_acquire)};
  }

  std::string summary() const {
    std::ostringstream os;
    os << "presented=" << presented() << " cpu=" << cpu_frames() << " gpu=" << gpu_frames()
       << " in_present=" << in_present() << " attach=" << attach_calls()
       << " detach=" << detach_calls()
       << " last_pts_ms=" << (last_pts().count() / 1'000'000LL);
    return os.str();
  }

 private:
  Options options_;
  std::atomic<std::size_t> presented_{0};
  std::atomic<std::size_t> cpu_frames_{0};
  std::atomic<std::size_t> gpu_frames_{0};
  std::atomic<std::size_t> attach_calls_{0};
  std::atomic<std::size_t> detach_calls_{0};
  std::atomic<int> in_present_{0};
  std::atomic<std::int64_t> last_pts_ns_{-1};
  std::atomic<std::uint32_t> last_width_{0};
  std::atomic<std::uint32_t> last_height_{0};
  std::atomic<std::uint8_t> fill_mode_{static_cast<std::uint8_t>(yacut::core::FillMode::aspect_fit)};
  std::atomic<bool> fail_present_{false};

  std::mutex block_mutex_;
  std::condition_variable block_cv_;
  std::condition_variable blocked_cv_;
  bool block_armed_ = false;
  std::atomic<std::size_t> blocked_count_{0};

  std::mutex present_cv_mutex_;
  std::condition_variable present_cv_;

  std::mutex renderer_mutex_;
  std::shared_ptr<yacut::hal::IRenderer> attached_renderer_;

  std::mutex frame_mutex_;
  yacut::core::FrameRef retained_frame_;

  std::mutex hook_mutex_;
  std::function<void(std::size_t, std::chrono::nanoseconds)> on_present_;
};

// 模拟真实声卡硬件拉取线程（类似 WASAPI / CoreAudio 契约）：
// - start() 启动独立线程按固定间隔调用 AudioFillCallback；
// - stop() 严格同步 join 拉取线程，保证返回后不再有任何回调；
// - 实时检测 NaN/Inf 异常采样。
class ThreadedFakeAudioOutput final : public yacut::hal::IAudioOutput {
 public:
  explicit ThreadedFakeAudioOutput(
      std::chrono::nanoseconds latency = std::chrono::milliseconds{20},
      std::size_t quantum_frames = 480,
      std::chrono::milliseconds pull_interval = std::chrono::milliseconds{5})
      : latency_(latency), quantum_frames_(quantum_frames), pull_interval_(pull_interval) {
    // 默认 480 帧/5ms 相当于 2x 实时音频主时钟；TSan 下软解/合成减速 5-10x，若仍以 2x 速率推进
    // 主时钟，短草稿（1.2s）在渲染出 3 帧前就会触达 EOS。仅在 TSan 下放慢拉取间隔至 20ms（0.5x）。
#if defined(__SANITIZE_THREAD__)
    if (pull_interval_ < std::chrono::milliseconds{20}) {
      pull_interval_ = std::chrono::milliseconds{20};
    }
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
    if (pull_interval_ < std::chrono::milliseconds{20}) {
      pull_interval_ = std::chrono::milliseconds{20};
    }
#endif
#endif
  }

  ~ThreadedFakeAudioOutput() override { close(); }

  yacut::core::Status open(const yacut::hal::AudioOutputConfig& config) override {
    if (config.sample_rate == 0 || config.channel_count == 0) {
      return yacut::core::ErrorCode::invalid_argument;
    }
    stop();
    config_ = config;
    opened_.store(true, std::memory_order_release);
    open_calls_.fetch_add(1, std::memory_order_relaxed);
    return {};
  }

  yacut::core::Status start(yacut::hal::AudioFillCallback fill, void* user) override {
    if (!opened_.load(std::memory_order_acquire)) {
      return yacut::core::ErrorCode::not_ready;
    }
    if (fill == nullptr || running_.load(std::memory_order_acquire)) {
      return yacut::core::ErrorCode::invalid_argument;
    }
    stop_flag_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    start_calls_.fetch_add(1, std::memory_order_relaxed);
    const std::size_t channels = config_.channel_count;
    const std::size_t frames = quantum_frames_;
    worker_ = std::thread([this, fill, user, channels, frames]() {
      std::vector<float> buf(frames * channels, 0.0F);
      while (!stop_flag_.load(std::memory_order_acquire)) {
        std::fill(buf.begin(), buf.end(), 0.0F);
        fill(user, std::span<float>(buf.data(), buf.size()));
        callbacks_.fetch_add(1, std::memory_order_relaxed);
        pulled_frames_.fetch_add(frames, std::memory_order_relaxed);
        bool has_signal = false;
        for (float s : buf) {
          if (!std::isfinite(s)) {
            bad_samples_.fetch_add(1, std::memory_order_relaxed);
          } else if (std::fabs(s) > 1e-6F) {
            has_signal = true;
          }
        }
        if (has_signal) {
          non_silent_callbacks_.fetch_add(1, std::memory_order_relaxed);
        }
        std::unique_lock<std::mutex> lock(sleep_mutex_);
        sleep_cv_.wait_for(lock, pull_interval_,
                           [this]() { return stop_flag_.load(std::memory_order_acquire); });
      }
    });
    return {};
  }

  void stop() noexcept override {
    stop_flag_.store(true, std::memory_order_release);
    sleep_cv_.notify_all();
    if (worker_.joinable()) {
      worker_.join();
    }
    if (running_.exchange(false, std::memory_order_acq_rel)) {
      stop_calls_.fetch_add(1, std::memory_order_relaxed);
    }
  }

  std::chrono::nanoseconds device_latency() const noexcept override { return latency_; }

  yacut::hal::AudioOutputConfig format() const noexcept override {
    return opened_.load(std::memory_order_acquire) ? config_ : yacut::hal::AudioOutputConfig{};
  }

  void close() noexcept override {
    stop();
    opened_.store(false, std::memory_order_release);
    close_calls_.fetch_add(1, std::memory_order_relaxed);
  }

  std::size_t callbacks() const noexcept { return callbacks_.load(std::memory_order_relaxed); }
  std::size_t non_silent_callbacks() const noexcept {
    return non_silent_callbacks_.load(std::memory_order_relaxed);
  }
  std::size_t bad_samples() const noexcept { return bad_samples_.load(std::memory_order_relaxed); }
  std::size_t start_calls() const noexcept { return start_calls_.load(std::memory_order_relaxed); }
  std::size_t stop_calls() const noexcept { return stop_calls_.load(std::memory_order_relaxed); }

  std::string summary() const {
    std::ostringstream os;
    os << "cb=" << callbacks() << " non_silent=" << non_silent_callbacks()
       << " bad=" << bad_samples() << " start=" << start_calls() << " stop=" << stop_calls();
    return os.str();
  }

 private:
  std::chrono::nanoseconds latency_;
  std::size_t quantum_frames_;
  std::chrono::milliseconds pull_interval_;
  yacut::hal::AudioOutputConfig config_{};
  std::atomic<bool> opened_{false};
  std::atomic<bool> running_{false};
  std::atomic<bool> stop_flag_{false};
  std::mutex sleep_mutex_;
  std::condition_variable sleep_cv_;
  std::thread worker_;

  std::atomic<std::size_t> open_calls_{0};
  std::atomic<std::size_t> start_calls_{0};
  std::atomic<std::size_t> stop_calls_{0};
  std::atomic<std::size_t> close_calls_{0};
  std::atomic<std::size_t> callbacks_{0};
  std::atomic<std::size_t> pulled_frames_{0};
  std::atomic<std::size_t> non_silent_callbacks_{0};
  std::atomic<std::size_t> bad_samples_{0};
};

// 线程安全可观测性 MetricsSink。
class ObservingMetricsSink final : public yacut::core::MetricsSink {
 public:
  void on_phase(const yacut::core::PhaseSample& sample) override {
    samples_.fetch_add(1, std::memory_order_relaxed);
    if (sample.phase == yacut::core::WaitPhase::wall) {
      wall_samples_.fetch_add(1, std::memory_order_relaxed);
    }
  }

  std::size_t samples() const noexcept { return samples_.load(std::memory_order_relaxed); }
  std::size_t wall_samples() const noexcept { return wall_samples_.load(std::memory_order_relaxed); }

 private:
  std::atomic<std::size_t> samples_{0};
  std::atomic<std::size_t> wall_samples_{0};
};

inline std::filesystem::path find_tests_data_dir() {
#ifdef YACUT_SOURCE_DIR
  std::filesystem::path from_macro = std::filesystem::path(YACUT_SOURCE_DIR) / "tests/data";
  if (std::filesystem::exists(from_macro)) {
    return from_macro;
  }
#endif
  const std::filesystem::path candidates[] = {
      std::filesystem::path("tests/data"),
      std::filesystem::path("../tests/data"),
      std::filesystem::path("../../tests/data"),
  };
  for (const auto& c : candidates) {
    if (std::filesystem::exists(c)) {
      return std::filesystem::absolute(c);
    }
  }
  return {};
}

inline std::string read_text_file(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return {};
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

struct DraftBundle {
  std::string resource_root;
  std::string json;
  bool valid() const noexcept { return !resource_root.empty() && !json.empty(); }
};

inline DraftBundle load_real_draft(std::string_view draft_filename) {
  const std::filesystem::path data_dir = find_tests_data_dir();
  if (data_dir.empty()) {
    return {};
  }
  const std::filesystem::path drafts_dir = data_dir / "drafts";
  const std::filesystem::path file = drafts_dir / std::string(draft_filename);
  std::string json = read_text_file(file);
  if (json.empty()) {
    return {};
  }
  return DraftBundle{drafts_dir.string(), std::move(json)};
}

// 紧凑 2 秒音视频草稿（clip-c.mp4 含音视频，适合高频轮转与自然播完 EOS 压测）。
inline DraftBundle make_short_av_draft(std::int64_t duration_ms = 1800) {
  const std::filesystem::path data_dir = find_tests_data_dir();
  if (data_dir.empty()) {
    return {};
  }
  std::ostringstream js;
  js << R"json({"version":2,"canvas":{"width":320,"height":180},)json"
     << R"json("assets":{"c":{"path":"media/clip-c.mp4"}},)json"
     << R"json("tracks":[{"id":"v1","kind":"video","clips":[)json"
     << R"json({"id":"v-c1","type":"video","asset":"c","layer":0,"timeline":{"start":0,"end":)json"
     << duration_ms << R"json(},"source":{"in":0}}]}],)json"
     << R"json("params":{"clips":{"v-c1":{"volume":0.8}}}})json";
  return DraftBundle{data_dir.string(), js.str()};
}

// 多片段 + 交叠转场 + 倒放 + 变速 + 背景音 + 贴图复合草稿（总时长 5s）。
inline DraftBundle make_rich_multiclip_draft() {
  const std::filesystem::path data_dir = find_tests_data_dir();
  if (data_dir.empty()) {
    return {};
  }
  std::string js = R"json({
    "version": 1,
    "canvas": {"width": 480, "height": 270},
    "assets": {
      "a": {"path": "media/clip-a.mp4"},
      "b": {"path": "media/clip-b.mp4"},
      "c": {"path": "media/clip-c.mp4"},
      "bgm": {"path": "media-720p/bgm-11s.m4a"},
      "img": {"path": "media-720p/badge-overlay.png"}
    },
    "tracks": [
      {"id": "v1", "kind": "video", "clips": [
        {"id": "v1-a", "type": "video", "asset": "a", "layer": 0,
         "timeline": {"start": 0, "end": 1800}, "source": {"in": 0}},
        {"id": "v1-b", "type": "video", "asset": "b", "layer": 0,
         "timeline": {"start": 1400, "end": 3200}, "source": {"in": 0}},
        {"id": "v1-c", "type": "video", "asset": "c", "layer": 0,
         "reversed": true, "speed": 1.25,
         "timeline": {"start": 3200, "end": 5000}, "source": {"in": 2450}}
      ]},
      {"id": "v2", "kind": "video", "clips": [
        {"id": "v2-img", "type": "image", "asset": "img", "layer": 1,
         "timeline": {"start": 500, "end": 4500}}
      ]},
      {"id": "a1", "kind": "audio", "clips": [
        {"id": "a1-bgm", "type": "audio", "asset": "bgm",
         "timeline": {"start": 0, "end": 5000}, "source": {"in": 0}}
      ]}
    ],
    "params": {
      "clips": {
        "v1-a": {"volume": 0.5},
        "v1-b": {"volume": 0.5},
        "v1-c": {"volume": 0.5},
        "a1-bgm": {"volume": 0.6, "fade_in": 150, "fade_out": 200}
      }
    }
  })json";
  return DraftBundle{data_dir.string(), std::move(js)};
}

// 纯音频草稿（2 秒）。
inline DraftBundle make_audio_only_draft(std::int64_t duration_ms = 1800) {
  const std::filesystem::path data_dir = find_tests_data_dir();
  if (data_dir.empty()) {
    return {};
  }
  std::ostringstream js;
  js << R"json({"version":2,"canvas":{"width":320,"height":180},)json"
     << R"json("assets":{"bgm":{"path":"media-720p/bgm-11s.m4a"}},)json"
     << R"json("tracks":[{"id":"a1","kind":"audio","clips":[)json"
     << R"json({"id":"a-bgm1","type":"audio","asset":"bgm","timeline":{"start":0,"end":)json"
     << duration_ms << R"json(},"source":{"in":0}}]}],)json"
     << R"json("params":{"clips":{"a-bgm1":{"volume":0.7}}}})json";
  return DraftBundle{data_dir.string(), js.str()};
}

// 创建带测试唯一后缀的临时目录（自动创建）。
class TempDirGuard {
 public:
  explicit TempDirGuard(std::string_view tag) {
    static std::atomic<std::uint64_t> seq{0};
    const auto id = ++seq;
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    dir_ = std::filesystem::temp_directory_path() / "yacut_engine_smoke" /
           (std::string(tag) + "_" + std::to_string(id) + "_" + std::to_string(now));
    std::error_code ec;
    std::filesystem::create_directories(dir_, ec);
  }

  ~TempDirGuard() {
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  TempDirGuard(const TempDirGuard&) = delete;
  TempDirGuard& operator=(const TempDirGuard&) = delete;

  const std::filesystem::path& path() const noexcept { return dir_; }

 private:
  std::filesystem::path dir_;
};

// 创建标准测试编辑器并按需注册平台后端（如 Windows Vulkan）。
inline yacut::core::Expected<std::unique_ptr<yacut::editor::YACutEditor>> make_editor(
    const std::string& resource_root, std::shared_ptr<yacut::draft::AssetOpener> opener,
    bool prefer_gpu = false,
    std::chrono::milliseconds drain_timeout = std::chrono::milliseconds{2000},
    std::chrono::milliseconds refresh_timeout = std::chrono::milliseconds{2000},
    std::size_t decode_session_soft_limit = 6) {
  yacut::editor::EditorConfig cfg;
  cfg.resource_root = resource_root;
  cfg.asset_opener = std::move(opener);
  cfg.drain_timeout = drain_timeout;
  cfg.refresh_timeout = refresh_timeout;
  cfg.decode_session_soft_limit = decode_session_soft_limit;
  cfg.prefer_gpu = prefer_gpu;
  auto created = yacut::editor::YACutEditor::create(std::move(cfg));
#if defined(_WIN32) && YACUT_HAS_VULKAN
  if (created && prefer_gpu) {
    yacut::platform::windows::register_windows_backends(created.value()->backends());
  }
#endif
  return created;
}

}  // namespace yacut::test::stress
