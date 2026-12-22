// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "jni_common.hpp"

using namespace yacut::android_jni;

extern "C" {

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativePlayerPrepare(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jdouble ms, jboolean wait_ready) {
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
  yacut::editor::PrepareOptions opts{};
  if (ms >= 0.0) {
    opts.position = ms_to_ns(ms);
  }
  opts.wait_ready = (wait_ready == JNI_TRUE);
  throw_if_error(env, state->editor->player().prepare(opts));
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativePlayerPlay(JNIEnv* env,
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
  const auto st = state->editor->player().play();
  if (st.ok()) {
    state->is_scrubbing.store(false, std::memory_order_relaxed);
    state->last_error.store(static_cast<std::uint16_t>(yacut::core::ErrorCode::none),
                            std::memory_order_relaxed);
  }
  throw_if_error(env, st);
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativePlayerPause(JNIEnv* env,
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
  throw_if_error(env, state->editor->player().pause());
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativePlayerStop(JNIEnv* env,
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
  state->is_scrubbing.store(false, std::memory_order_relaxed);
  throw_if_error(env, state->editor->player().stop());
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativePlayerSeek(JNIEnv* env,
                                                                       jclass /*clazz*/,
                                                                       jlong handle, jdouble ms) {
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
  throw_if_error(env, state->editor->player().seek(ms_to_ns(std::max(0.0, ms))));
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativePlayerBeginScrub(JNIEnv* env,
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
  const auto st = state->editor->player().begin_scrub();
  if (st.ok()) {
    state->is_scrubbing.store(true, std::memory_order_relaxed);
  }
  throw_if_error(env, st);
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativePlayerScrub(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jdouble ms, jint accuracy) {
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
  yacut::editor::ScrubOptions opts{};
  switch (accuracy) {
    case 1:
      opts.accuracy = yacut::editor::ScrubAccuracy::keyframe;
      break;
    case 2:
      opts.accuracy = yacut::editor::ScrubAccuracy::exact;
      break;
    case 0:
    default:
      opts.accuracy = yacut::editor::ScrubAccuracy::auto_velocity;
      break;
  }
  throw_if_error(env, state->editor->player().scrub_to(ms_to_ns(std::max(0.0, ms)), opts));
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativePlayerEndScrub(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jdouble ms, jboolean has_final_position) {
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
  std::optional<std::chrono::nanoseconds> final_pos;
  if (has_final_position == JNI_TRUE) {
    final_pos = ms_to_ns(std::max(0.0, ms));
  }
  const auto st = state->editor->player().end_scrub(final_pos);
  state->is_scrubbing.store(false, std::memory_order_relaxed);
  throw_if_error(env, st);
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativePlayerSetLooping(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jboolean loop) {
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
  const auto st = state->editor->player().set_loop(loop == JNI_TRUE);
  if (st.ok()) {
    state->last_loop.store(loop == JNI_TRUE, std::memory_order_relaxed);
  }
  throw_if_error(env, st);
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativePlayerSetVolume(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jfloat volume) {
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
  const auto st = state->editor->player().set_volume(volume);
  if (st.ok()) {
    state->last_volume.store(volume, std::memory_order_relaxed);
  }
  throw_if_error(env, st);
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativePlayerSetMuted(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jboolean muted) {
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
  const auto st = state->editor->player().set_mute(muted == JNI_TRUE);
  if (st.ok()) {
    state->last_muted.store(muted == JNI_TRUE, std::memory_order_relaxed);
  }
  throw_if_error(env, st);
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativePlayerSetProgressCallback(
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
    state->editor->player().set_progress_callback({});
    return;
  }

  jobject global_ref = env->NewGlobalRef(j_callback);
  if (global_ref == nullptr) {
    return;
  }
  auto cb_holder = std::make_shared<GlobalRefHolder>(global_ref);
  std::weak_ptr<EditorState> weak_state = state;

  state->editor->player().set_progress_callback(
      [cb_holder, weak_state](const yacut::core::TransportSnapshot& snap) {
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
        // Lock-free atomic reads inside callback to avoid ABBA deadlock with EditorState::mutex.
        ScopedLocalRef<jobject> j_snap(
            cb_env,
            make_playback_snapshot(
                cb_env, snap, locked->last_loop.load(std::memory_order_relaxed),
                locked->last_volume.load(std::memory_order_relaxed),
                locked->last_muted.load(std::memory_order_relaxed), 0ULL,
                locked->is_scrubbing.load(std::memory_order_relaxed),
                static_cast<yacut::core::ErrorCode>(
                    locked->last_error.load(std::memory_order_relaxed))));
        cb_env->CallVoidMethod(cb_holder->get(), c.mid_player_progress_on, j_snap.get());
        if (cb_env->ExceptionCheck()) {
          cb_env->ExceptionClear();
        }
      });
}

JNIEXPORT jobject JNICALL Java_com_yacut_sdk_YACutNative_nativePlayerSnapshot(JNIEnv* env,
                                                                              jclass /*clazz*/,
                                                                              jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return make_playback_snapshot(env, yacut::core::TransportSnapshot{}, false, 1.0F, false, 0ULL,
                                  false, yacut::core::ErrorCode::none);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    return make_playback_snapshot(env, yacut::core::TransportSnapshot{}, false, 1.0F, false, 0ULL,
                                  false, yacut::core::ErrorCode::none);
  }
  const auto snap = state->editor->player().snapshot();
  const bool looping = state->editor->player().loop_enabled();
  const std::uint64_t presented = state->surface != nullptr ? state->surface->presented() : 0ULL;
  return make_playback_snapshot(
      env, snap, looping, state->last_volume.load(std::memory_order_relaxed),
      state->last_muted.load(std::memory_order_relaxed), presented,
      state->is_scrubbing.load(std::memory_order_relaxed),
      static_cast<yacut::core::ErrorCode>(state->last_error.load(std::memory_order_relaxed)));
}

JNIEXPORT jboolean JNICALL Java_com_yacut_sdk_YACutNative_nativePlayerIsLooping(JNIEnv* /*env*/,
                                                                                jclass /*clazz*/,
                                                                                jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return JNI_FALSE;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return (state->editor != nullptr && state->editor->player().loop_enabled()) ? JNI_TRUE
                                                                              : JNI_FALSE;
}

JNIEXPORT jdouble JNICALL Java_com_yacut_sdk_YACutNative_nativePlayerDurationMs(JNIEnv* /*env*/,
                                                                                jclass /*clazz*/,
                                                                                jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return 0.0;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return state->editor != nullptr ? ns_to_ms(state->editor->player().duration()) : 0.0;
}

JNIEXPORT jboolean JNICALL Java_com_yacut_sdk_YACutNative_nativePlayerIsActive(JNIEnv* /*env*/,
                                                                               jclass /*clazz*/,
                                                                               jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return JNI_FALSE;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return (state->editor != nullptr && state->editor->player().active()) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_yacut_sdk_YACutNative_nativePlayerIsSilentAudioFallback(
    JNIEnv* /*env*/, jclass /*clazz*/, jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return JNI_FALSE;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return (state->editor != nullptr && state->editor->player().silent_audio_fallback()) ? JNI_TRUE
                                                                                       : JNI_FALSE;
}

}  // extern "C"
