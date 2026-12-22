// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "jni_common.hpp"

#include <mutex>

#include "yacut/editor/presets.hpp"

using namespace yacut::android_jni;

namespace {

yacut::editor::WorkingPrecision to_cpp_precision(jint p) noexcept {
  switch (p) {
    case 1:
      return yacut::editor::WorkingPrecision::bit8;
    case 2:
      return yacut::editor::WorkingPrecision::float16;
    case 0:
    default:
      return yacut::editor::WorkingPrecision::auto_detect;
  }
}

yacut::editor::WorkingColorSpace to_cpp_color_space(jint cs) noexcept {
  switch (cs) {
    case 1:
      return yacut::editor::WorkingColorSpace::display_p3;
    case 2:
      return yacut::editor::WorkingColorSpace::bt2020_hdr;
    case 3:
      return yacut::editor::WorkingColorSpace::aces_cg;
    case 0:
    default:
      return yacut::editor::WorkingColorSpace::bt709_sdr;
  }
}

jint to_runtime_event_kind(yacut::editor::RuntimeEventKind kind) noexcept {
  switch (kind) {
    case yacut::editor::RuntimeEventKind::surface_lost:
      return 0;
    case yacut::editor::RuntimeEventKind::device_lost:
      return 1;
    case yacut::editor::RuntimeEventKind::audio_fallback_silent:
      return 2;
    case yacut::editor::RuntimeEventKind::audio_recovered:
      return 3;
    case yacut::editor::RuntimeEventKind::export_suspended:
      return 4;
  }
  return 0;
}

jobject make_clip_bounds_obj(JNIEnv* env, const yacut::editor::ClipBounds& b, std::uint32_t cw,
                             std::uint32_t ch) {
  const auto& c = jni_cache();
  ScopedLocalRef<jstring> j_track = utf8_to_jstring(env, b.track_id);
  ScopedLocalRef<jstring> j_clip = utf8_to_jstring(env, b.clip_id);
  const double inv_w = cw > 0U ? 1.0 / static_cast<double>(cw) : 0.0;
  const double inv_h = ch > 0U ? 1.0 / static_cast<double>(ch) : 0.0;
  return env->NewObject(c.cls_clip_bounds, c.mid_clip_bounds_init, j_track.get(), j_clip.get(),
                        static_cast<jint>(b.layer), static_cast<jdouble>(b.bounds.min_x * inv_w),
                        static_cast<jdouble>(b.bounds.min_y * inv_h),
                        static_cast<jdouble>(b.bounds.width() * inv_w),
                        static_cast<jdouble>(b.bounds.height() * inv_h));
}

jobjectArray make_string_array(JNIEnv* env, const std::vector<std::string>& items) {
  const auto& c = jni_cache();
  ScopedLocalRef<jobjectArray> arr(
      env, env->NewObjectArray(static_cast<jsize>(items.size()), c.cls_string, nullptr));
  if (!arr) {
    return nullptr;
  }
  for (std::size_t i = 0; i < items.size(); ++i) {
    ScopedLocalRef<jstring> s = utf8_to_jstring(env, items[i]);
    env->SetObjectArrayElement(arr.get(), static_cast<jsize>(i), s.get());
  }
  return arr.release();
}

yacut::editor::ExportConfig build_export_config(
    const yacut::editor::YACutEditor& editor, const std::string& output_path,
    const std::string& preset_name, const std::string& container_format, jint fps_num, jint fps_den,
    jint width, jint height, jlong bitrate_bps, jdouble in_ms, jdouble out_ms,
    jboolean video_enabled, jboolean audio_enabled, jboolean prefer_hardware, jboolean fast_start) {
  yacut::editor::ExportConfig out{};
  if (!preset_name.empty()) {
    if (const auto preset = yacut::editor::parse_export_preset(preset_name); preset.has_value()) {
      out = yacut::editor::make_export_config(*preset, output_path);
    } else {
      out.output_path = output_path;
    }
  } else {
    out.output_path = output_path;
  }

  if (!container_format.empty()) {
    out.container.format = container_format;
  }
  out.container.fast_start = (fast_start == JNI_TRUE);
  if (width > 0) {
    out.video.width = static_cast<std::uint32_t>(width);
  }
  if (height > 0) {
    out.video.height = static_cast<std::uint32_t>(height);
  }
  if (fps_num > 0 && fps_den > 0) {
    out.video.fps =
        yacut::core::RationalFps{static_cast<std::uint32_t>(fps_num),
                                 static_cast<std::uint32_t>(fps_den)};
  } else {
    out.video.fps = editor.fps();
  }
  if (bitrate_bps > 0) {
    out.video.rate_control.mode = yacut::hal::VideoRateControlMode::vbr;
    out.video.rate_control.target_bitrate_bps = static_cast<std::uint64_t>(bitrate_bps);
  }
  out.video.enabled = (video_enabled == JNI_TRUE);
  out.audio.enabled = (audio_enabled == JNI_TRUE);
  if (prefer_hardware == JNI_FALSE) {
    out.video.preferred_backend = "ffmpeg_soft";
  }
  if (in_ms > 0.0) {
    out.export_in = ms_to_ns(in_ms);
  }
  if (out_ms > 0.0) {
    out.export_out = ms_to_ns(out_ms);
  }
  return out;
}

}  // namespace

extern "C" {

JNIEXPORT jlong JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorCreate(
    JNIEnv* env, jclass /*clazz*/, jstring j_resource_root, jint fps_num, jint fps_den,
    jboolean prefer_gpu, jint working_precision, jint working_color_space,
    jint decode_session_soft_limit, jboolean enable_metrics) {
  yacut::editor::EditorConfig cfg{};
  const std::string root = jstring_to_utf8(env, j_resource_root);
  cfg.resource_root = root.empty() ? std::string(".") : root;
  cfg.asset_opener = std::make_shared<LocalFileAssetOpener>();
  cfg.fps = yacut::core::RationalFps{
      static_cast<std::uint32_t>(std::max<jint>(1, fps_num)),
      static_cast<std::uint32_t>(std::max<jint>(1, fps_den)),
  };
  cfg.prefer_gpu = (prefer_gpu == JNI_TRUE);
  cfg.working_precision = to_cpp_precision(working_precision);
  cfg.working_color_space = to_cpp_color_space(working_color_space);
  if (decode_session_soft_limit >= 0) {
    cfg.decode_session_soft_limit = static_cast<std::size_t>(decode_session_soft_limit);
  }

  auto created = yacut::editor::YACutEditor::create(std::move(cfg));
  if (!created) {
    throw_if_error(env, created.error());
    return 0;
  }

  auto state = std::make_shared<EditorState>();
  state->prefer_gpu = (prefer_gpu == JNI_TRUE);
  state->editor = std::shared_ptr<yacut::editor::YACutEditor>(std::move(created.value()));

  static std::once_flag s_backend_init_log_once;
  std::call_once(s_backend_init_log_once, []() {});
  static_cast<void>(
      yacut::platform::android::register_android_backends(state->editor->backends()));

  if (enable_metrics == JNI_TRUE) {
    state->metrics_sink = std::make_shared<HudMetricsSink>();
    state->metrics = std::make_shared<yacut::core::Metrics>(state->metrics_sink);
    state->editor->set_metrics(state->metrics);
  }

  return register_editor_state(std::move(state));
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorClose(JNIEnv* /*env*/,
                                                                        jclass /*clazz*/,
                                                                        jlong handle) {
  auto state = unregister_editor_state(handle);
  if (state == nullptr) {
    return;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  state->closed.store(true, std::memory_order_release);
  if (state->editor != nullptr) {
    state->editor->set_runtime_event_callback({});
    state->editor->player().set_progress_callback({});
    state->editor->exporter().set_progress_callback({});
    static_cast<void>(state->editor->release_resources());
    state->editor.reset();
  }
  if (state->surface != nullptr) {
    state->surface->detach_window();
    state->surface.reset();
  }
  state->audio_output.reset();
  if (state->metrics_sink != nullptr) {
    state->metrics_sink->clear();
  }
}

JNIEXPORT jobjectArray JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorLoad(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jstring j_draft_json) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return nullptr;
  }
  const std::string json = jstring_to_utf8(env, j_draft_json);
  if (json.empty()) {
    throw_yacut_exception(env, SdkErrorCode::kInvalidArgument, "Draft JSON is empty");
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return nullptr;
  }
  const auto st = state->editor->load(json);
  if (!st.ok()) {
    throw_if_error(env, st);
    return nullptr;
  }
  return make_string_array(env, state->editor->warnings());
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorUpdateParams(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jstring j_patch_json) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }
  const std::string patch = jstring_to_utf8(env, j_patch_json);
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }
  throw_if_error(env, state->editor->update_params(patch));
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorRegisterEffectPackage(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jstring j_package_id, jstring j_local_path) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }
  const std::string pkg_id = jstring_to_utf8(env, j_package_id);
  const std::string local_path = jstring_to_utf8(env, j_local_path);
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }
  throw_if_error(env, state->editor->register_effect_package(pkg_id, std::filesystem::path(local_path)));
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorUnregisterEffectPackage(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jstring j_package_id) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return;
  }
  const std::string pkg_id = jstring_to_utf8(env, j_package_id);
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor != nullptr) {
    state->editor->unregister_effect_package(pkg_id);
  }
}

JNIEXPORT jlong JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorClone(JNIEnv* env,
                                                                         jclass /*clazz*/,
                                                                         jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return 0;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return 0;
  }
  auto cloned = state->editor->clone();
  if (!cloned) {
    throw_if_error(env, cloned.error());
    return 0;
  }
  auto new_state = std::make_shared<EditorState>();
  new_state->prefer_gpu = state->prefer_gpu;
  new_state->editor = std::shared_ptr<yacut::editor::YACutEditor>(std::move(cloned.value()));
  return register_editor_state(std::move(new_state));
}

JNIEXPORT jboolean JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorIsLoaded(JNIEnv* /*env*/,
                                                                               jclass /*clazz*/,
                                                                               jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return JNI_FALSE;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return (state->editor != nullptr && state->editor->loaded()) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jdouble JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorDurationMs(JNIEnv* /*env*/,
                                                                                jclass /*clazz*/,
                                                                                jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return 0.0;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return state->editor != nullptr ? ns_to_ms(state->editor->duration()) : 0.0;
}

JNIEXPORT jint JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorCanvasWidth(JNIEnv* /*env*/,
                                                                              jclass /*clazz*/,
                                                                              jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return state->editor != nullptr ? static_cast<jint>(state->editor->canvas_width()) : 0;
}

JNIEXPORT jint JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorCanvasHeight(JNIEnv* /*env*/,
                                                                               jclass /*clazz*/,
                                                                               jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return state->editor != nullptr ? static_cast<jint>(state->editor->canvas_height()) : 0;
}

JNIEXPORT jint JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorFpsNum(JNIEnv* /*env*/,
                                                                         jclass /*clazz*/,
                                                                         jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return 30;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return state->editor != nullptr ? static_cast<jint>(state->editor->fps().num) : 30;
}

JNIEXPORT jint JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorFpsDen(JNIEnv* /*env*/,
                                                                         jclass /*clazz*/,
                                                                         jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return 1;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return state->editor != nullptr ? static_cast<jint>(state->editor->fps().den) : 1;
}

JNIEXPORT jobjectArray JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorWarnings(JNIEnv* env,
                                                                                   jclass /*clazz*/,
                                                                                   jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return make_string_array(env, {});
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    return make_string_array(env, {});
  }
  return make_string_array(env, state->editor->warnings());
}

JNIEXPORT jint JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorCurrentTarget(JNIEnv* /*env*/,
                                                                                jclass /*clazz*/,
                                                                                jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    return 0;
  }
  switch (state->editor->current_target()) {
    case yacut::editor::EditorTarget::player:
      return 1;
    case yacut::editor::EditorTarget::exporter:
      return 2;
    case yacut::editor::EditorTarget::grabber:
      return 3;
    case yacut::editor::EditorTarget::none:
    default:
      return 0;
  }
}

JNIEXPORT jboolean JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorUsingGpuRenderer(
    JNIEnv* /*env*/, jclass /*clazz*/, jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return JNI_FALSE;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return (state->editor != nullptr && state->editor->using_gpu_renderer()) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorUsingVulkanSurface(
    JNIEnv* /*env*/, jclass /*clazz*/, jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return JNI_FALSE;
  }
  std::shared_ptr<yacut::platform::android::AndroidVideoSurface> surf;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    surf = state->surface;
  }
  return (surf != nullptr && surf->using_vulkan()) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jlong JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorPresentedFrames(JNIEnv* /*env*/,
                                                                                   jclass /*clazz*/,
                                                                                   jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return 0;
  }
  std::shared_ptr<yacut::platform::android::AndroidVideoSurface> surf;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    surf = state->surface;
  }
  return surf != nullptr ? static_cast<jlong>(surf->presented()) : 0;
}

JNIEXPORT jobject JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorHitTest(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jdouble ms, jdouble norm_x, jdouble norm_y) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    return nullptr;
  }
  const auto hit = state->editor->hit_test(ms_to_ns(std::max(0.0, ms)), norm_x, norm_y);
  if (!hit.has_value()) {
    return nullptr;
  }
  return make_clip_bounds_obj(env, *hit, state->editor->canvas_width(),
                              state->editor->canvas_height());
}

JNIEXPORT jobjectArray JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorQueryLayerBounds(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jdouble ms) {
  const auto& c = jni_cache();
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return env->NewObjectArray(0, c.cls_clip_bounds, nullptr);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    return env->NewObjectArray(0, c.cls_clip_bounds, nullptr);
  }
  const auto list = state->editor->query_layer_bounds(ms_to_ns(std::max(0.0, ms)));
  const auto cw = state->editor->canvas_width();
  const auto ch = state->editor->canvas_height();
  ScopedLocalRef<jobjectArray> arr(
      env, env->NewObjectArray(static_cast<jsize>(list.size()), c.cls_clip_bounds, nullptr));
  if (!arr) {
    return nullptr;
  }
  for (std::size_t i = 0; i < list.size(); ++i) {
    ScopedLocalRef<jobject> item(env, make_clip_bounds_obj(env, list[i], cw, ch));
    env->SetObjectArrayElement(arr.get(), static_cast<jsize>(i), item.get());
  }
  return arr.release();
}

JNIEXPORT jstring JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorDumpPlan(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jboolean has_ms, jdouble ms) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return utf8_to_jstring(env, "").release();
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    return utf8_to_jstring(env, "").release();
  }
  const std::string dump = (has_ms == JNI_TRUE)
                               ? state->editor->dump_plan(ms_to_ns(std::max(0.0, ms)))
                               : state->editor->dump_plan();
  return utf8_to_jstring(env, dump).release();
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorAttachPlayer(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jboolean is_retarget, jobject j_surface,
    jint width, jint height, jint fps_num, jint fps_den, jboolean loop, jfloat initial_volume,
    jboolean initial_muted, jint fill_mode, jfloat preview_scale, jboolean enable_audio,
    jboolean allow_silent_audio_fallback) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }
  if (j_surface == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kInvalidArgument, "Android Surface is null");
    return;
  }
  ScopedNativeWindow window(ANativeWindow_fromSurface(env, j_surface));
  if (!window) {
    throw_yacut_exception(env, SdkErrorCode::kInvalidArgument,
                          "Failed to acquire ANativeWindow from Surface");
    return;
  }

  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }

  const auto cpp_fill_mode = to_cpp_fill_mode(fill_mode);
  yacut::platform::android::AndroidSurfaceConfig surf_cfg{};
  surf_cfg.native_window = window.get();
  surf_cfg.width = static_cast<std::uint32_t>(std::max<jint>(1, width));
  surf_cfg.height = static_cast<std::uint32_t>(std::max<jint>(1, height));
  surf_cfg.fill_mode = cpp_fill_mode;
  surf_cfg.prefer_vulkan = state->prefer_gpu;
  surf_cfg.enable_hdr = false;

  auto surface = std::make_shared<yacut::platform::android::AndroidVideoSurface>(surf_cfg);
  surface->set_backgrounded(state->backgrounded);

  std::shared_ptr<yacut::platform::android::AAudioOutput> audio_out;
  if (enable_audio == JNI_TRUE) {
    audio_out = std::make_shared<yacut::platform::android::AAudioOutput>();
  }

  yacut::editor::PlayerConfig player_cfg{};
  if (fps_num > 0 && fps_den > 0) {
    player_cfg.fps =
        yacut::core::RationalFps{static_cast<std::uint32_t>(fps_num),
                                 static_cast<std::uint32_t>(fps_den)};
  }
  player_cfg.fill_mode = cpp_fill_mode;
  player_cfg.preview_scale = std::clamp(preview_scale, 0.1F, 1.0F);
  player_cfg.allow_silent_audio_fallback = (allow_silent_audio_fallback == JNI_TRUE);

  const auto st = (is_retarget == JNI_TRUE)
                      ? state->editor->retarget_to_player(surface, audio_out, player_cfg)
                      : state->editor->attach_surface(surface, audio_out, player_cfg);
  if (!st.ok()) {
    surface->detach_window();
    throw_if_error(env, st);
    return;
  }

  state->surface = std::move(surface);
  state->audio_output = std::move(audio_out);
  state->last_fill_mode = cpp_fill_mode;
  state->last_enable_audio = (enable_audio == JNI_TRUE);
  state->last_player_config = player_cfg;
  state->is_scrubbing.store(false, std::memory_order_relaxed);
  state->last_error.store(static_cast<std::uint16_t>(yacut::core::ErrorCode::none),
                          std::memory_order_relaxed);

  if (loop == JNI_TRUE) {
    static_cast<void>(state->editor->player().set_loop(true));
    state->last_loop.store(true, std::memory_order_relaxed);
  }
  if (initial_volume != 1.0F) {
    static_cast<void>(state->editor->player().set_volume(initial_volume));
    state->last_volume.store(initial_volume, std::memory_order_relaxed);
  }
  if (initial_muted == JNI_TRUE) {
    static_cast<void>(state->editor->player().set_mute(true));
    state->last_muted.store(true, std::memory_order_relaxed);
  }
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorAttachExporter(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jboolean is_retarget, jstring j_output_path,
    jstring j_preset_name, jstring j_container_format, jint fps_num, jint fps_den, jint width,
    jint height, jlong bitrate_bps, jdouble in_ms, jdouble out_ms, jboolean video_enabled,
    jboolean audio_enabled, jboolean prefer_hardware, jboolean fast_start) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }
  const std::string output_path = jstring_to_utf8(env, j_output_path);
  const std::string preset_name = jstring_to_utf8(env, j_preset_name);
  const std::string container_fmt = jstring_to_utf8(env, j_container_format);

  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }

  const auto cpp_cfg = build_export_config(
      *state->editor, output_path, preset_name, container_fmt, fps_num, fps_den, width, height,
      bitrate_bps, in_ms, out_ms, video_enabled, audio_enabled, prefer_hardware, fast_start);

  const auto st = (is_retarget == JNI_TRUE) ? state->editor->retarget_to_exporter(cpp_cfg)
                                            : state->editor->attach_exporter(cpp_cfg);
  if (st.ok() && is_retarget == JNI_TRUE) {
    if (state->surface != nullptr) {
      state->surface->detach_window();
      state->surface.reset();
    }
    state->audio_output.reset();
  }
  throw_if_error(env, st);
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorAttachGrabber(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jboolean is_retarget,
    jstring j_preferred_image_encoder) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }
  yacut::editor::GrabberConfig cfg{};
  if (j_preferred_image_encoder != nullptr) {
    cfg.preferred_image_encoder = jstring_to_utf8(env, j_preferred_image_encoder);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }
  const auto st = (is_retarget == JNI_TRUE) ? state->editor->retarget_to_grabber(cfg)
                                            : state->editor->attach_grabber(cfg);
  if (st.ok() && is_retarget == JNI_TRUE) {
    if (state->surface != nullptr) {
      state->surface->detach_window();
      state->surface.reset();
    }
    state->audio_output.reset();
  }
  throw_if_error(env, st);
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorDetachTarget(JNIEnv* env,
                                                                               jclass /*clazz*/,
                                                                               jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }
  const auto st = state->editor->detach_target();
  if (st.ok()) {
    if (state->surface != nullptr) {
      state->surface->detach_window();
      state->surface.reset();
    }
    state->audio_output.reset();
    state->is_scrubbing.store(false, std::memory_order_relaxed);
  }
  throw_if_error(env, st);
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorReleaseResources(JNIEnv* env,
                                                                                   jclass /*clazz*/,
                                                                                   jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    return;
  }
  const auto st = state->editor->release_resources();
  if (state->surface != nullptr) {
    state->surface->detach_window();
    state->surface.reset();
  }
  state->audio_output.reset();
  state->is_scrubbing.store(false, std::memory_order_relaxed);
  if (state->metrics_sink != nullptr) {
    state->metrics_sink->clear();
  }
  throw_if_error(env, st);
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorSuspend(JNIEnv* env,
                                                                          jclass /*clazz*/,
                                                                          jlong handle,
                                                                          jint level) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }
  const auto cpp_level =
      (level == 1) ? yacut::editor::SuspendLevel::deep : yacut::editor::SuspendLevel::light;
  const auto st = state->editor->suspend(cpp_level);
  if (st.ok()) {
    if (state->surface != nullptr) {
      state->surface->detach_window();
      state->surface.reset();
    }
    state->is_scrubbing.store(false, std::memory_order_relaxed);
    if (cpp_level == yacut::editor::SuspendLevel::deep) {
      state->audio_output.reset();
      if (state->metrics_sink != nullptr) {
        state->metrics_sink->clear();
      }
    }
  }
  throw_if_error(env, st);
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorResumePlayer(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jobject j_surface, jint width, jint height,
    jboolean has_config, jint fps_num, jint fps_den, jboolean loop, jfloat initial_volume,
    jboolean initial_muted, jint fill_mode, jfloat preview_scale, jboolean enable_audio,
    jboolean allow_silent_audio_fallback, jboolean resume_playback) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }
  if (j_surface == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kInvalidArgument, "Android Surface is null");
    return;
  }
  ScopedNativeWindow window(ANativeWindow_fromSurface(env, j_surface));
  if (!window) {
    throw_yacut_exception(env, SdkErrorCode::kInvalidArgument,
                          "Failed to acquire ANativeWindow from Surface");
    return;
  }

  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }

  const bool explicit_cfg = (has_config == JNI_TRUE);
  const auto cpp_fill_mode = explicit_cfg ? to_cpp_fill_mode(fill_mode) : state->last_fill_mode;

  yacut::platform::android::AndroidSurfaceConfig surf_cfg{};
  surf_cfg.native_window = window.get();
  surf_cfg.width = static_cast<std::uint32_t>(std::max<jint>(1, width));
  surf_cfg.height = static_cast<std::uint32_t>(std::max<jint>(1, height));
  surf_cfg.fill_mode = cpp_fill_mode;
  surf_cfg.prefer_vulkan = state->prefer_gpu;
  surf_cfg.enable_hdr = false;

  auto surface = std::make_shared<yacut::platform::android::AndroidVideoSurface>(surf_cfg);
  surface->set_backgrounded(state->backgrounded);

  const bool want_audio = explicit_cfg ? (enable_audio == JNI_TRUE) : state->last_enable_audio;
  std::shared_ptr<yacut::platform::android::AAudioOutput> audio_out;
  if (want_audio) {
    audio_out = state->audio_output != nullptr
                    ? state->audio_output
                    : std::make_shared<yacut::platform::android::AAudioOutput>();
  }

  yacut::editor::PlayerConfig player_cfg = state->last_player_config;
  if (explicit_cfg) {
    player_cfg = yacut::editor::PlayerConfig{};
    if (fps_num > 0 && fps_den > 0) {
      player_cfg.fps =
          yacut::core::RationalFps{static_cast<std::uint32_t>(fps_num),
                                   static_cast<std::uint32_t>(fps_den)};
    }
    player_cfg.fill_mode = cpp_fill_mode;
    player_cfg.preview_scale = std::clamp(preview_scale, 0.1F, 1.0F);
    player_cfg.allow_silent_audio_fallback = (allow_silent_audio_fallback == JNI_TRUE);
  }

  const auto st =
      state->editor->resume_player(surface, audio_out, player_cfg, resume_playback == JNI_TRUE);
  if (!st.ok()) {
    surface->detach_window();
    throw_if_error(env, st);
    return;
  }

  state->surface = std::move(surface);
  state->audio_output = std::move(audio_out);
  state->last_fill_mode = cpp_fill_mode;
  state->last_enable_audio = want_audio;
  state->last_player_config = player_cfg;
  state->last_error.store(static_cast<std::uint16_t>(yacut::core::ErrorCode::none),
                          std::memory_order_relaxed);

  if (explicit_cfg) {
    static_cast<void>(state->editor->player().set_loop(loop == JNI_TRUE));
    static_cast<void>(state->editor->player().set_volume(initial_volume));
    static_cast<void>(state->editor->player().set_mute(initial_muted == JNI_TRUE));
    state->last_loop.store(loop == JNI_TRUE, std::memory_order_relaxed);
    state->last_volume.store(initial_volume, std::memory_order_relaxed);
    state->last_muted.store(initial_muted == JNI_TRUE, std::memory_order_relaxed);
  }
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorReplaceSurface(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jobject j_surface, jint width, jint height) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }

  if (j_surface == nullptr) {
    // Critical Android SurfaceHolder.Callback.surfaceDestroyed contract:
    // synchronously pause/drain and detach ANativeWindow* BEFORE returning!
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->editor == nullptr) {
      if (state->surface != nullptr) {
        state->surface->detach_window();
        state->surface.reset();
      }
      return;
    }
    const auto st = state->editor->replace_surface(nullptr);
    if (state->surface != nullptr) {
      state->surface->detach_window();
      state->surface.reset();
    }
    throw_if_error(env, st);
    return;
  }

  ScopedNativeWindow window(ANativeWindow_fromSurface(env, j_surface));
  if (!window) {
    throw_yacut_exception(env, SdkErrorCode::kInvalidArgument,
                          "Failed to acquire ANativeWindow from Surface");
    return;
  }

  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }

  yacut::platform::android::AndroidSurfaceConfig surf_cfg{};
  surf_cfg.native_window = window.get();
  surf_cfg.width = static_cast<std::uint32_t>(std::max<jint>(1, width));
  surf_cfg.height = static_cast<std::uint32_t>(std::max<jint>(1, height));
  surf_cfg.fill_mode = state->last_fill_mode;
  surf_cfg.prefer_vulkan = state->prefer_gpu;
  surf_cfg.enable_hdr = false;

  auto surface = std::make_shared<yacut::platform::android::AndroidVideoSurface>(surf_cfg);
  surface->set_backgrounded(state->backgrounded);

  const auto st = state->editor->replace_surface(surface);
  if (!st.ok()) {
    surface->detach_window();
    throw_if_error(env, st);
    return;
  }
  if (state->surface != nullptr) {
    state->surface->detach_window();
  }
  state->surface = std::move(surface);
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorResizeSurface(
    JNIEnv* /*env*/, jclass /*clazz*/, jlong handle, jint width, jint height) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return;
  }
  std::shared_ptr<yacut::platform::android::AndroidVideoSurface> surf;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    surf = state->surface;
  }
  if (surf != nullptr) {
    surf->set_drawable_size(static_cast<std::uint32_t>(std::max<jint>(1, width)),
                            static_cast<std::uint32_t>(std::max<jint>(1, height)));
  }
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorSetSurfaceFillMode(
    JNIEnv* /*env*/, jclass /*clazz*/, jlong handle, jint fill_mode) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return;
  }
  const auto cpp_mode = to_cpp_fill_mode(fill_mode);
  std::shared_ptr<yacut::platform::android::AndroidVideoSurface> surf;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->last_fill_mode = cpp_mode;
    surf = state->surface;
  }
  if (surf != nullptr) {
    surf->set_fill_mode(cpp_mode);
  }
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorSetBackgrounded(
    JNIEnv* /*env*/, jclass /*clazz*/, jlong handle, jboolean backgrounded) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return;
  }
  const bool bg = (backgrounded == JNI_TRUE);
  std::shared_ptr<yacut::platform::android::AndroidVideoSurface> surf;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->backgrounded = bg;
    surf = state->surface;
  }
  if (surf != nullptr) {
    surf->set_backgrounded(bg);
  }
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorTrimMemory(JNIEnv* /*env*/,
                                                                             jclass /*clazz*/,
                                                                             jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor != nullptr) {
    state->editor->trim_memory();
  }
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorSetRuntimeEventCallback(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jobject j_callback) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    return;
  }
  if (j_callback == nullptr) {
    state->editor->set_runtime_event_callback({});
    return;
  }

  jobject global_ref = env->NewGlobalRef(j_callback);
  if (global_ref == nullptr) {
    return;
  }
  auto cb_holder = std::make_shared<GlobalRefHolder>(global_ref);
  std::weak_ptr<EditorState> weak_state = state;

  state->editor->set_runtime_event_callback(
      [cb_holder, weak_state](const yacut::editor::RuntimeEvent& event) {
        auto locked_state = weak_state.lock();
        if (locked_state == nullptr || locked_state->closed.load(std::memory_order_acquire)) {
          return;
        }
        if (!event.status.ok()) {
          locked_state->last_error.store(static_cast<std::uint16_t>(event.status.error()),
                                         std::memory_order_relaxed);
        }
        ScopedJniEnv jni;
        if (!jni) {
          return;
        }
        JNIEnv* cb_env = jni.get();
        const auto& c = jni_cache();
        const auto sdk_err = event.status.ok() ? SdkErrorCode::kOk
                                               : to_sdk_error_code(event.status.error());
        const std::string_view msg =
            event.status.ok() ? std::string_view{} : yacut::core::error_message(event.status.error());
        ScopedLocalRef<jstring> j_msg = utf8_to_jstring(cb_env, msg);
        cb_env->CallVoidMethod(cb_holder->get(), c.mid_runtime_event_on,
                               to_runtime_event_kind(event.kind), static_cast<jint>(sdk_err),
                               j_msg.get());
        if (cb_env->ExceptionCheck()) {
          cb_env->ExceptionClear();
        }
      });
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorSetPerfMetricsEnabled(
    JNIEnv* /*env*/, jclass /*clazz*/, jlong handle, jboolean enabled) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    return;
  }
  if (enabled == JNI_TRUE) {
    if (state->metrics_sink == nullptr) {
      state->metrics_sink = std::make_shared<HudMetricsSink>();
      state->metrics = std::make_shared<yacut::core::Metrics>(state->metrics_sink);
    }
    state->editor->set_metrics(state->metrics);
  } else {
    state->editor->set_metrics(nullptr);
    if (state->metrics_sink != nullptr) {
      state->metrics_sink->clear();
    }
    state->metrics.reset();
    state->metrics_sink.reset();
  }
}

JNIEXPORT jobjectArray JNICALL Java_com_yacut_sdk_YACutNative_nativeEditorPollPerfMetrics(
    JNIEnv* env, jclass /*clazz*/, jlong handle) {
  const auto& c = jni_cache();
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return env->NewObjectArray(0, c.cls_perf_metric, nullptr);
  }
  std::shared_ptr<HudMetricsSink> sink;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    sink = state->metrics_sink;
  }
  if (sink == nullptr) {
    return env->NewObjectArray(0, c.cls_perf_metric, nullptr);
  }
  const auto items = sink->latest();
  ScopedLocalRef<jobjectArray> arr(
      env, env->NewObjectArray(static_cast<jsize>(items.size()), c.cls_perf_metric, nullptr));
  if (!arr) {
    return nullptr;
  }
  for (std::size_t i = 0; i < items.size(); ++i) {
    const auto& m = items[i];
    ScopedLocalRef<jstring> j_name = utf8_to_jstring(env, m.name);
    ScopedLocalRef<jobject> obj(
        env, env->NewObject(c.cls_perf_metric, c.mid_perf_metric_init, j_name.get(),
                            static_cast<jdouble>(m.p50_ms), static_cast<jdouble>(m.p95_ms),
                            static_cast<jint>(m.count), static_cast<jboolean>(m.has_present),
                            static_cast<jdouble>(m.present_p50_ms),
                            static_cast<jdouble>(m.present_p95_ms)));
    env->SetObjectArrayElement(arr.get(), static_cast<jsize>(i), obj.get());
  }
  return arr.release();
}

}  // extern "C"
