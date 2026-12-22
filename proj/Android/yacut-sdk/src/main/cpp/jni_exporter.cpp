// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "jni_common.hpp"

using namespace yacut::android_jni;

namespace {

yacut::editor::YACutExporter::ProgressCallback make_export_progress_cb(
    JNIEnv* env, jobject j_callback, const std::shared_ptr<EditorState>& state) {
  if (j_callback == nullptr) {
    return {};
  }
  jobject global_ref = env->NewGlobalRef(j_callback);
  if (global_ref == nullptr) {
    return {};
  }
  auto cb_holder = std::make_shared<GlobalRefHolder>(global_ref);
  std::weak_ptr<EditorState> weak_state = state;
  return [cb_holder, weak_state](const yacut::editor::ExportSnapshot& snap) {
    auto locked = weak_state.lock();
    if (locked == nullptr || locked->closed.load(std::memory_order_acquire)) {
      return;
    }
    ScopedJniEnv jni;
    if (!jni) {
      return;
    }
    JNIEnv* cb_env = jni.get();
    const auto& c = jni_cache();
    ScopedLocalRef<jobject> j_snap(cb_env, make_export_snapshot(cb_env, snap));
    cb_env->CallVoidMethod(cb_holder->get(), c.mid_export_progress_on, j_snap.get());
    if (cb_env->ExceptionCheck()) {
      cb_env->ExceptionClear();
    }
  };
}

}  // namespace

extern "C" {

JNIEXPORT jobject JNICALL Java_com_yacut_sdk_YACutNative_nativeCheckpointFromJson(
    JNIEnv* env, jclass /*clazz*/, jstring j_json) {
  const std::string json = jstring_to_utf8(env, j_json);
  if (json.empty()) {
    throw_yacut_exception(env, SdkErrorCode::kInvalidArgument, "Export checkpoint JSON is empty");
    return nullptr;
  }
  auto parsed = yacut::editor::ExportCheckpoint::from_json(json);
  if (!parsed) {
    throw_if_error(env, parsed.error());
    return nullptr;
  }
  return make_export_checkpoint(env, parsed.value());
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeDiscardCheckpoint(
    JNIEnv* env, jclass /*clazz*/, jstring j_checkpoint_json) {
  const std::string json = jstring_to_utf8(env, j_checkpoint_json);
  if (json.empty()) {
    return;
  }
  auto parsed = yacut::editor::ExportCheckpoint::from_json(json);
  if (parsed) {
    yacut::editor::YACutExporter::discard_checkpoint(parsed.value());
  }
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeExporterSetProgressCallback(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jobject j_callback) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    return;
  }
  state->editor->exporter().set_progress_callback(make_export_progress_cb(env, j_callback, state));
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeExporterStart(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jobject j_callback) {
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
  auto cb = make_export_progress_cb(env, j_callback, state);
  throw_if_error(env, state->editor->exporter().start(std::move(cb)));
}

JNIEXPORT jobject JNICALL Java_com_yacut_sdk_YACutNative_nativeExporterPauseAndCheckpoint(
    JNIEnv* env, jclass /*clazz*/, jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return nullptr;
  }
  // Hold a shared_ptr to YACutEditor outside EditorState::mutex so pause_and_checkpoint()
  // can drain frames without blocking concurrent queries or racing against close().
  std::shared_ptr<yacut::editor::YACutEditor> ed;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    ed = state->editor;
  }
  if (ed == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return nullptr;
  }
  auto cp = ed->exporter().pause_and_checkpoint();
  if (!cp) {
    throw_if_error(env, cp.error());
    return nullptr;
  }
  return make_export_checkpoint(env, cp.value());
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeExporterStartFromCheckpoint(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jstring j_checkpoint_json, jobject j_callback) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }
  const std::string json = jstring_to_utf8(env, j_checkpoint_json);
  auto parsed = yacut::editor::ExportCheckpoint::from_json(json);
  if (!parsed) {
    throw_if_error(env, parsed.error());
    return;
  }

  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }
  auto cb = make_export_progress_cb(env, j_callback, state);
  throw_if_error(env, state->editor->exporter().start_from_checkpoint(parsed.value(),
                                                                      std::move(cb)));
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeExporterCancel(JNIEnv* env,
                                                                           jclass /*clazz*/,
                                                                           jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }
  std::shared_ptr<yacut::editor::YACutEditor> ed;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    ed = state->editor;
  }
  if (ed == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }
  throw_if_error(env, ed->exporter().cancel());
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeExporterWaitForCompletion(
    JNIEnv* env, jclass /*clazz*/, jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }
  std::shared_ptr<yacut::editor::YACutEditor> ed;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    ed = state->editor;
  }
  if (ed == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }
  throw_if_error(env, ed->exporter().wait());
}

JNIEXPORT jobject JNICALL Java_com_yacut_sdk_YACutNative_nativeExporterSnapshot(JNIEnv* env,
                                                                                jclass /*clazz*/,
                                                                                jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return make_export_snapshot(env, yacut::editor::ExportSnapshot{});
  }
  std::shared_ptr<yacut::editor::YACutEditor> ed;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    ed = state->editor;
  }
  if (ed == nullptr) {
    return make_export_snapshot(env, yacut::editor::ExportSnapshot{});
  }
  return make_export_snapshot(env, ed->exporter().snapshot());
}

JNIEXPORT jboolean JNICALL Java_com_yacut_sdk_YACutNative_nativeExporterIsActive(JNIEnv* /*env*/,
                                                                                 jclass /*clazz*/,
                                                                                 jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return JNI_FALSE;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return (state->editor != nullptr && state->editor->exporter().active()) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_yacut_sdk_YACutNative_nativeExporterIsRunning(JNIEnv* /*env*/,
                                                                                  jclass /*clazz*/,
                                                                                  jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return JNI_FALSE;
  }
  std::shared_ptr<yacut::editor::YACutEditor> ed;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    ed = state->editor;
  }
  return (ed != nullptr && ed->exporter().running()) ? JNI_TRUE : JNI_FALSE;
}

}  // extern "C"
