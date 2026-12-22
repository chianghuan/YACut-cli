// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "jni_common.hpp"

using namespace yacut::android_jni;

namespace {

yacut::hal::ImageEncodeFormat to_cpp_image_format(jint fmt) noexcept {
  switch (fmt) {
    case 1:
      return yacut::hal::ImageEncodeFormat::jpeg;
    case 2:
      return yacut::hal::ImageEncodeFormat::bmp;
    case 3:
      return yacut::hal::ImageEncodeFormat::webp;
    case 0:
    default:
      return yacut::hal::ImageEncodeFormat::png;
  }
}

}  // namespace

extern "C" {

JNIEXPORT jboolean JNICALL Java_com_yacut_sdk_YACutNative_nativeGrabberIsActive(JNIEnv* /*env*/,
                                                                                jclass /*clazz*/,
                                                                                jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return JNI_FALSE;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return (state->editor != nullptr && state->editor->grabber().active()) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_yacut_sdk_YACutNative_nativeGrabberIsBatchRunning(
    JNIEnv* /*env*/, jclass /*clazz*/, jlong handle) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    return JNI_FALSE;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return (state->editor != nullptr && state->editor->grabber().batch_running()) ? JNI_TRUE
                                                                                : JNI_FALSE;
}

JNIEXPORT jobject JNICALL Java_com_yacut_sdk_YACutNative_nativeGrabberGrabBgra(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jdouble pts_ms, jint width, jint height,
    jint fill_mode, jboolean align_even, jboolean keyframe_only) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return nullptr;
  }

  yacut::editor::GrabOptions opts{};
  opts.width = static_cast<std::uint32_t>(std::max<jint>(0, width));
  opts.height = static_cast<std::uint32_t>(std::max<jint>(0, height));
  opts.fill_mode = to_cpp_fill_mode(fill_mode);
  opts.align_even = (align_even == JNI_TRUE);
  opts.keyframe_only = (keyframe_only == JNI_TRUE);

  auto grabbed = state->editor->grabber().grab(ms_to_ns(std::max(0.0, pts_ms)), opts);
  if (!grabbed) {
    throw_if_error(env, grabbed.error());
    return nullptr;
  }

  const auto& frame = grabbed.value();
  const jsize byte_len = static_cast<jsize>(frame.pixels.size());
  ScopedLocalRef<jbyteArray> j_bytes(env, env->NewByteArray(byte_len));
  if (!j_bytes) {
    return nullptr;
  }
  if (byte_len > 0) {
    env->SetByteArrayRegion(j_bytes.get(), 0, byte_len,
                            reinterpret_cast<const jbyte*>(frame.pixels.data()));
  }

  const auto& c = jni_cache();
  return env->NewObject(c.cls_raw_bgra_frame, c.mid_raw_bgra_frame_init,
                        static_cast<jint>(frame.width), static_cast<jint>(frame.height),
                        static_cast<jint>(frame.stride),
                        static_cast<jdouble>(ns_to_ms(frame.expect_pts)),
                        static_cast<jdouble>(ns_to_ms(frame.actual_pts)), j_bytes.get());
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeGrabberSaveFrame(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jdouble pts_ms, jstring j_output_path,
    jint format, jint quality, jint width, jint height, jint fill_mode, jboolean align_even,
    jboolean keyframe_only) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }
  const std::string output_path = jstring_to_utf8(env, j_output_path);
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }

  yacut::editor::GrabSaveOptions opts{};
  opts.grab.width = static_cast<std::uint32_t>(std::max<jint>(0, width));
  opts.grab.height = static_cast<std::uint32_t>(std::max<jint>(0, height));
  opts.grab.fill_mode = to_cpp_fill_mode(fill_mode);
  opts.grab.align_even = (align_even == JNI_TRUE);
  opts.grab.keyframe_only = (keyframe_only == JNI_TRUE);
  opts.format = to_cpp_image_format(format);
  opts.jpeg_quality = std::clamp<int>(quality, 1, 100);
  opts.webp_quality = std::clamp<int>(quality, 1, 100);

  throw_if_error(env,
                 state->editor->grabber().save(ms_to_ns(std::max(0.0, pts_ms)), output_path, opts));
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeGrabberSaveContactSheet(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jstring j_output_path, jint columns, jint rows,
    jint cell_width, jboolean draw_timecode) {
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }
  const std::string output_path = jstring_to_utf8(env, j_output_path);
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_exception(env, SdkErrorCode::kNotReady, "Editor is closed");
    return;
  }

  yacut::editor::ContactSheetOptions opts{};
  opts.columns = static_cast<std::uint32_t>(std::max<jint>(1, columns));
  opts.rows = static_cast<std::uint32_t>(std::max<jint>(1, rows));
  opts.cell_width = static_cast<std::uint32_t>(std::max<jint>(64, cell_width));
  opts.draw_timecode = (draw_timecode == JNI_TRUE);

  throw_if_error(env, state->editor->grabber().save_contact_sheet(output_path, opts));
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeGrabberCancelBatch(JNIEnv* env,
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
  throw_if_error(env, ed->grabber().cancel_batch());
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeGrabberWaitBatch(JNIEnv* env,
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
  throw_if_error(env, ed->grabber().wait_batch());
}

}  // extern "C"
