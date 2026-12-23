// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "napi_common.hpp"

#include <atomic>

namespace yacut::ohos_napi {

namespace {

std::mutex g_editor_registry_mutex;
std::unordered_map<std::int64_t, std::shared_ptr<EditorState>> g_editor_registry;
std::atomic<std::int64_t> g_next_editor_handle{1};

struct XComponentSurfaceEntry {
  OHNativeWindow* window = nullptr;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::weak_ptr<EditorState> bound_editor;
};

std::mutex g_xcomponent_mutex;
std::unordered_map<std::string, XComponentSurfaceEntry> g_xcomponent_surfaces;

}  // namespace

// ---- PhaseBucket & HudMetricsSink ----

std::pair<std::int64_t, std::int64_t> PhaseBucket::p50_p95_ns() const {
  if (samples.empty()) {
    return {0, 0};
  }
  std::vector<std::int64_t> sorted = samples;
  std::sort(sorted.begin(), sorted.end());
  auto pick = [&](double p) -> std::int64_t {
    if (sorted.size() == 1U) {
      return sorted[0];
    }
    const double idx = p * static_cast<double>(sorted.size() - 1U);
    const std::size_t lo = static_cast<std::size_t>(idx);
    const std::size_t hi = std::min(lo + 1U, sorted.size() - 1U);
    const double frac = idx - static_cast<double>(lo);
    return static_cast<std::int64_t>(static_cast<double>(sorted[lo]) * (1.0 - frac) +
                                     static_cast<double>(sorted[hi]) * frac);
  };
  return {pick(0.5), pick(0.95)};
}

void HudMetricsSink::on_phase(const yacut::core::PhaseSample& sample) {
  const std::lock_guard<std::mutex> lock(mu_);
  const auto now = std::chrono::steady_clock::now();
  if (!window_start_.has_value()) {
    window_start_ = now;
  } else if (now - *window_start_ >= std::chrono::seconds(1)) {
    snapshot_locked();
    current_.clear();
    window_start_ = now;
  }
  const char* key = nullptr;
  if (sample.phase == yacut::core::WaitPhase::present) {
    key = "present";
  } else if (sample.phase == yacut::core::WaitPhase::wall) {
    key = "wall";
  } else {
    return;
  }
  current_[std::string(sample.node)][key].add(sample.duration.count());
}

std::vector<PerfMetricSummary> HudMetricsSink::latest() const {
  const std::lock_guard<std::mutex> lock(mu_);
  return last_snapshot_;
}

void HudMetricsSink::clear() {
  const std::lock_guard<std::mutex> lock(mu_);
  current_.clear();
  last_snapshot_.clear();
  window_start_.reset();
}

void HudMetricsSink::snapshot_locked() {
  auto to_ms = [](std::int64_t ns) noexcept -> double {
    return static_cast<double>(ns) / 1'000'000.0;
  };
  std::vector<PerfMetricSummary> out;
  out.reserve(current_.size());
  for (const auto& [node, phases] : current_) {
    PerfMetricSummary item;
    item.name = node;
    if (const auto wit = phases.find("wall"); wit != phases.end() && !wit->second.empty()) {
      auto [p50, p95] = wit->second.p50_p95_ns();
      item.count = wit->second.count();
      item.p50_ms = to_ms(p50);
      item.p95_ms = to_ms(p95);
    }
    if (const auto pit = phases.find("present"); pit != phases.end() && !pit->second.empty()) {
      auto [p50, p95] = pit->second.p50_p95_ns();
      item.present_p50_ms = to_ms(p50);
      item.present_p95_ms = to_ms(p95);
      item.has_present = true;
      if (item.count == 0U) {
        item.count = pit->second.count();
      }
    }
    if (item.count > 0U) {
      out.push_back(std::move(item));
    }
  }
  std::sort(out.begin(), out.end(), [](const PerfMetricSummary& a, const PerfMetricSummary& b) {
    return a.name < b.name;
  });
  last_snapshot_ = std::move(out);
}

// ---- LocalFileAssetOpener ----

yacut::core::Status LocalFileAssetOpener::open(std::string_view, std::string_view path) {
  const std::string text(path);
  const std::u8string encoded(text.begin(), text.end());
  std::error_code ec;
  if (!std::filesystem::is_regular_file(std::filesystem::path(encoded), ec) || ec) {
    return yacut::core::ErrorCode::container_open_failed;
  }
  return {};
}

// ---- EditorState & HandleRegistry ----

EditorState::~EditorState() {
  std::string surface_id_copy;
  {
    std::lock_guard<std::mutex> lock(mutex);
    closed.store(true, std::memory_order_release);
    surface_id_copy = std::move(bound_surface_id);
    if (editor != nullptr) {
      editor->set_runtime_event_callback({});
      editor->player().set_progress_callback({});
      editor->exporter().set_progress_callback({});
      static_cast<void>(editor->release_resources());
      editor.reset();
    }
    if (runtime_event_tsfn != nullptr) {
      runtime_event_tsfn->reset();
      runtime_event_tsfn.reset();
    }
    if (player_progress_tsfn != nullptr) {
      player_progress_tsfn->reset();
      player_progress_tsfn.reset();
    }
    if (export_progress_tsfn != nullptr) {
      export_progress_tsfn->reset();
      export_progress_tsfn.reset();
    }
    if (surface != nullptr) {
      surface->clear_native_window();
      surface.reset();
    }
    audio_output.reset();
    if (metrics_sink != nullptr) {
      metrics_sink->clear();
    }
  }
  if (!surface_id_copy.empty()) {
    xcomponent_unbind_editor(surface_id_copy, this);
  }
}

std::int64_t register_editor_state(std::shared_ptr<EditorState> state) {
  const std::int64_t id = g_next_editor_handle.fetch_add(1, std::memory_order_relaxed);
  std::lock_guard<std::mutex> lock(g_editor_registry_mutex);
  g_editor_registry.emplace(id, std::move(state));
  return id;
}

std::shared_ptr<EditorState> lookup_editor_state(std::int64_t handle) {
  if (handle <= 0) {
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(g_editor_registry_mutex);
  const auto it = g_editor_registry.find(handle);
  return it != g_editor_registry.end() ? it->second : nullptr;
}

std::shared_ptr<EditorState> unregister_editor_state(std::int64_t handle) {
  if (handle <= 0) {
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(g_editor_registry_mutex);
  const auto it = g_editor_registry.find(handle);
  if (it == g_editor_registry.end()) {
    return nullptr;
  }
  auto out = std::move(it->second);
  g_editor_registry.erase(it);
  return out;
}

// ---- XComponent OHNativeWindow* Registry ----

void xcomponent_on_surface_created(const std::string& surface_id, OHNativeWindow* window,
                                   std::uint32_t width, std::uint32_t height) {
  if (surface_id.empty() || window == nullptr) {
    return;
  }
  OH_NativeWindow_NativeObjectReference(window);
  OHNativeWindow* old_window = nullptr;
  std::shared_ptr<EditorState> bound;
  {
    std::lock_guard<std::mutex> lock(g_xcomponent_mutex);
    auto& entry = g_xcomponent_surfaces[surface_id];
    old_window = entry.window;
    entry.window = window;
    entry.width = width;
    entry.height = height;
    bound = entry.bound_editor.lock();
  }
  if (old_window != nullptr) {
    OH_NativeWindow_NativeObjectUnreference(old_window);
  }
  if (bound != nullptr && !bound->closed.load(std::memory_order_acquire)) {
    std::lock_guard<std::mutex> lock(bound->mutex);
    if (bound->surface != nullptr) {
      bound->surface->set_native_window(window, width, height);
    }
  }
  YACUT_OHOS_LOGI("XComponent surface created: id=%{public}s size=%{public}ux%{public}u",
                  surface_id.c_str(), width, height);
}

void xcomponent_on_surface_changed(const std::string& surface_id, OHNativeWindow* window,
                                   std::uint32_t width, std::uint32_t height) {
  if (surface_id.empty()) {
    return;
  }
  std::shared_ptr<EditorState> bound;
  OHNativeWindow* old_window = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_xcomponent_mutex);
    auto& entry = g_xcomponent_surfaces[surface_id];
    if (window != nullptr && entry.window != window) {
      OH_NativeWindow_NativeObjectReference(window);
      old_window = entry.window;
      entry.window = window;
    }
    entry.width = width;
    entry.height = height;
    bound = entry.bound_editor.lock();
  }
  if (old_window != nullptr) {
    OH_NativeWindow_NativeObjectUnreference(old_window);
  }
  if (bound != nullptr && !bound->closed.load(std::memory_order_acquire)) {
    std::shared_ptr<yacut::platform::ohos::OhosVideoSurface> surf;
    {
      std::lock_guard<std::mutex> lock(bound->mutex);
      surf = bound->surface;
    }
    if (surf != nullptr) {
      surf->on_surface_resized(std::max<std::uint32_t>(1U, width),
                               std::max<std::uint32_t>(1U, height));
    }
  }
}

void xcomponent_on_surface_destroyed(const std::string& surface_id) {
  if (surface_id.empty()) {
    return;
  }
  OHNativeWindow* old_window = nullptr;
  std::shared_ptr<EditorState> bound;
  {
    std::lock_guard<std::mutex> lock(g_xcomponent_mutex);
    const auto it = g_xcomponent_surfaces.find(surface_id);
    if (it != g_xcomponent_surfaces.end()) {
      old_window = it->second.window;
      bound = it->second.bound_editor.lock();
      g_xcomponent_surfaces.erase(it);
    }
  }
  // Synchronously drain & detach OHNativeWindow* BEFORE returning from OnSurfaceDestroyed
  // so no GPU/CPU frame submission races against OHOS window teardown.
  if (bound != nullptr && !bound->closed.load(std::memory_order_acquire)) {
    std::lock_guard<std::mutex> lock(bound->mutex);
    if (bound->editor != nullptr) {
      static_cast<void>(bound->editor->replace_surface(nullptr));
    }
    if (bound->surface != nullptr) {
      bound->surface->clear_native_window();
      bound->surface.reset();
    }
    if (bound->bound_surface_id == surface_id) {
      bound->bound_surface_id.clear();
    }
  }
  if (old_window != nullptr) {
    OH_NativeWindow_NativeObjectUnreference(old_window);
  }
  YACUT_OHOS_LOGI("XComponent surface destroyed: id=%{public}s", surface_id.c_str());
}

bool xcomponent_lookup_surface(const std::string& surface_id, ScopedOhosNativeWindow& out_window,
                               std::uint32_t& out_width, std::uint32_t& out_height) {
  std::lock_guard<std::mutex> lock(g_xcomponent_mutex);
  const auto it = g_xcomponent_surfaces.find(surface_id);
  if (it == g_xcomponent_surfaces.end() || it->second.window == nullptr) {
    return false;
  }
  OH_NativeWindow_NativeObjectReference(it->second.window);
  out_window.reset(it->second.window);
  out_width = it->second.width;
  out_height = it->second.height;
  return true;
}

void xcomponent_bind_editor(const std::string& surface_id, std::shared_ptr<EditorState> state) {
  if (surface_id.empty()) {
    return;
  }
  std::lock_guard<std::mutex> lock(g_xcomponent_mutex);
  auto it = g_xcomponent_surfaces.find(surface_id);
  if (it != g_xcomponent_surfaces.end()) {
    it->second.bound_editor = std::move(state);
  }
}

void xcomponent_unbind_editor(const std::string& surface_id, const EditorState* expected_state) {
  if (surface_id.empty()) {
    return;
  }
  std::lock_guard<std::mutex> lock(g_xcomponent_mutex);
  auto it = g_xcomponent_surfaces.find(surface_id);
  if (it == g_xcomponent_surfaces.end()) {
    return;
  }
  auto current = it->second.bound_editor.lock();
  if (current == nullptr || current.get() == expected_state) {
    it->second.bound_editor.reset();
  }
}

// ---- Enum Conversions ----

yacut::core::FillMode to_cpp_fill_mode(std::int32_t value) noexcept {
  switch (value) {
    case 1:
      return yacut::core::FillMode::aspect_fill;
    case 2:
      return yacut::core::FillMode::stretch;
    case 0:
    default:
      return yacut::core::FillMode::aspect_fit;
  }
}

SdkErrorCode to_sdk_error_code(yacut::core::ErrorCode code) noexcept {
  using yacut::core::ErrorCode;
  switch (code) {
    case ErrorCode::none:
      return SdkErrorCode::kOk;
    case ErrorCode::invalid_argument:
      return SdkErrorCode::kInvalidArgument;
    case ErrorCode::not_registered:
      return SdkErrorCode::kNotFound;
    case ErrorCode::not_ready:
    case ErrorCode::shutting_down:
    case ErrorCode::no_slot:
      return SdkErrorCode::kNotReady;
    case ErrorCode::cancelled:
      return SdkErrorCode::kCancelled;
    case ErrorCode::container_open_failed:
    case ErrorCode::container_seek_failed:
    case ErrorCode::container_read_failed:
    case ErrorCode::container_write_failed:
      return SdkErrorCode::kContainerOpenFailed;
    case ErrorCode::decode_failed:
    case ErrorCode::missing_parameter_sets:
      return SdkErrorCode::kDecodeFailed;
    case ErrorCode::session_invalidated:
      return SdkErrorCode::kSessionInvalidated;
    case ErrorCode::unsupported_format:
    case ErrorCode::audio_encode_config_unsupported:
      return SdkErrorCode::kUnsupported;
    case ErrorCode::render_failed:
      return SdkErrorCode::kRenderFailed;
    case ErrorCode::surface_lost:
      return SdkErrorCode::kSurfaceLost;
    case ErrorCode::device_lost:
      return SdkErrorCode::kDeviceLost;
    case ErrorCode::encode_failed:
    case ErrorCode::audio_encode_failed:
      return SdkErrorCode::kEncodeFailed;
    case ErrorCode::mux_pts_not_monotonic:
      return SdkErrorCode::kMuxFailed;
    case ErrorCode::audio_failed:
      return SdkErrorCode::kAudioFailed;
    default:
      return SdkErrorCode::kInternal;
  }
}

// ---- Safe N-API Value Helpers ----

napi_value make_undefined(napi_env env) {
  napi_value out = nullptr;
  napi_get_undefined(env, &out);
  return out;
}

napi_value make_null(napi_env env) {
  napi_value out = nullptr;
  napi_get_null(env, &out);
  return out;
}

napi_value make_bool(napi_env env, bool value) {
  napi_value out = nullptr;
  napi_get_boolean(env, value, &out);
  return out;
}

napi_value make_int32(napi_env env, std::int32_t value) {
  napi_value out = nullptr;
  napi_create_int32(env, value, &out);
  return out;
}

napi_value make_int64(napi_env env, std::int64_t value) {
  napi_value out = nullptr;
  napi_create_int64(env, value, &out);
  return out;
}

napi_value make_double(napi_env env, double value) {
  napi_value out = nullptr;
  napi_create_double(env, value, &out);
  return out;
}

napi_value make_string(napi_env env, std::string_view value) {
  napi_value out = nullptr;
  napi_create_string_utf8(env, value.data(), value.size(), &out);
  return out;
}

bool is_null_or_undefined(napi_env env, napi_value value) {
  if (value == nullptr) {
    return true;
  }
  napi_valuetype t = napi_undefined;
  if (napi_typeof(env, value, &t) != napi_ok) {
    return true;
  }
  return t == napi_undefined || t == napi_null;
}

std::string get_string(napi_env env, napi_value value, std::string default_val) {
  if (is_null_or_undefined(env, value)) {
    return default_val;
  }
  napi_valuetype t = napi_undefined;
  if (napi_typeof(env, value, &t) != napi_ok || t != napi_string) {
    return default_val;
  }
  std::size_t len = 0;
  if (napi_get_value_string_utf8(env, value, nullptr, 0, &len) != napi_ok) {
    return default_val;
  }
  std::string out(len, '\0');
  if (len > 0) {
    std::size_t written = 0;
    if (napi_get_value_string_utf8(env, value, out.data(), len + 1, &written) != napi_ok) {
      return default_val;
    }
    out.resize(written);
  }
  return out;
}

std::int32_t get_int32(napi_env env, napi_value value, std::int32_t default_val) {
  if (is_null_or_undefined(env, value)) {
    return default_val;
  }
  std::int32_t out = default_val;
  if (napi_get_value_int32(env, value, &out) != napi_ok) {
    return default_val;
  }
  return out;
}

std::int64_t get_int64(napi_env env, napi_value value, std::int64_t default_val) {
  if (is_null_or_undefined(env, value)) {
    return default_val;
  }
  std::int64_t out = default_val;
  if (napi_get_value_int64(env, value, &out) != napi_ok) {
    return default_val;
  }
  return out;
}

double get_double(napi_env env, napi_value value, double default_val) {
  if (is_null_or_undefined(env, value)) {
    return default_val;
  }
  double out = default_val;
  if (napi_get_value_double(env, value, &out) != napi_ok) {
    return default_val;
  }
  return out;
}

bool get_bool(napi_env env, napi_value value, bool default_val) {
  if (is_null_or_undefined(env, value)) {
    return default_val;
  }
  bool out = default_val;
  if (napi_get_value_bool(env, value, &out) != napi_ok) {
    return default_val;
  }
  return out;
}

napi_value get_named_prop(napi_env env, napi_value obj, const char* key) {
  if (is_null_or_undefined(env, obj)) {
    return nullptr;
  }
  napi_valuetype t = napi_undefined;
  if (napi_typeof(env, obj, &t) != napi_ok || t != napi_object) {
    return nullptr;
  }
  bool has = false;
  if (napi_has_named_property(env, obj, key, &has) != napi_ok || !has) {
    return nullptr;
  }
  napi_value val = nullptr;
  if (napi_get_named_property(env, obj, key, &val) != napi_ok) {
    return nullptr;
  }
  return val;
}

std::string get_prop_string(napi_env env, napi_value obj, const char* key,
                            std::string default_val) {
  return get_string(env, get_named_prop(env, obj, key), std::move(default_val));
}

std::int32_t get_prop_int32(napi_env env, napi_value obj, const char* key,
                            std::int32_t default_val) {
  return get_int32(env, get_named_prop(env, obj, key), default_val);
}

std::int64_t get_prop_int64(napi_env env, napi_value obj, const char* key,
                            std::int64_t default_val) {
  return get_int64(env, get_named_prop(env, obj, key), default_val);
}

double get_prop_double(napi_env env, napi_value obj, const char* key, double default_val) {
  return get_double(env, get_named_prop(env, obj, key), default_val);
}

bool get_prop_bool(napi_env env, napi_value obj, const char* key, bool default_val) {
  return get_bool(env, get_named_prop(env, obj, key), default_val);
}

void set_prop(napi_env env, napi_value obj, const char* key, napi_value val) {
  if (obj != nullptr && val != nullptr) {
    napi_set_named_property(env, obj, key, val);
  }
}

void set_prop_string(napi_env env, napi_value obj, const char* key, std::string_view val) {
  set_prop(env, obj, key, make_string(env, val));
}

void set_prop_int32(napi_env env, napi_value obj, const char* key, std::int32_t val) {
  set_prop(env, obj, key, make_int32(env, val));
}

void set_prop_int64(napi_env env, napi_value obj, const char* key, std::int64_t val) {
  set_prop(env, obj, key, make_int64(env, val));
}

void set_prop_double(napi_env env, napi_value obj, const char* key, double val) {
  set_prop(env, obj, key, make_double(env, val));
}

void set_prop_bool(napi_env env, napi_value obj, const char* key, bool val) {
  set_prop(env, obj, key, make_bool(env, val));
}

// ---- Error Throwing ----

void throw_yacut_error(napi_env env, SdkErrorCode code, std::string_view message,
                       std::int32_t raw_error_code) {
  bool pending = false;
  if (napi_is_exception_pending(env, &pending) == napi_ok && pending) {
    return;
  }
  napi_value err_code_str = make_string(env, std::to_string(static_cast<std::int32_t>(code)));
  napi_value err_msg = make_string(env, message);
  napi_value err_obj = nullptr;
  if (napi_create_error(env, err_code_str, err_msg, &err_obj) == napi_ok && err_obj != nullptr) {
    set_prop_int32(env, err_obj, "yacutCode", static_cast<std::int32_t>(code));
    set_prop_int32(env, err_obj, "rawErrorCode", raw_error_code);
    napi_throw(env, err_obj);
  } else {
    std::string fallback(message);
    napi_throw_error(env, nullptr, fallback.c_str());
  }
}

bool throw_if_error(napi_env env, yacut::core::Status status, std::string_view detail) {
  if (status.ok()) {
    return false;
  }
  const auto code = status.error();
  const std::string_view msg = detail.empty() ? yacut::core::error_message(code) : detail;
  throw_yacut_error(env, to_sdk_error_code(code), msg, static_cast<std::int32_t>(code));
  return true;
}

// ---- JS Object Builders ----

napi_value make_string_array(napi_env env, const std::vector<std::string>& items) {
  napi_value arr = nullptr;
  napi_create_array_with_length(env, items.size(), &arr);
  for (std::size_t i = 0; i < items.size(); ++i) {
    napi_set_element(env, arr, static_cast<std::uint32_t>(i), make_string(env, items[i]));
  }
  return arr;
}

napi_value make_playback_snapshot(napi_env env, const PlaybackSnapshotPayload& p) {
  napi_value obj = nullptr;
  napi_create_object(env, &obj);
  std::int32_t state_val = 0;  // STOPPED
  if (p.scrubbing) {
    state_val = 3;  // SCRUBBING
  } else {
    switch (p.transport.state) {
      case yacut::core::TransportState::playing:
        state_val = 1;  // PLAYING
        break;
      case yacut::core::TransportState::paused:
        state_val = 2;  // PAUSED
        break;
      case yacut::core::TransportState::stopped:
        state_val = 0;  // STOPPED
        break;
    }
  }
  set_prop_int32(env, obj, "state", state_val);
  set_prop_double(env, obj, "playheadMs", ns_to_ms(p.transport.playhead));
  set_prop_double(env, obj, "durationMs", ns_to_ms(p.transport.duration));
  set_prop_double(env, obj, "progress", p.transport.progress);
  set_prop_double(env, obj, "speed", p.transport.speed);
  set_prop_int64(env, obj, "epoch", static_cast<std::int64_t>(p.transport.epoch));
  set_prop_bool(env, obj, "looping", p.looping);
  set_prop_double(env, obj, "volume", static_cast<double>(p.volume));
  set_prop_bool(env, obj, "muted", p.muted);
  set_prop_int64(env, obj, "presentedFrames", static_cast<std::int64_t>(p.presented));
  set_prop_int64(env, obj, "droppedFrames", 0);
  set_prop_int32(env, obj, "lastError", static_cast<std::int32_t>(to_sdk_error_code(p.last_error)));
  return obj;
}

napi_value make_export_snapshot(napi_env env, const yacut::editor::ExportSnapshot& snap) {
  napi_value obj = nullptr;
  napi_create_object(env, &obj);
  std::int32_t state_val = 0;
  switch (snap.state) {
    case yacut::editor::ExportState::idle:
      state_val = 0;
      break;
    case yacut::editor::ExportState::running:
      state_val = 1;
      break;
    case yacut::editor::ExportState::completed:
      state_val = 2;
      break;
    case yacut::editor::ExportState::cancelled:
      state_val = 3;
      break;
    case yacut::editor::ExportState::failed:
      state_val = 4;
      break;
    case yacut::editor::ExportState::paused:
      state_val = 5;
      break;
  }
  set_prop_int32(env, obj, "state", state_val);
  set_prop_double(env, obj, "progress", snap.progress);
  set_prop_double(env, obj, "exportedPtsMs", ns_to_ms(snap.exported_pts));
  set_prop_double(env, obj, "exportDurationMs", ns_to_ms(snap.export_duration));
  set_prop_double(env, obj, "draftDurationMs", ns_to_ms(snap.draft_duration));
  set_prop_int64(env, obj, "committedFrames", static_cast<std::int64_t>(snap.committed_frames));
  set_prop_int64(env, obj, "totalFrames", static_cast<std::int64_t>(snap.total_frames));
  set_prop_int64(env, obj, "bytesWritten", static_cast<std::int64_t>(snap.bytes_written));
  set_prop_string(env, obj, "activeVideoBackend", snap.active_video_backend);
  set_prop_string(env, obj, "activeAudioBackend", snap.active_audio_backend);
  const auto err_code =
      snap.error.ok() ? SdkErrorCode::kOk : to_sdk_error_code(snap.error.error());
  set_prop_int32(env, obj, "errorCode", static_cast<std::int32_t>(err_code));
  if (!snap.error.ok()) {
    set_prop_string(env, obj, "errorMessage", yacut::core::error_message(snap.error.error()));
  } else {
    set_prop(env, obj, "errorMessage", make_undefined(env));
  }
  return obj;
}

napi_value make_export_checkpoint(napi_env env, const yacut::editor::ExportCheckpoint& cp) {
  napi_value obj = nullptr;
  napi_create_object(env, &obj);
  set_prop_int32(env, obj, "schemaVersion", static_cast<std::int32_t>(cp.schema_version));
  set_prop_string(env, obj, "outputPath", cp.output_path);
  set_prop_string(env, obj, "stagingDir", cp.staging_dir);
  set_prop_string(env, obj, "draftFingerprint", cp.draft_fingerprint);
  set_prop_int64(env, obj, "nextVideoFrameIndex", static_cast<std::int64_t>(cp.next_video_frame_index));
  set_prop_int64(env, obj, "totalVideoFrames", static_cast<std::int64_t>(cp.total_video_frames));
  set_prop_int64(env, obj, "nextAudioSample", static_cast<std::int64_t>(cp.next_audio_sample));
  set_prop_int64(env, obj, "audioPcmFrames", static_cast<std::int64_t>(cp.audio_pcm_frames));
  set_prop_bool(env, obj, "hasMeasuredLufs", cp.measured_lufs.has_value());
  set_prop_double(env, obj, "measuredLufs", cp.measured_lufs.value_or(0.0));
  set_prop(env, obj, "segmentPaths", make_string_array(env, cp.segment_paths));
  set_prop_double(env, obj, "exportInMs", ns_to_ms(cp.export_in));
  set_prop_double(env, obj, "exportOutMs", ns_to_ms(cp.export_out));
  set_prop_bool(env, obj, "isValid", cp.valid());
  set_prop_string(env, obj, "rawJson", cp.to_json());
  return obj;
}

napi_value make_clip_bounds(napi_env env, const yacut::editor::ClipBounds& b, std::uint32_t cw,
                            std::uint32_t ch) {
  napi_value obj = nullptr;
  napi_create_object(env, &obj);
  const double inv_w = cw > 0U ? 1.0 / static_cast<double>(cw) : 0.0;
  const double inv_h = ch > 0U ? 1.0 / static_cast<double>(ch) : 0.0;
  set_prop_string(env, obj, "trackId", b.track_id);
  set_prop_string(env, obj, "clipId", b.clip_id);
  set_prop_int32(env, obj, "layer", static_cast<std::int32_t>(b.layer));
  set_prop_double(env, obj, "normX", b.bounds.min_x * inv_w);
  set_prop_double(env, obj, "normY", b.bounds.min_y * inv_h);
  set_prop_double(env, obj, "normWidth", b.bounds.width() * inv_w);
  set_prop_double(env, obj, "normHeight", b.bounds.height() * inv_h);
  return obj;
}

napi_value make_perf_metric(napi_env env, const PerfMetricSummary& m) {
  napi_value obj = nullptr;
  napi_create_object(env, &obj);
  set_prop_string(env, obj, "name", m.name);
  set_prop_double(env, obj, "p50Ms", m.p50_ms);
  set_prop_double(env, obj, "p95Ms", m.p95_ms);
  set_prop_int32(env, obj, "sampleCount", static_cast<std::int32_t>(m.count));
  set_prop_bool(env, obj, "hasPresent", m.has_present);
  set_prop_double(env, obj, "presentP50Ms", m.present_p50_ms);
  set_prop_double(env, obj, "presentP95Ms", m.present_p95_ms);
  return obj;
}

}  // namespace yacut::ohos_napi
