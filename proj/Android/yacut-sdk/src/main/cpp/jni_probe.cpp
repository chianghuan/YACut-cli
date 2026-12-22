// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "jni_common.hpp"

#include "yacut/core/version.hpp"
#include "yacut/editor/media_probe.hpp"
#include "yacut/editor/presets.hpp"

using namespace yacut::android_jni;

extern "C" {

JNIEXPORT jstring JNICALL Java_com_yacut_sdk_YACutNative_nativeSdkVersion(JNIEnv* env,
                                                                          jclass /*clazz*/) {
  return utf8_to_jstring(env, yacut::core::version()).release();
}

JNIEXPORT jobject JNICALL Java_com_yacut_sdk_YACutNative_nativeProbeMedia(JNIEnv* env,
                                                                          jclass /*clazz*/,
                                                                          jstring j_path) {
  const std::string path = jstring_to_utf8(env, j_path);
  if (path.empty()) {
    throw_yacut_exception(env, SdkErrorCode::kInvalidArgument, "Media file path is empty");
    return nullptr;
  }

  auto probed = yacut::editor::probe_media(path);
  if (!probed) {
    throw_if_error(env, probed.error());
    return nullptr;
  }

  const auto& info = probed.value();
  const auto& c = jni_cache();

  jobject kind_obj = c.media_kind_unknown;
  switch (info.kind) {
    case yacut::editor::MediaKind::video:
      kind_obj = c.media_kind_video;
      break;
    case yacut::editor::MediaKind::audio:
      kind_obj = c.media_kind_audio;
      break;
    case yacut::editor::MediaKind::image:
      kind_obj = c.media_kind_image;
      break;
    default:
      kind_obj = c.media_kind_unknown;
      break;
  }

  jint fps_num = 0;
  jint fps_den = 1;
  std::string video_codec;
  jboolean is_hdr = JNI_FALSE;
  jint rotation_cw = 0;
  if (info.video.has_value()) {
    const auto& v = *info.video;
    fps_num = static_cast<jint>(v.fps.num);
    fps_den = static_cast<jint>(v.fps.den > 0 ? v.fps.den : 1U);
    video_codec = v.codec_name;
    is_hdr = (v.color.transfer == yacut::hal::TransferFunction::pq ||
              v.color.transfer == yacut::hal::TransferFunction::hlg)
                 ? JNI_TRUE
                 : JNI_FALSE;
    rotation_cw = static_cast<jint>(v.rotation_cw);
  }

  std::string audio_codec;
  jint audio_sr = 0;
  jint audio_ch = 0;
  if (info.audio.has_value()) {
    audio_codec = info.audio->codec_name;
    audio_sr = static_cast<jint>(info.audio->sample_rate);
    audio_ch = static_cast<jint>(info.audio->channel_count);
  }

  ScopedLocalRef<jstring> j_container = utf8_to_jstring(env, info.container_format);
  ScopedLocalRef<jstring> j_vcodec = utf8_to_jstring(env, video_codec);
  ScopedLocalRef<jstring> j_acodec = utf8_to_jstring(env, audio_codec);

  return env->NewObject(
      c.cls_media_info, c.mid_media_info_init, kind_obj, j_container.get(),
      static_cast<jlong>(info.file_size_bytes), static_cast<jlong>(info.bitrate_bps),
      static_cast<jdouble>(ns_to_ms(info.duration)), static_cast<jint>(info.width),
      static_cast<jint>(info.height), fps_num, fps_den, static_cast<jboolean>(info.has_video()),
      static_cast<jboolean>(info.has_audio()), static_cast<jboolean>(info.has_subtitles()),
      j_vcodec.get(), j_acodec.get(), audio_sr, audio_ch, is_hdr, rotation_cw);
}

JNIEXPORT jobjectArray JNICALL
Java_com_yacut_sdk_YACutNative_nativeListExportPresets(JNIEnv* env, jclass /*clazz*/) {
  const auto& c = jni_cache();
  const auto presets = yacut::editor::list_export_presets();
  ScopedLocalRef<jobjectArray> arr(
      env, env->NewObjectArray(static_cast<jsize>(presets.size()), c.cls_export_preset_info,
                               nullptr));
  if (!arr) {
    return nullptr;
  }

  for (std::size_t i = 0; i < presets.size(); ++i) {
    const auto& info = presets[i];
    const auto cfg = yacut::editor::make_export_config(info.id);

    ScopedLocalRef<jstring> j_id = utf8_to_jstring(env, info.name);
    ScopedLocalRef<jstring> j_label = utf8_to_jstring(env, info.description);
    ScopedLocalRef<jstring> j_group = utf8_to_jstring(env, info.group);
    ScopedLocalRef<jstring> j_desc = utf8_to_jstring(env, info.description);
    ScopedLocalRef<jstring> j_container = utf8_to_jstring(env, cfg.container.format);
    ScopedLocalRef<jobject> j_lufs;
    if (info.target_lufs.has_value()) {
      j_lufs = ScopedLocalRef<jobject>(
          env, env->CallStaticObjectMethod(c.cls_float, c.mid_float_value_of,
                                           static_cast<jfloat>(*info.target_lufs)));
    }

    ScopedLocalRef<jobject> item(
        env, env->NewObject(
                 c.cls_export_preset_info, c.mid_export_preset_info_init, j_id.get(), j_label.get(),
                 j_group.get(), j_desc.get(), j_container.get(), static_cast<jint>(cfg.video.width),
                 static_cast<jint>(cfg.video.height),
                 static_cast<jlong>(cfg.video.rate_control.target_bitrate_bps),
                 static_cast<jlong>(cfg.audio.bitrate_bps), j_lufs.get()));
    env->SetObjectArrayElement(arr.get(), static_cast<jsize>(i), item.get());
  }

  return arr.release();
}

}  // extern "C"
