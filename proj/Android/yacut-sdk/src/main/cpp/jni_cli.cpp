// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "jni_common.hpp"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yacut/cli/cli.hpp"

namespace yacut::android_jni {

namespace {

std::mutex g_cli_session_mutex;
std::unordered_map<jlong, std::shared_ptr<yacut::cli::CliSession>> g_cli_sessions;
std::atomic<jlong> g_next_cli_session_handle{1};

std::mutex g_cli_cancel_mutex;
std::unordered_map<jlong, std::shared_ptr<yacut::cli::CliCancelSource>> g_cli_cancels;
std::atomic<jlong> g_next_cli_cancel_handle{1};

std::shared_ptr<yacut::cli::CliSession> lookup_cli_session(jlong handle) {
  std::lock_guard<std::mutex> lock(g_cli_session_mutex);
  const auto it = g_cli_sessions.find(handle);
  return it != g_cli_sessions.end() ? it->second : nullptr;
}

std::shared_ptr<yacut::cli::CliSession> unregister_cli_session(jlong handle) {
  std::lock_guard<std::mutex> lock(g_cli_session_mutex);
  const auto it = g_cli_sessions.find(handle);
  if (it == g_cli_sessions.end()) {
    return nullptr;
  }
  auto session = std::move(it->second);
  g_cli_sessions.erase(it);
  return session;
}

std::shared_ptr<yacut::cli::CliCancelSource> lookup_cli_cancel(jlong handle) {
  if (handle == 0) {
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(g_cli_cancel_mutex);
  const auto it = g_cli_cancels.find(handle);
  return it != g_cli_cancels.end() ? it->second : nullptr;
}

std::shared_ptr<yacut::cli::CliCancelSource> unregister_cli_cancel(jlong handle) {
  if (handle == 0) {
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(g_cli_cancel_mutex);
  const auto it = g_cli_cancels.find(handle);
  if (it == g_cli_cancels.end()) {
    return nullptr;
  }
  auto src = std::move(it->second);
  g_cli_cancels.erase(it);
  return src;
}

jobject make_cli_result_obj(JNIEnv* env, const yacut::cli::CliResult& res) {
  const auto& c = jni_cache();
  ScopedLocalRef<jobject> j_exit_code(
      env, env->CallStaticObjectMethod(c.cls_cli_exit_code, c.mid_cli_exit_code_from_code,
                                       static_cast<jint>(res.exit_code)));
  ScopedLocalRef<jstring> j_stdout = utf8_to_jstring(env, res.stdout_text);
  ScopedLocalRef<jstring> j_stderr = utf8_to_jstring(env, res.stderr_text);
  return env->NewObject(c.cls_cli_result, c.mid_cli_result_init, j_exit_code.get(), j_stdout.get(),
                        j_stderr.get());
}

void attach_stream_callbacks(JNIEnv* env, jobject j_bridge, yacut::cli::CliRunOptions& opts) {
  if (j_bridge == nullptr) {
    return;
  }
  auto holder = std::make_shared<GlobalRefHolder>(env->NewGlobalRef(j_bridge));
  opts.on_stdout = [holder](std::string_view chunk) {
    ScopedJniEnv scoped;
    if (!scoped || holder->get() == nullptr) {
      return;
    }
    JNIEnv* cb_env = scoped.get();
    const auto& c = jni_cache();
    ScopedLocalRef<jstring> j_chunk = utf8_to_jstring(cb_env, chunk);
    cb_env->CallVoidMethod(holder->get(), c.mid_cli_stream_stdout, j_chunk.get());
    if (cb_env->ExceptionCheck()) {
      cb_env->ExceptionClear();
    }
  };
  opts.on_stderr = [holder](std::string_view chunk) {
    ScopedJniEnv scoped;
    if (!scoped || holder->get() == nullptr) {
      return;
    }
    JNIEnv* cb_env = scoped.get();
    const auto& c = jni_cache();
    ScopedLocalRef<jstring> j_chunk = utf8_to_jstring(cb_env, chunk);
    cb_env->CallVoidMethod(holder->get(), c.mid_cli_stream_stderr, j_chunk.get());
    if (cb_env->ExceptionCheck()) {
      cb_env->ExceptionClear();
    }
  };
}

}  // namespace

void clear_cli_registries() noexcept {
  std::vector<std::shared_ptr<yacut::cli::CliSession>> sessions;
  {
    std::lock_guard<std::mutex> lock(g_cli_session_mutex);
    sessions.reserve(g_cli_sessions.size());
    for (auto& kv : g_cli_sessions) {
      sessions.push_back(std::move(kv.second));
    }
    g_cli_sessions.clear();
  }
  for (const auto& s : sessions) {
    if (s) {
      s->close();
    }
  }
  std::vector<std::shared_ptr<yacut::cli::CliCancelSource>> cancels;
  {
    std::lock_guard<std::mutex> lock(g_cli_cancel_mutex);
    cancels.reserve(g_cli_cancels.size());
    for (auto& kv : g_cli_cancels) {
      cancels.push_back(std::move(kv.second));
    }
    g_cli_cancels.clear();
  }
  for (const auto& c : cancels) {
    if (c) {
      c->cancel();
    }
  }
}

}  // namespace yacut::android_jni

using namespace yacut::android_jni;

extern "C" {

JNIEXPORT jstring JNICALL
Java_com_yacut_sdk_YACutNative_nativeCliCommandReferenceMarkdown(JNIEnv* env, jclass /*clazz*/) {
  return utf8_to_jstring(env, yacut::cli::command_reference_markdown()).release();
}

JNIEXPORT jlong JNICALL Java_com_yacut_sdk_YACutNative_nativeCliCreateCancelSource(
    JNIEnv* /*env*/, jclass /*clazz*/) {
  const jlong handle = g_next_cli_cancel_handle.fetch_add(1, std::memory_order_relaxed);
  auto src = std::make_shared<yacut::cli::CliCancelSource>();
  std::lock_guard<std::mutex> lock(g_cli_cancel_mutex);
  g_cli_cancels.emplace(handle, std::move(src));
  return handle;
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeCliCancelSource(JNIEnv* /*env*/,
                                                                            jclass /*clazz*/,
                                                                            jlong handle) {
  auto src = lookup_cli_cancel(handle);
  if (src) {
    src->cancel();
  }
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeCliReleaseCancelSource(
    JNIEnv* /*env*/, jclass /*clazz*/, jlong handle) {
  static_cast<void>(unregister_cli_cancel(handle));
}

JNIEXPORT jlong JNICALL Java_com_yacut_sdk_YACutNative_nativeCliSessionCreate(
    JNIEnv* env, jclass /*clazz*/, jstring j_working_dir, jstring j_sandbox_root,
    jboolean default_json) {
  yacut::cli::CliSessionConfig cfg{};
  cfg.working_dir = jstring_to_utf8(env, j_working_dir);
  cfg.sandbox_root = jstring_to_utf8(env, j_sandbox_root);
  cfg.default_json = (default_json == JNI_TRUE);
  auto session = std::make_shared<yacut::cli::CliSession>(std::move(cfg));
  const jlong handle = g_next_cli_session_handle.fetch_add(1, std::memory_order_relaxed);
  std::lock_guard<std::mutex> lock(g_cli_session_mutex);
  g_cli_sessions.emplace(handle, std::move(session));
  return handle;
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeCliSessionClose(JNIEnv* /*env*/,
                                                                            jclass /*clazz*/,
                                                                            jlong handle) {
  // Remove from registry under lock, then close outside lock to avoid ABBA / UAF.
  auto session = unregister_cli_session(handle);
  if (session) {
    session->close();
  }
}

JNIEXPORT void JNICALL Java_com_yacut_sdk_YACutNative_nativeCliSessionCancelAll(JNIEnv* /*env*/,
                                                                                jclass /*clazz*/,
                                                                                jlong handle) {
  auto session = lookup_cli_session(handle);
  if (session) {
    session->cancel_all();
  }
}

JNIEXPORT jboolean JNICALL Java_com_yacut_sdk_YACutNative_nativeCliSessionIsClosed(
    JNIEnv* /*env*/, jclass /*clazz*/, jlong handle) {
  auto session = lookup_cli_session(handle);
  return (!session || session->is_closed()) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jint JNICALL Java_com_yacut_sdk_YACutNative_nativeCliSessionActiveCount(JNIEnv* /*env*/,
                                                                                  jclass /*clazz*/,
                                                                                  jlong handle) {
  auto session = lookup_cli_session(handle);
  return session ? static_cast<jint>(session->active_command_count()) : 0;
}

JNIEXPORT jobject JNICALL Java_com_yacut_sdk_YACutNative_nativeCliSessionRunCommand(
    JNIEnv* env, jclass /*clazz*/, jlong session_handle, jstring j_command_line,
    jlong cancel_handle, jobject j_stream_bridge) {
  auto session = lookup_cli_session(session_handle);
  if (!session) {
    yacut::cli::CliResult closed{};
    closed.exit_code = yacut::cli::ExitCode::cancelled;
    closed.stderr_text = "Error [session_closed]: CLI session is closed\n";
    return make_cli_result_obj(env, closed);
  }
  const std::string cmd = jstring_to_utf8(env, j_command_line);
  yacut::cli::CliRunOptions opts{};
  opts.capture_output = true;
  opts.cancel_source = lookup_cli_cancel(cancel_handle);
  attach_stream_callbacks(env, j_stream_bridge, opts);
  const yacut::cli::CliResult res = session->run_command(cmd, opts);
  return make_cli_result_obj(env, res);
}

}  // extern "C"
