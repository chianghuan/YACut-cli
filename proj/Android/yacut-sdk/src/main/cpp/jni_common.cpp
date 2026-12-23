// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "jni_common.hpp"

#include <android/log.h>

#include <atomic>

namespace yacut::android_jni {

namespace {

constexpr const char* kLogTag = "YACutJNI";

JniCache g_cache{};
std::mutex g_registry_mutex;
std::unordered_map<jlong, std::shared_ptr<EditorState>> g_registry;
std::atomic<jlong> g_next_handle{1};

bool cache_class(JNIEnv* env, const char* name, jclass& out) {
  ScopedLocalRef<jclass> local(env, env->FindClass(name));
  if (!local) {
    __android_log_print(ANDROID_LOG_ERROR, kLogTag, "FindClass failed: %s", name);
    return false;
  }
  out = static_cast<jclass>(env->NewGlobalRef(local.get()));
  return out != nullptr;
}

bool cache_enum_field(JNIEnv* env, jclass cls, const char* field_name, const char* sig,
                      jobject& out) {
  jfieldID fid = env->GetStaticFieldID(cls, field_name, sig);
  if (fid == nullptr) {
    __android_log_print(ANDROID_LOG_ERROR, kLogTag, "GetStaticFieldID failed: %s %s", field_name,
                        sig);
    return false;
  }
  ScopedLocalRef<jobject> local(env, env->GetStaticObjectField(cls, fid));
  if (!local) {
    return false;
  }
  out = env->NewGlobalRef(local.get());
  return out != nullptr;
}

void delete_global_if_set(JNIEnv* env, jclass& cls) {
  if (cls != nullptr) {
    env->DeleteGlobalRef(cls);
    cls = nullptr;
  }
}

void delete_global_if_set(JNIEnv* env, jobject& obj) {
  if (obj != nullptr) {
    env->DeleteGlobalRef(obj);
    obj = nullptr;
  }
}

}  // namespace

const JniCache& jni_cache() noexcept { return g_cache; }

// ---- ScopedJniEnv ----

ScopedJniEnv::ScopedJniEnv() noexcept {
  if (g_cache.vm == nullptr) {
    return;
  }
  void* raw_env = nullptr;
  const jint res = g_cache.vm->GetEnv(&raw_env, JNI_VERSION_1_6);
  if (res == JNI_OK) {
    env_ = static_cast<JNIEnv*>(raw_env);
  } else if (res == JNI_EDETACHED) {
    JavaVMAttachArgs args{};
    args.version = JNI_VERSION_1_6;
    args.name = "yacut-jni-cb";
    args.group = nullptr;
    if (g_cache.vm->AttachCurrentThread(&env_, &args) == JNI_OK) {
      attached_ = true;
    } else {
      env_ = nullptr;
    }
  }
}

ScopedJniEnv::~ScopedJniEnv() {
  if (attached_ && g_cache.vm != nullptr) {
    g_cache.vm->DetachCurrentThread();
  }
}

// ---- GlobalRefHolder ----

GlobalRefHolder::~GlobalRefHolder() {
  if (ref_ == nullptr) {
    return;
  }
  ScopedJniEnv scoped;
  if (scoped) {
    scoped.get()->DeleteGlobalRef(ref_);
  }
  ref_ = nullptr;
}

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
  std::lock_guard<std::mutex> lock(mutex);
  closed.store(true, std::memory_order_release);
  if (editor != nullptr) {
    editor->set_runtime_event_callback({});
    editor->player().set_progress_callback({});
    editor->exporter().set_progress_callback({});
    static_cast<void>(editor->release_resources());
    editor.reset();
  }
  if (surface != nullptr) {
    surface->detach_window();
    surface.reset();
  }
  audio_output.reset();
  if (metrics_sink != nullptr) {
    metrics_sink->clear();
  }
}

jlong register_editor_state(std::shared_ptr<EditorState> state) {
  const jlong id = g_next_handle.fetch_add(1, std::memory_order_relaxed);
  std::lock_guard<std::mutex> lock(g_registry_mutex);
  g_registry.emplace(id, std::move(state));
  return id;
}

std::shared_ptr<EditorState> lookup_editor_state(jlong handle) {
  if (handle <= 0) {
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(g_registry_mutex);
  const auto it = g_registry.find(handle);
  return it != g_registry.end() ? it->second : nullptr;
}

std::shared_ptr<EditorState> unregister_editor_state(jlong handle) {
  if (handle <= 0) {
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(g_registry_mutex);
  const auto it = g_registry.find(handle);
  if (it == g_registry.end()) {
    return nullptr;
  }
  auto out = std::move(it->second);
  g_registry.erase(it);
  return out;
}

// ---- String & Enum Helpers ----

std::string jstring_to_utf8(JNIEnv* env, jstring jstr) {
  if (jstr == nullptr) {
    return {};
  }
  const char* chars = env->GetStringUTFChars(jstr, nullptr);
  if (chars == nullptr) {
    return {};
  }
  std::string out(chars);
  env->ReleaseStringUTFChars(jstr, chars);
  return out;
}

ScopedLocalRef<jstring> utf8_to_jstring(JNIEnv* env, std::string_view sv) {
  std::string null_terminated(sv);
  return ScopedLocalRef<jstring>(env, env->NewStringUTF(null_terminated.c_str()));
}

yacut::core::FillMode to_cpp_fill_mode(jint value) noexcept {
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

void throw_yacut_exception(JNIEnv* env, SdkErrorCode code, std::string_view message,
                           jint raw_error_code) {
  if (env->ExceptionCheck()) {
    return;
  }
  const auto& c = jni_cache();
  ScopedLocalRef<jobject> err_enum(
      env, env->CallStaticObjectMethod(c.cls_error_code, c.mid_error_code_from_code,
                                       static_cast<jint>(code)));
  ScopedLocalRef<jstring> jmsg = utf8_to_jstring(env, message);
  ScopedLocalRef<jthrowable> ex(
      env, static_cast<jthrowable>(env->NewObject(c.cls_exception, c.mid_exception_init,
                                                  err_enum.get(), jmsg.get(), raw_error_code)));
  if (ex) {
    env->Throw(ex.get());
  }
}

void throw_if_error(JNIEnv* env, yacut::core::Status status, std::string_view detail) {
  if (status.ok()) {
    return;
  }
  const auto code = status.error();
  const std::string_view msg = detail.empty() ? yacut::core::error_message(code) : detail;
  throw_yacut_exception(env, to_sdk_error_code(code), msg, static_cast<jint>(code));
}

// ---- Snapshot / Checkpoint Java Object Builders ----

jobject make_playback_snapshot(JNIEnv* env, const yacut::core::TransportSnapshot& snap,
                               bool looping, float volume, bool muted, std::uint64_t presented,
                               bool scrubbing, yacut::core::ErrorCode last_error) {
  const auto& c = jni_cache();
  jobject state_obj = c.player_state_stopped;
  if (scrubbing) {
    state_obj = c.player_state_scrubbing;
  } else {
    switch (snap.state) {
      case yacut::core::TransportState::playing:
        state_obj = c.player_state_playing;
        break;
      case yacut::core::TransportState::paused:
        state_obj = c.player_state_paused;
        break;
      case yacut::core::TransportState::stopped:
        state_obj = c.player_state_stopped;
        break;
    }
  }
  ScopedLocalRef<jobject> err_enum(
      env, env->CallStaticObjectMethod(c.cls_error_code, c.mid_error_code_from_code,
                                       static_cast<jint>(to_sdk_error_code(last_error))));
  return env->NewObject(c.cls_playback_snapshot, c.mid_playback_snapshot_init, state_obj,
                        static_cast<jdouble>(ns_to_ms(snap.playhead)),
                        static_cast<jdouble>(ns_to_ms(snap.duration)),
                        static_cast<jdouble>(snap.progress), static_cast<jdouble>(snap.speed),
                        static_cast<jlong>(snap.epoch), static_cast<jboolean>(looping),
                        static_cast<jfloat>(volume), static_cast<jboolean>(muted),
                        static_cast<jlong>(presented), static_cast<jlong>(0), err_enum.get());
}

jobject make_export_snapshot(JNIEnv* env, const yacut::editor::ExportSnapshot& snap) {
  const auto& c = jni_cache();
  jobject state_obj = c.export_state_idle;
  switch (snap.state) {
    case yacut::editor::ExportState::idle:
      state_obj = c.export_state_idle;
      break;
    case yacut::editor::ExportState::running:
      state_obj = c.export_state_running;
      break;
    case yacut::editor::ExportState::completed:
      state_obj = c.export_state_completed;
      break;
    case yacut::editor::ExportState::cancelled:
      state_obj = c.export_state_cancelled;
      break;
    case yacut::editor::ExportState::failed:
      state_obj = c.export_state_failed;
      break;
    case yacut::editor::ExportState::paused:
      state_obj = c.export_state_paused;
      break;
  }
  ScopedLocalRef<jstring> vbackend = utf8_to_jstring(env, snap.active_video_backend);
  ScopedLocalRef<jstring> abackend = utf8_to_jstring(env, snap.active_audio_backend);
  const auto err_code = snap.error.ok() ? SdkErrorCode::kOk : to_sdk_error_code(snap.error.error());
  ScopedLocalRef<jobject> err_enum(
      env, env->CallStaticObjectMethod(c.cls_error_code, c.mid_error_code_from_code,
                                       static_cast<jint>(err_code)));
  ScopedLocalRef<jstring> err_msg;
  if (!snap.error.ok()) {
    err_msg = utf8_to_jstring(env, yacut::core::error_message(snap.error.error()));
  }
  return env->NewObject(c.cls_export_snapshot, c.mid_export_snapshot_init, state_obj,
                        static_cast<jdouble>(snap.progress),
                        static_cast<jdouble>(ns_to_ms(snap.exported_pts)),
                        static_cast<jdouble>(ns_to_ms(snap.export_duration)),
                        static_cast<jdouble>(ns_to_ms(snap.draft_duration)),
                        static_cast<jlong>(snap.committed_frames),
                        static_cast<jlong>(snap.total_frames),
                        static_cast<jlong>(snap.bytes_written), vbackend.get(), abackend.get(),
                        err_enum.get(), err_msg.get());
}

jobject make_export_checkpoint(JNIEnv* env, const yacut::editor::ExportCheckpoint& cp) {
  const auto& c = jni_cache();
  ScopedLocalRef<jstring> j_out = utf8_to_jstring(env, cp.output_path);
  ScopedLocalRef<jstring> j_stage = utf8_to_jstring(env, cp.staging_dir);
  ScopedLocalRef<jstring> j_fp = utf8_to_jstring(env, cp.draft_fingerprint);
  ScopedLocalRef<jstring> j_json = utf8_to_jstring(env, cp.to_json());

  ScopedLocalRef<jobject> seg_list(
      env, env->NewObject(c.cls_array_list, c.mid_array_list_init,
                          static_cast<jint>(cp.segment_paths.size())));
  for (const auto& seg : cp.segment_paths) {
    ScopedLocalRef<jstring> j_seg = utf8_to_jstring(env, seg);
    env->CallBooleanMethod(seg_list.get(), c.mid_array_list_add, j_seg.get());
  }

  return env->NewObject(
      c.cls_export_checkpoint, c.mid_export_checkpoint_init, static_cast<jint>(cp.schema_version),
      j_out.get(), j_stage.get(), j_fp.get(), static_cast<jlong>(cp.next_video_frame_index),
      static_cast<jlong>(cp.total_video_frames), static_cast<jlong>(cp.next_audio_sample),
      static_cast<jlong>(cp.audio_pcm_frames),
      static_cast<jboolean>(cp.measured_lufs.has_value()),
      static_cast<jdouble>(cp.measured_lufs.value_or(0.0)), seg_list.get(),
      static_cast<jdouble>(ns_to_ms(cp.export_in)), static_cast<jdouble>(ns_to_ms(cp.export_out)),
      static_cast<jboolean>(cp.valid()), j_json.get());
}

}  // namespace yacut::android_jni

// ---- JNI_OnLoad / JNI_OnUnload ----

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* /*reserved*/) {
  using namespace yacut::android_jni;

  JNIEnv* env = nullptr;
  if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK || env == nullptr) {
    return JNI_ERR;
  }

  g_cache = JniCache{};
  g_cache.vm = vm;

  if (!cache_class(env, "java/lang/String", g_cache.cls_string) ||
      !cache_class(env, "java/lang/Float", g_cache.cls_float) ||
      !cache_class(env, "java/util/ArrayList", g_cache.cls_array_list) ||
      !cache_class(env, "com/yacut/sdk/YACutErrorCode", g_cache.cls_error_code) ||
      !cache_class(env, "com/yacut/sdk/YACutException", g_cache.cls_exception) ||
      !cache_class(env, "com/yacut/sdk/YACutMediaKind", g_cache.cls_media_kind) ||
      !cache_class(env, "com/yacut/sdk/YACutPlayerState", g_cache.cls_player_state) ||
      !cache_class(env, "com/yacut/sdk/YACutExportState", g_cache.cls_export_state) ||
      !cache_class(env, "com/yacut/sdk/YACutMediaInfo", g_cache.cls_media_info) ||
      !cache_class(env, "com/yacut/sdk/YACutExportPresetInfo", g_cache.cls_export_preset_info) ||
      !cache_class(env, "com/yacut/sdk/YACutClipBounds", g_cache.cls_clip_bounds) ||
      !cache_class(env, "com/yacut/sdk/YACutPerfMetric", g_cache.cls_perf_metric) ||
      !cache_class(env, "com/yacut/sdk/YACutPlaybackSnapshot", g_cache.cls_playback_snapshot) ||
      !cache_class(env, "com/yacut/sdk/YACutExportSnapshot", g_cache.cls_export_snapshot) ||
      !cache_class(env, "com/yacut/sdk/YACutExportCheckpoint", g_cache.cls_export_checkpoint) ||
      !cache_class(env, "com/yacut/sdk/YACutNative$RawBgraFrame", g_cache.cls_raw_bgra_frame) ||
      !cache_class(env, "com/yacut/sdk/YACutNative$RuntimeEventBridge",
                   g_cache.cls_runtime_event_bridge) ||
      !cache_class(env, "com/yacut/sdk/YACutNative$PlayerProgressBridge",
                   g_cache.cls_player_progress_bridge) ||
      !cache_class(env, "com/yacut/sdk/YACutNative$ExportProgressBridge",
                   g_cache.cls_export_progress_bridge) ||
      !cache_class(env, "com/yacut/sdk/YACutCliExitCode", g_cache.cls_cli_exit_code) ||
      !cache_class(env, "com/yacut/sdk/YACutCliResult", g_cache.cls_cli_result) ||
      !cache_class(env, "com/yacut/sdk/YACutNative$CliStreamBridge",
                   g_cache.cls_cli_stream_bridge)) {
    return JNI_ERR;
  }

  g_cache.mid_float_value_of =
      env->GetStaticMethodID(g_cache.cls_float, "valueOf", "(F)Ljava/lang/Float;");
  g_cache.mid_array_list_init = env->GetMethodID(g_cache.cls_array_list, "<init>", "(I)V");
  g_cache.mid_array_list_add =
      env->GetMethodID(g_cache.cls_array_list, "add", "(Ljava/lang/Object;)Z");

  g_cache.mid_error_code_from_code = env->GetStaticMethodID(
      g_cache.cls_error_code, "fromCode", "(I)Lcom/yacut/sdk/YACutErrorCode;");
  g_cache.mid_exception_init = env->GetMethodID(
      g_cache.cls_exception, "<init>", "(Lcom/yacut/sdk/YACutErrorCode;Ljava/lang/String;I)V");

  if (!cache_enum_field(env, g_cache.cls_media_kind, "UNKNOWN", "Lcom/yacut/sdk/YACutMediaKind;",
                        g_cache.media_kind_unknown) ||
      !cache_enum_field(env, g_cache.cls_media_kind, "VIDEO", "Lcom/yacut/sdk/YACutMediaKind;",
                        g_cache.media_kind_video) ||
      !cache_enum_field(env, g_cache.cls_media_kind, "AUDIO", "Lcom/yacut/sdk/YACutMediaKind;",
                        g_cache.media_kind_audio) ||
      !cache_enum_field(env, g_cache.cls_media_kind, "IMAGE", "Lcom/yacut/sdk/YACutMediaKind;",
                        g_cache.media_kind_image)) {
    return JNI_ERR;
  }

  if (!cache_enum_field(env, g_cache.cls_player_state, "STOPPED",
                        "Lcom/yacut/sdk/YACutPlayerState;", g_cache.player_state_stopped) ||
      !cache_enum_field(env, g_cache.cls_player_state, "PLAYING",
                        "Lcom/yacut/sdk/YACutPlayerState;", g_cache.player_state_playing) ||
      !cache_enum_field(env, g_cache.cls_player_state, "PAUSED",
                        "Lcom/yacut/sdk/YACutPlayerState;", g_cache.player_state_paused) ||
      !cache_enum_field(env, g_cache.cls_player_state, "SCRUBBING",
                        "Lcom/yacut/sdk/YACutPlayerState;", g_cache.player_state_scrubbing) ||
      !cache_enum_field(env, g_cache.cls_player_state, "END_OF_STREAM",
                        "Lcom/yacut/sdk/YACutPlayerState;", g_cache.player_state_eos) ||
      !cache_enum_field(env, g_cache.cls_player_state, "ERROR",
                        "Lcom/yacut/sdk/YACutPlayerState;", g_cache.player_state_error)) {
    return JNI_ERR;
  }

  if (!cache_enum_field(env, g_cache.cls_export_state, "IDLE", "Lcom/yacut/sdk/YACutExportState;",
                        g_cache.export_state_idle) ||
      !cache_enum_field(env, g_cache.cls_export_state, "RUNNING",
                        "Lcom/yacut/sdk/YACutExportState;", g_cache.export_state_running) ||
      !cache_enum_field(env, g_cache.cls_export_state, "COMPLETED",
                        "Lcom/yacut/sdk/YACutExportState;", g_cache.export_state_completed) ||
      !cache_enum_field(env, g_cache.cls_export_state, "CANCELLED",
                        "Lcom/yacut/sdk/YACutExportState;", g_cache.export_state_cancelled) ||
      !cache_enum_field(env, g_cache.cls_export_state, "FAILED",
                        "Lcom/yacut/sdk/YACutExportState;", g_cache.export_state_failed) ||
      !cache_enum_field(env, g_cache.cls_export_state, "PAUSED",
                        "Lcom/yacut/sdk/YACutExportState;", g_cache.export_state_paused)) {
    return JNI_ERR;
  }

  g_cache.mid_media_info_init = env->GetMethodID(
      g_cache.cls_media_info, "<init>",
      "(Lcom/yacut/sdk/YACutMediaKind;Ljava/lang/String;JJDIIIIZZZLjava/lang/String;Ljava/lang/String;IIZI)V");
  g_cache.mid_export_preset_info_init = env->GetMethodID(
      g_cache.cls_export_preset_info, "<init>",
      "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;IIJJLjava/lang/Float;)V");
  g_cache.mid_clip_bounds_init =
      env->GetMethodID(g_cache.cls_clip_bounds, "<init>", "(Ljava/lang/String;Ljava/lang/String;IDDDD)V");
  g_cache.mid_perf_metric_init =
      env->GetMethodID(g_cache.cls_perf_metric, "<init>", "(Ljava/lang/String;DDIZDD)V");
  g_cache.mid_playback_snapshot_init = env->GetMethodID(
      g_cache.cls_playback_snapshot, "<init>",
      "(Lcom/yacut/sdk/YACutPlayerState;DDDDJZFZJJLcom/yacut/sdk/YACutErrorCode;)V");
  g_cache.mid_export_snapshot_init = env->GetMethodID(
      g_cache.cls_export_snapshot, "<init>",
      "(Lcom/yacut/sdk/YACutExportState;DDDDJJJLjava/lang/String;Ljava/lang/String;Lcom/yacut/sdk/YACutErrorCode;Ljava/lang/String;)V");
  g_cache.mid_export_checkpoint_init = env->GetMethodID(
      g_cache.cls_export_checkpoint, "<init>",
      "(ILjava/lang/String;Ljava/lang/String;Ljava/lang/String;JJJJZDLjava/util/List;DDZLjava/lang/String;)V");
  g_cache.mid_raw_bgra_frame_init =
      env->GetMethodID(g_cache.cls_raw_bgra_frame, "<init>", "(IIIDD[B)V");

  g_cache.mid_runtime_event_on = env->GetMethodID(
      g_cache.cls_runtime_event_bridge, "onRuntimeEvent", "(IILjava/lang/String;)V");
  g_cache.mid_player_progress_on = env->GetMethodID(
      g_cache.cls_player_progress_bridge, "onPlayerProgress",
      "(Lcom/yacut/sdk/YACutPlaybackSnapshot;)V");
  g_cache.mid_export_progress_on = env->GetMethodID(
      g_cache.cls_export_progress_bridge, "onExportProgress",
      "(Lcom/yacut/sdk/YACutExportSnapshot;)V");

  g_cache.mid_cli_exit_code_from_code = env->GetStaticMethodID(
      g_cache.cls_cli_exit_code, "fromCode", "(I)Lcom/yacut/sdk/YACutCliExitCode;");
  g_cache.mid_cli_result_init = env->GetMethodID(
      g_cache.cls_cli_result, "<init>",
      "(Lcom/yacut/sdk/YACutCliExitCode;Ljava/lang/String;Ljava/lang/String;)V");
  g_cache.mid_cli_stream_stdout =
      env->GetMethodID(g_cache.cls_cli_stream_bridge, "onStdout", "(Ljava/lang/String;)V");
  g_cache.mid_cli_stream_stderr =
      env->GetMethodID(g_cache.cls_cli_stream_bridge, "onStderr", "(Ljava/lang/String;)V");

  if (env->ExceptionCheck() || g_cache.mid_float_value_of == nullptr ||
      g_cache.mid_array_list_init == nullptr || g_cache.mid_array_list_add == nullptr ||
      g_cache.mid_error_code_from_code == nullptr || g_cache.mid_exception_init == nullptr ||
      g_cache.mid_media_info_init == nullptr || g_cache.mid_export_preset_info_init == nullptr ||
      g_cache.mid_clip_bounds_init == nullptr || g_cache.mid_perf_metric_init == nullptr ||
      g_cache.mid_playback_snapshot_init == nullptr || g_cache.mid_export_snapshot_init == nullptr ||
      g_cache.mid_export_checkpoint_init == nullptr || g_cache.mid_raw_bgra_frame_init == nullptr ||
      g_cache.mid_runtime_event_on == nullptr || g_cache.mid_player_progress_on == nullptr ||
      g_cache.mid_export_progress_on == nullptr || g_cache.mid_cli_exit_code_from_code == nullptr ||
      g_cache.mid_cli_result_init == nullptr || g_cache.mid_cli_stream_stdout == nullptr ||
      g_cache.mid_cli_stream_stderr == nullptr) {
    __android_log_print(ANDROID_LOG_ERROR, kLogTag, "Failed to resolve one or more JNI method IDs");
    return JNI_ERR;
  }

  return JNI_VERSION_1_6;
}

JNIEXPORT void JNICALL JNI_OnUnload(JavaVM* vm, void* /*reserved*/) {
  using namespace yacut::android_jni;

  clear_cli_registries();

  {
    std::lock_guard<std::mutex> lock(g_registry_mutex);
    g_registry.clear();
  }

  JNIEnv* env = nullptr;
  if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK || env == nullptr) {
    return;
  }

  delete_global_if_set(env, g_cache.cls_string);
  delete_global_if_set(env, g_cache.cls_float);
  delete_global_if_set(env, g_cache.cls_array_list);
  delete_global_if_set(env, g_cache.cls_error_code);
  delete_global_if_set(env, g_cache.cls_exception);
  delete_global_if_set(env, g_cache.cls_media_kind);
  delete_global_if_set(env, g_cache.media_kind_unknown);
  delete_global_if_set(env, g_cache.media_kind_video);
  delete_global_if_set(env, g_cache.media_kind_audio);
  delete_global_if_set(env, g_cache.media_kind_image);
  delete_global_if_set(env, g_cache.cls_player_state);
  delete_global_if_set(env, g_cache.player_state_stopped);
  delete_global_if_set(env, g_cache.player_state_playing);
  delete_global_if_set(env, g_cache.player_state_paused);
  delete_global_if_set(env, g_cache.player_state_scrubbing);
  delete_global_if_set(env, g_cache.player_state_eos);
  delete_global_if_set(env, g_cache.player_state_error);
  delete_global_if_set(env, g_cache.cls_export_state);
  delete_global_if_set(env, g_cache.export_state_idle);
  delete_global_if_set(env, g_cache.export_state_running);
  delete_global_if_set(env, g_cache.export_state_completed);
  delete_global_if_set(env, g_cache.export_state_cancelled);
  delete_global_if_set(env, g_cache.export_state_failed);
  delete_global_if_set(env, g_cache.export_state_paused);
  delete_global_if_set(env, g_cache.cls_media_info);
  delete_global_if_set(env, g_cache.cls_export_preset_info);
  delete_global_if_set(env, g_cache.cls_clip_bounds);
  delete_global_if_set(env, g_cache.cls_perf_metric);
  delete_global_if_set(env, g_cache.cls_playback_snapshot);
  delete_global_if_set(env, g_cache.cls_export_snapshot);
  delete_global_if_set(env, g_cache.cls_export_checkpoint);
  delete_global_if_set(env, g_cache.cls_raw_bgra_frame);
  delete_global_if_set(env, g_cache.cls_runtime_event_bridge);
  delete_global_if_set(env, g_cache.cls_player_progress_bridge);
  delete_global_if_set(env, g_cache.cls_export_progress_bridge);
  delete_global_if_set(env, g_cache.cls_cli_exit_code);
  delete_global_if_set(env, g_cache.cls_cli_result);
  delete_global_if_set(env, g_cache.cls_cli_stream_bridge);
  g_cache = JniCache{};
}
