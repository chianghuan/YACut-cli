// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yacut/core/error.hpp"
#include "yacut/core/present_geometry.hpp"
#include "yacut/core/runtime/transport.hpp"
#include "yacut/core/trace/metrics.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/export_checkpoint.hpp"
#include "yacut/editor/exporter.hpp"
#include "yacut/editor/grabber.hpp"
#include "yacut/editor/player.hpp"
#include "yacut/platform/android/aaudio_audio_output.hpp"
#include "yacut/platform/android/android_backends.hpp"
#include "yacut/platform/android/android_video_surface.hpp"

namespace yacut::android_jni {

// ---- Error code mapping (1:1 with Kotlin YACutErrorCode & iOS YACutErrorCode) ----

enum class SdkErrorCode : jint {
  kOk = 0,
  kInvalidArgument = 1,
  kNotFound = 2,
  kNotReady = 3,
  kCancelled = 4,
  kParseError = 5,
  kContainerOpenFailed = 6,
  kDecodeFailed = 7,
  kRenderFailed = 8,
  kEncodeFailed = 9,
  kMuxFailed = 10,
  kAudioFailed = 11,
  kIoFailed = 12,
  kUnsupported = 13,
  kInternal = 14,
  kSessionInvalidated = 15,
  kSurfaceLost = 16,
  kDeviceLost = 17,
};

// ---- RAII JNI helpers (zero local/global ref leaks, safe attach/detach) ----

template <typename T>
class ScopedLocalRef {
 public:
  ScopedLocalRef() noexcept = default;
  ScopedLocalRef(JNIEnv* env, T ref) noexcept : env_(env), ref_(ref) {}
  ~ScopedLocalRef() { reset(); }

  ScopedLocalRef(const ScopedLocalRef&) = delete;
  ScopedLocalRef& operator=(const ScopedLocalRef&) = delete;

  ScopedLocalRef(ScopedLocalRef&& other) noexcept
      : env_(other.env_), ref_(other.ref_) {
    other.env_ = nullptr;
    other.ref_ = nullptr;
  }

  ScopedLocalRef& operator=(ScopedLocalRef&& other) noexcept {
    if (this != &other) {
      reset();
      env_ = other.env_;
      ref_ = other.ref_;
      other.env_ = nullptr;
      other.ref_ = nullptr;
    }
    return *this;
  }

  T get() const noexcept { return ref_; }
  explicit operator bool() const noexcept { return ref_ != nullptr; }

  T release() noexcept {
    T out = ref_;
    ref_ = nullptr;
    env_ = nullptr;
    return out;
  }

  void reset(T next = nullptr) noexcept {
    if (ref_ != nullptr && env_ != nullptr) {
      env_->DeleteLocalRef(ref_);
    }
    ref_ = next;
  }

 private:
  JNIEnv* env_ = nullptr;
  T ref_ = nullptr;
};

class ScopedJniEnv {
 public:
  ScopedJniEnv() noexcept;
  ~ScopedJniEnv();

  ScopedJniEnv(const ScopedJniEnv&) = delete;
  ScopedJniEnv& operator=(const ScopedJniEnv&) = delete;

  JNIEnv* get() const noexcept { return env_; }
  explicit operator bool() const noexcept { return env_ != nullptr; }

 private:
  JNIEnv* env_ = nullptr;
  bool attached_ = false;
};

class GlobalRefHolder {
 public:
  explicit GlobalRefHolder(jobject global_ref) noexcept : ref_(global_ref) {}
  ~GlobalRefHolder();

  GlobalRefHolder(const GlobalRefHolder&) = delete;
  GlobalRefHolder& operator=(const GlobalRefHolder&) = delete;

  jobject get() const noexcept { return ref_; }

 private:
  jobject ref_ = nullptr;
};

class ScopedNativeWindow {
 public:
  ScopedNativeWindow() noexcept = default;
  explicit ScopedNativeWindow(ANativeWindow* window) noexcept : window_(window) {}
  ~ScopedNativeWindow() { reset(); }

  ScopedNativeWindow(const ScopedNativeWindow&) = delete;
  ScopedNativeWindow& operator=(const ScopedNativeWindow&) = delete;

  ScopedNativeWindow(ScopedNativeWindow&& other) noexcept : window_(other.window_) {
    other.window_ = nullptr;
  }

  ScopedNativeWindow& operator=(ScopedNativeWindow&& other) noexcept {
    if (this != &other) {
      reset();
      window_ = other.window_;
      other.window_ = nullptr;
    }
    return *this;
  }

  ANativeWindow* get() const noexcept { return window_; }
  explicit operator bool() const noexcept { return window_ != nullptr; }

  void reset(ANativeWindow* next = nullptr) noexcept {
    if (window_ != nullptr) {
      ANativeWindow_release(window_);
    }
    window_ = next;
  }

 private:
  ANativeWindow* window_ = nullptr;
};

// ---- Cached JVM classes, methods, and enum constants (initialized in JNI_OnLoad) ----

struct JniCache {
  JavaVM* vm = nullptr;

  jclass cls_string = nullptr;
  jclass cls_float = nullptr;
  jmethodID mid_float_value_of = nullptr;
  jclass cls_array_list = nullptr;
  jmethodID mid_array_list_init = nullptr;
  jmethodID mid_array_list_add = nullptr;

  jclass cls_error_code = nullptr;
  jmethodID mid_error_code_from_code = nullptr;
  jclass cls_exception = nullptr;
  jmethodID mid_exception_init = nullptr;

  jclass cls_media_kind = nullptr;
  jobject media_kind_unknown = nullptr;
  jobject media_kind_video = nullptr;
  jobject media_kind_audio = nullptr;
  jobject media_kind_image = nullptr;

  jclass cls_player_state = nullptr;
  jobject player_state_stopped = nullptr;
  jobject player_state_playing = nullptr;
  jobject player_state_paused = nullptr;
  jobject player_state_scrubbing = nullptr;
  jobject player_state_eos = nullptr;
  jobject player_state_error = nullptr;

  jclass cls_export_state = nullptr;
  jobject export_state_idle = nullptr;
  jobject export_state_running = nullptr;
  jobject export_state_completed = nullptr;
  jobject export_state_cancelled = nullptr;
  jobject export_state_failed = nullptr;
  jobject export_state_paused = nullptr;

  jclass cls_media_info = nullptr;
  jmethodID mid_media_info_init = nullptr;

  jclass cls_export_preset_info = nullptr;
  jmethodID mid_export_preset_info_init = nullptr;

  jclass cls_clip_bounds = nullptr;
  jmethodID mid_clip_bounds_init = nullptr;

  jclass cls_perf_metric = nullptr;
  jmethodID mid_perf_metric_init = nullptr;

  jclass cls_playback_snapshot = nullptr;
  jmethodID mid_playback_snapshot_init = nullptr;

  jclass cls_export_snapshot = nullptr;
  jmethodID mid_export_snapshot_init = nullptr;

  jclass cls_export_checkpoint = nullptr;
  jmethodID mid_export_checkpoint_init = nullptr;

  jclass cls_raw_bgra_frame = nullptr;
  jmethodID mid_raw_bgra_frame_init = nullptr;

  jclass cls_runtime_event_bridge = nullptr;
  jmethodID mid_runtime_event_on = nullptr;

  jclass cls_player_progress_bridge = nullptr;
  jmethodID mid_player_progress_on = nullptr;

  jclass cls_export_progress_bridge = nullptr;
  jmethodID mid_export_progress_on = nullptr;

  jclass cls_cli_exit_code = nullptr;
  jmethodID mid_cli_exit_code_from_code = nullptr;

  jclass cls_cli_result = nullptr;
  jmethodID mid_cli_result_init = nullptr;

  jclass cls_cli_stream_bridge = nullptr;
  jmethodID mid_cli_stream_stdout = nullptr;
  jmethodID mid_cli_stream_stderr = nullptr;
};

const JniCache& jni_cache() noexcept;

// ---- 1s Rolling HUD Metrics Sink (1:1 parity with iOS HudMetricsSink) ----

struct PhaseBucket {
  std::vector<std::int64_t> samples;

  void add(std::int64_t ns) { samples.push_back(ns); }
  bool empty() const noexcept { return samples.empty(); }
  std::size_t count() const noexcept { return samples.size(); }
  std::pair<std::int64_t, std::int64_t> p50_p95_ns() const;
};

struct PerfMetricSummary {
  std::string name;
  std::size_t count = 0;
  double p50_ms = 0.0;
  double p95_ms = 0.0;
  double present_p50_ms = 0.0;
  double present_p95_ms = 0.0;
  bool has_present = false;
};

class HudMetricsSink final : public yacut::core::MetricsSink {
 public:
  void on_phase(const yacut::core::PhaseSample& sample) override;
  std::vector<PerfMetricSummary> latest() const;
  void clear();

 private:
  void snapshot_locked();

  mutable std::mutex mu_;
  std::unordered_map<std::string, std::unordered_map<std::string, PhaseBucket>> current_;
  std::vector<PerfMetricSummary> last_snapshot_;
  std::optional<std::chrono::steady_clock::time_point> window_start_;
};

// ---- Local file AssetOpener ----

class LocalFileAssetOpener final : public yacut::draft::AssetOpener {
 public:
  yacut::core::Status open(std::string_view, std::string_view path) override;
};

// ---- Shared EditorState guarded by HandleRegistry (zero UAF across close & async callbacks) ----

struct EditorState {
  std::mutex mutex;
  std::shared_ptr<yacut::editor::YACutEditor> editor;
  std::shared_ptr<yacut::platform::android::AndroidVideoSurface> surface;
  std::shared_ptr<yacut::platform::android::AAudioOutput> audio_output;
  std::shared_ptr<HudMetricsSink> metrics_sink;
  std::shared_ptr<yacut::core::Metrics> metrics;

  std::atomic<bool> closed{false};
  bool prefer_gpu = true;
  bool backgrounded = false;
  std::atomic<bool> is_scrubbing{false};
  std::atomic<bool> last_loop{false};
  std::atomic<float> last_volume{1.0F};
  std::atomic<bool> last_muted{false};
  std::atomic<std::uint16_t> last_error{static_cast<std::uint16_t>(yacut::core::ErrorCode::none)};

  yacut::core::FillMode last_fill_mode = yacut::core::FillMode::aspect_fit;
  bool last_enable_audio = true;
  yacut::editor::PlayerConfig last_player_config{};

  ~EditorState();
};

// Handle registry: maps jlong handle -> shared_ptr<EditorState> safely.
jlong register_editor_state(std::shared_ptr<EditorState> state);
std::shared_ptr<EditorState> lookup_editor_state(jlong handle);
std::shared_ptr<EditorState> unregister_editor_state(jlong handle);
void clear_cli_registries() noexcept;

// ---- Conversion & Exception Helpers ----

inline std::chrono::nanoseconds ms_to_ns(double ms) noexcept {
  return std::chrono::nanoseconds{static_cast<std::int64_t>(ms * 1'000'000.0)};
}

inline double ns_to_ms(std::chrono::nanoseconds ns) noexcept {
  return static_cast<double>(ns.count()) / 1'000'000.0;
}

std::string jstring_to_utf8(JNIEnv* env, jstring jstr);
ScopedLocalRef<jstring> utf8_to_jstring(JNIEnv* env, std::string_view sv);

yacut::core::FillMode to_cpp_fill_mode(jint value) noexcept;
SdkErrorCode to_sdk_error_code(yacut::core::ErrorCode code) noexcept;

void throw_yacut_exception(JNIEnv* env, SdkErrorCode code, std::string_view message,
                           jint raw_error_code = 0);
void throw_if_error(JNIEnv* env, yacut::core::Status status, std::string_view detail = {});

jobject make_playback_snapshot(JNIEnv* env, const yacut::core::TransportSnapshot& snap,
                               bool looping, float volume, bool muted, std::uint64_t presented,
                               bool scrubbing, yacut::core::ErrorCode last_error);
jobject make_export_snapshot(JNIEnv* env, const yacut::editor::ExportSnapshot& snap);
jobject make_export_checkpoint(JNIEnv* env, const yacut::editor::ExportCheckpoint& cp);

}  // namespace yacut::android_jni
