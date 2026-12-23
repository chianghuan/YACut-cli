// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <ace/xcomponent/native_interface_xcomponent.h>
#include <hilog/log.h>
#include <napi/native_api.h>
#include <native_window/external_window.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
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
#include "yacut/platform/ohos/ohos_audio_output.hpp"
#include "yacut/platform/ohos/ohos_backends.hpp"
#include "yacut/platform/ohos/ohos_video_surface.hpp"

namespace yacut::ohos_napi {

inline constexpr unsigned int kLogDomain = 0xD002A00;
inline constexpr const char* kLogTag = "YACutNAPI";

#define YACUT_OHOS_LOGI(fmt, ...) \
  OH_LOG_Print(LOG_APP, LOG_INFO, yacut::ohos_napi::kLogDomain, yacut::ohos_napi::kLogTag, fmt, ##__VA_ARGS__)
#define YACUT_OHOS_LOGW(fmt, ...) \
  OH_LOG_Print(LOG_APP, LOG_WARN, yacut::ohos_napi::kLogDomain, yacut::ohos_napi::kLogTag, fmt, ##__VA_ARGS__)
#define YACUT_OHOS_LOGE(fmt, ...) \
  OH_LOG_Print(LOG_APP, LOG_ERROR, yacut::ohos_napi::kLogDomain, yacut::ohos_napi::kLogTag, fmt, ##__VA_ARGS__)

// ---- Unified SDK Error Code (1:1 with Android YACutErrorCode & iOS YACutErrorCode) ----

enum class SdkErrorCode : std::int32_t {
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

// ---- Thread-Safe N-API Callback Wrapper (napi_threadsafe_function) ----

template <typename Payload>
class TsfnCallback {
 public:
  using JsDispatchFn = void (*)(napi_env env, napi_value js_cb, Payload&& payload);

  TsfnCallback() noexcept = default;
  ~TsfnCallback() { reset(); }

  TsfnCallback(const TsfnCallback&) = delete;
  TsfnCallback& operator=(const TsfnCallback&) = delete;

  static std::shared_ptr<TsfnCallback> create(napi_env env, napi_value js_func,
                                              const char* resource_name,
                                              JsDispatchFn dispatch_fn) {
    if (env == nullptr || js_func == nullptr || dispatch_fn == nullptr) {
      return nullptr;
    }
    napi_valuetype type = napi_undefined;
    if (napi_typeof(env, js_func, &type) != napi_ok || type != napi_function) {
      return nullptr;
    }

    auto holder = std::make_shared<TsfnCallback>();
    holder->dispatch_fn_ = dispatch_fn;

    napi_value async_name = nullptr;
    if (napi_create_string_utf8(env, resource_name, NAPI_AUTO_LENGTH, &async_name) != napi_ok) {
      return nullptr;
    }

    napi_threadsafe_function tsfn = nullptr;
    const napi_status st = napi_create_threadsafe_function(
        env, js_func, nullptr, async_name, 0 /* unlimited queue */, 1 /* initial thread count */,
        nullptr, nullptr, reinterpret_cast<void*>(dispatch_fn), &TsfnCallback::call_js_cb, &tsfn);
    if (st != napi_ok || tsfn == nullptr) {
      return nullptr;
    }
    holder->tsfn_ = tsfn;
    return holder;
  }

  bool call(Payload payload) const noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    if (tsfn_ == nullptr) {
      return false;
    }
    auto* boxed = new Payload(std::move(payload));
    const napi_status st = napi_call_threadsafe_function(tsfn_, boxed, napi_tsfn_nonblocking);
    if (st != napi_ok) {
      delete boxed;
      return false;
    }
    return true;
  }

  void reset() noexcept {
    napi_threadsafe_function to_release = nullptr;
    {
      std::lock_guard<std::mutex> lock(mu_);
      to_release = tsfn_;
      tsfn_ = nullptr;
    }
    if (to_release != nullptr) {
      napi_release_threadsafe_function(to_release, napi_tsfn_release);
    }
  }

 private:
  static void call_js_cb(napi_env env, napi_value js_cb, void* context, void* data) {
    std::unique_ptr<Payload> boxed(static_cast<Payload*>(data));
    if (env == nullptr || js_cb == nullptr || context == nullptr || !boxed) {
      return;
    }
    auto fn = reinterpret_cast<JsDispatchFn>(context);
    fn(env, js_cb, std::move(*boxed));
  }

  mutable std::mutex mu_;
  napi_threadsafe_function tsfn_ = nullptr;
  JsDispatchFn dispatch_fn_ = nullptr;
};

// ---- 1s Rolling HUD Metrics Sink (1:1 parity with Android & iOS HudMetricsSink) ----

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

struct RuntimeEventPayload {
  std::int32_t kind = 0;
  std::int32_t error_code = 0;
  std::string message;
};

struct PlaybackSnapshotPayload {
  yacut::core::TransportSnapshot transport{};
  bool looping = false;
  float volume = 1.0F;
  bool muted = false;
  std::uint64_t presented = 0;
  bool scrubbing = false;
  yacut::core::ErrorCode last_error = yacut::core::ErrorCode::none;
};

struct EditorState {
  std::mutex mutex;
  std::shared_ptr<yacut::editor::YACutEditor> editor;
  std::shared_ptr<yacut::platform::ohos::OhosVideoSurface> surface;
  std::shared_ptr<yacut::platform::ohos::OhosAudioOutput> audio_output;
  std::shared_ptr<HudMetricsSink> metrics_sink;
  std::shared_ptr<yacut::core::Metrics> metrics;

  std::string bound_surface_id;

  std::shared_ptr<TsfnCallback<RuntimeEventPayload>> runtime_event_tsfn;
  std::shared_ptr<TsfnCallback<PlaybackSnapshotPayload>> player_progress_tsfn;
  std::shared_ptr<TsfnCallback<yacut::editor::ExportSnapshot>> export_progress_tsfn;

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

std::int64_t register_editor_state(std::shared_ptr<EditorState> state);
std::shared_ptr<EditorState> lookup_editor_state(std::int64_t handle);
std::shared_ptr<EditorState> unregister_editor_state(std::int64_t handle);

// ---- XComponent OHNativeWindow* Registry ----

struct XComponentSurfaceSnapshot {
  OHNativeWindow* window = nullptr;  // caller must unreference if non-null
  std::uint32_t width = 0;
  std::uint32_t height = 0;
};

class ScopedOhosNativeWindow {
 public:
  ScopedOhosNativeWindow() noexcept = default;
  explicit ScopedOhosNativeWindow(OHNativeWindow* window) noexcept : window_(window) {}
  ~ScopedOhosNativeWindow() { reset(); }

  ScopedOhosNativeWindow(const ScopedOhosNativeWindow&) = delete;
  ScopedOhosNativeWindow& operator=(const ScopedOhosNativeWindow&) = delete;

  ScopedOhosNativeWindow(ScopedOhosNativeWindow&& other) noexcept : window_(other.window_) {
    other.window_ = nullptr;
  }

  ScopedOhosNativeWindow& operator=(ScopedOhosNativeWindow&& other) noexcept {
    if (this != &other) {
      reset();
      window_ = other.window_;
      other.window_ = nullptr;
    }
    return *this;
  }

  OHNativeWindow* get() const noexcept { return window_; }
  explicit operator bool() const noexcept { return window_ != nullptr; }

  void reset(OHNativeWindow* next = nullptr) noexcept {
    if (window_ != nullptr) {
      OH_NativeWindow_NativeObjectUnreference(window_);
    }
    window_ = next;
  }

 private:
  OHNativeWindow* window_ = nullptr;
};

void xcomponent_on_surface_created(const std::string& surface_id, OHNativeWindow* window,
                                   std::uint32_t width, std::uint32_t height);
void xcomponent_on_surface_changed(const std::string& surface_id, OHNativeWindow* window,
                                   std::uint32_t width, std::uint32_t height);
void xcomponent_on_surface_destroyed(const std::string& surface_id);

bool xcomponent_lookup_surface(const std::string& surface_id, ScopedOhosNativeWindow& out_window,
                               std::uint32_t& out_width, std::uint32_t& out_height);
void xcomponent_bind_editor(const std::string& surface_id, std::shared_ptr<EditorState> state);
void xcomponent_unbind_editor(const std::string& surface_id, const EditorState* expected_state);

// ---- Time & Enum Conversions ----

inline std::chrono::nanoseconds ms_to_ns(double ms) noexcept {
  return std::chrono::nanoseconds{static_cast<std::int64_t>(ms * 1'000'000.0)};
}

inline double ns_to_ms(std::chrono::nanoseconds ns) noexcept {
  return static_cast<double>(ns.count()) / 1'000'000.0;
}

yacut::core::FillMode to_cpp_fill_mode(std::int32_t value) noexcept;
SdkErrorCode to_sdk_error_code(yacut::core::ErrorCode code) noexcept;

// ---- Safe N-API Value Helpers ----

napi_value make_undefined(napi_env env);
napi_value make_null(napi_env env);
napi_value make_bool(napi_env env, bool value);
napi_value make_int32(napi_env env, std::int32_t value);
napi_value make_int64(napi_env env, std::int64_t value);
napi_value make_double(napi_env env, double value);
napi_value make_string(napi_env env, std::string_view value);

bool is_null_or_undefined(napi_env env, napi_value value);
std::string get_string(napi_env env, napi_value value, std::string default_val = {});
std::int32_t get_int32(napi_env env, napi_value value, std::int32_t default_val = 0);
std::int64_t get_int64(napi_env env, napi_value value, std::int64_t default_val = 0);
double get_double(napi_env env, napi_value value, double default_val = 0.0);
bool get_bool(napi_env env, napi_value value, bool default_val = false);

napi_value get_named_prop(napi_env env, napi_value obj, const char* key);
std::string get_prop_string(napi_env env, napi_value obj, const char* key,
                            std::string default_val = {});
std::int32_t get_prop_int32(napi_env env, napi_value obj, const char* key,
                            std::int32_t default_val = 0);
std::int64_t get_prop_int64(napi_env env, napi_value obj, const char* key,
                            std::int64_t default_val = 0);
double get_prop_double(napi_env env, napi_value obj, const char* key, double default_val = 0.0);
bool get_prop_bool(napi_env env, napi_value obj, const char* key, bool default_val = false);

void set_prop(napi_env env, napi_value obj, const char* key, napi_value val);
void set_prop_string(napi_env env, napi_value obj, const char* key, std::string_view val);
void set_prop_int32(napi_env env, napi_value obj, const char* key, std::int32_t val);
void set_prop_int64(napi_env env, napi_value obj, const char* key, std::int64_t val);
void set_prop_double(napi_env env, napi_value obj, const char* key, double val);
void set_prop_bool(napi_env env, napi_value obj, const char* key, bool val);

// ---- Error Throwing ----

void throw_yacut_error(napi_env env, SdkErrorCode code, std::string_view message,
                       std::int32_t raw_error_code = 0);
bool throw_if_error(napi_env env, yacut::core::Status status, std::string_view detail = {});

// ---- JS Object Builders ----

napi_value make_string_array(napi_env env, const std::vector<std::string>& items);
napi_value make_playback_snapshot(napi_env env, const PlaybackSnapshotPayload& snap);
napi_value make_export_snapshot(napi_env env, const yacut::editor::ExportSnapshot& snap);
napi_value make_export_checkpoint(napi_env env, const yacut::editor::ExportCheckpoint& cp);
napi_value make_clip_bounds(napi_env env, const yacut::editor::ClipBounds& b, std::uint32_t cw,
                            std::uint32_t ch);
napi_value make_perf_metric(napi_env env, const PerfMetricSummary& m);

// ---- Module Registration Hooks ----

void register_editor_exports(std::vector<napi_property_descriptor>& props);
void register_cli_exports(std::vector<napi_property_descriptor>& props);

}  // namespace yacut::ohos_napi
