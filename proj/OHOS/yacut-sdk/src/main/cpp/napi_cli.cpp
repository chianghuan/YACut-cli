// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "napi_common.hpp"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yacut/cli/cli.hpp"

namespace yacut::ohos_napi {

namespace {

std::mutex g_cli_session_mutex;
std::unordered_map<std::int64_t, std::shared_ptr<yacut::cli::CliSession>> g_cli_sessions;
std::atomic<std::int64_t> g_next_cli_session_handle{1};

std::mutex g_cli_cancel_mutex;
std::unordered_map<std::int64_t, std::shared_ptr<yacut::cli::CliCancelSource>> g_cli_cancels;
std::atomic<std::int64_t> g_next_cli_cancel_handle{1};

std::shared_ptr<yacut::cli::CliSession> lookup_cli_session(std::int64_t handle) {
  if (handle <= 0) {
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(g_cli_session_mutex);
  const auto it = g_cli_sessions.find(handle);
  return it != g_cli_sessions.end() ? it->second : nullptr;
}

std::shared_ptr<yacut::cli::CliSession> unregister_cli_session(std::int64_t handle) {
  if (handle <= 0) {
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(g_cli_session_mutex);
  const auto it = g_cli_sessions.find(handle);
  if (it == g_cli_sessions.end()) {
    return nullptr;
  }
  auto session = std::move(it->second);
  g_cli_sessions.erase(it);
  return session;
}

std::shared_ptr<yacut::cli::CliCancelSource> lookup_cli_cancel(std::int64_t handle) {
  if (handle <= 0) {
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(g_cli_cancel_mutex);
  const auto it = g_cli_cancels.find(handle);
  return it != g_cli_cancels.end() ? it->second : nullptr;
}

std::shared_ptr<yacut::cli::CliCancelSource> unregister_cli_cancel(std::int64_t handle) {
  if (handle <= 0) {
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

napi_value make_cli_result_obj(napi_env env, const yacut::cli::CliResult& res) {
  napi_value obj = nullptr;
  napi_create_object(env, &obj);
  set_prop_int32(env, obj, "exitCode", static_cast<std::int32_t>(res.exit_code));
  set_prop_string(env, obj, "stdoutText", res.stdout_text);
  set_prop_string(env, obj, "stderrText", res.stderr_text);
  return obj;
}

void dispatch_cli_chunk_js(napi_env env, napi_value js_cb, std::string&& chunk) {
  napi_value arg = make_string(env, chunk);
  napi_value global = nullptr;
  napi_get_global(env, &global);
  napi_value result = nullptr;
  napi_call_function(env, global, js_cb, 1, &arg, &result);
}

std::vector<napi_value> get_cli_args(napi_env env, napi_callback_info info, std::size_t max_args) {
  std::size_t argc = max_args;
  std::vector<napi_value> argv(max_args, nullptr);
  napi_get_cb_info(env, info, &argc, argv.data(), nullptr, nullptr);
  argv.resize(argc);
  return argv;
}

napi_value cli_arg_at(const std::vector<napi_value>& argv, std::size_t idx) {
  return idx < argv.size() ? argv[idx] : nullptr;
}

struct CliAsyncWorkContext {
  napi_async_work work = nullptr;
  napi_deferred deferred = nullptr;
  std::shared_ptr<yacut::cli::CliSession> session;
  std::shared_ptr<yacut::cli::CliCancelSource> cancel_source;
  std::string command_line;
  std::shared_ptr<TsfnCallback<std::string>> on_stdout_tsfn;
  std::shared_ptr<TsfnCallback<std::string>> on_stderr_tsfn;
  yacut::cli::CliResult result{};
};

void cli_async_execute(napi_env /*env*/, void* data) {
  auto* ctx = static_cast<CliAsyncWorkContext*>(data);
  if (ctx->session == nullptr) {
    ctx->result.exit_code = yacut::cli::ExitCode::cancelled;
    ctx->result.stderr_text = "Error [session_closed]: CLI session is closed\n";
    return;
  }
  yacut::cli::CliRunOptions opts{};
  opts.capture_output = true;
  opts.cancel_source = ctx->cancel_source;
  if (ctx->on_stdout_tsfn != nullptr) {
    auto tsfn = ctx->on_stdout_tsfn;
    opts.on_stdout = [tsfn](std::string_view chunk) { tsfn->call(std::string(chunk)); };
  }
  if (ctx->on_stderr_tsfn != nullptr) {
    auto tsfn = ctx->on_stderr_tsfn;
    opts.on_stderr = [tsfn](std::string_view chunk) { tsfn->call(std::string(chunk)); };
  }
  ctx->result = ctx->session->run_command(ctx->command_line, opts);
}

void cli_async_complete(napi_env env, napi_status status, void* data) {
  std::unique_ptr<CliAsyncWorkContext> ctx(static_cast<CliAsyncWorkContext*>(data));
  if (ctx->on_stdout_tsfn != nullptr) {
    ctx->on_stdout_tsfn->reset();
  }
  if (ctx->on_stderr_tsfn != nullptr) {
    ctx->on_stderr_tsfn->reset();
  }
  if (ctx->deferred != nullptr) {
    if (status == napi_cancelled) {
      ctx->result.exit_code = yacut::cli::ExitCode::cancelled;
    }
    napi_value res_obj = make_cli_result_obj(env, ctx->result);
    napi_resolve_deferred(env, ctx->deferred, res_obj);
  }
  if (ctx->work != nullptr) {
    napi_delete_async_work(env, ctx->work);
  }
}

napi_value napi_cli_command_reference_markdown(napi_env env, napi_callback_info /*info*/) {
  return make_string(env, yacut::cli::command_reference_markdown());
}

napi_value napi_cli_create_cancel_source(napi_env env, napi_callback_info /*info*/) {
  const std::int64_t handle = g_next_cli_cancel_handle.fetch_add(1, std::memory_order_relaxed);
  auto src = std::make_shared<yacut::cli::CliCancelSource>();
  std::lock_guard<std::mutex> lock(g_cli_cancel_mutex);
  g_cli_cancels.emplace(handle, std::move(src));
  return make_int64(env, handle);
}

napi_value napi_cli_cancel_source(napi_env env, napi_callback_info info) {
  const auto argv = get_cli_args(env, info, 1);
  auto src = lookup_cli_cancel(get_int64(env, cli_arg_at(argv, 0), 0));
  if (src) {
    src->cancel();
  }
  return make_undefined(env);
}

napi_value napi_cli_release_cancel_source(napi_env env, napi_callback_info info) {
  const auto argv = get_cli_args(env, info, 1);
  static_cast<void>(unregister_cli_cancel(get_int64(env, cli_arg_at(argv, 0), 0)));
  return make_undefined(env);
}

napi_value napi_cli_session_create(napi_env env, napi_callback_info info) {
  const auto argv = get_cli_args(env, info, 1);
  napi_value cfg_obj = cli_arg_at(argv, 0);

  yacut::cli::CliSessionConfig cfg{};
  cfg.working_dir = get_prop_string(env, cfg_obj, "workingDir");
  cfg.sandbox_root = get_prop_string(env, cfg_obj, "sandboxRoot");
  cfg.default_json = get_prop_bool(env, cfg_obj, "defaultJson", false);

  auto session = std::make_shared<yacut::cli::CliSession>(std::move(cfg));
  const std::int64_t handle = g_next_cli_session_handle.fetch_add(1, std::memory_order_relaxed);
  std::lock_guard<std::mutex> lock(g_cli_session_mutex);
  g_cli_sessions.emplace(handle, std::move(session));
  return make_int64(env, handle);
}

napi_value napi_cli_session_close(napi_env env, napi_callback_info info) {
  const auto argv = get_cli_args(env, info, 1);
  auto session = unregister_cli_session(get_int64(env, cli_arg_at(argv, 0), 0));
  if (session) {
    session->close();
  }
  return make_undefined(env);
}

napi_value napi_cli_session_cancel_all(napi_env env, napi_callback_info info) {
  const auto argv = get_cli_args(env, info, 1);
  auto session = lookup_cli_session(get_int64(env, cli_arg_at(argv, 0), 0));
  if (session) {
    session->cancel_all();
  }
  return make_undefined(env);
}

napi_value napi_cli_session_is_closed(napi_env env, napi_callback_info info) {
  const auto argv = get_cli_args(env, info, 1);
  auto session = lookup_cli_session(get_int64(env, cli_arg_at(argv, 0), 0));
  return make_bool(env, !session || session->is_closed());
}

napi_value napi_cli_session_active_count(napi_env env, napi_callback_info info) {
  const auto argv = get_cli_args(env, info, 1);
  auto session = lookup_cli_session(get_int64(env, cli_arg_at(argv, 0), 0));
  return make_int32(env, session ? static_cast<std::int32_t>(session->active_command_count()) : 0);
}

napi_value napi_cli_session_execute(napi_env env, napi_callback_info info) {
  // args: (sessionHandle, commandLine, cancelHandle?, onStdout?, onStderr?)
  const auto argv = get_cli_args(env, info, 5);
  auto session = lookup_cli_session(get_int64(env, cli_arg_at(argv, 0), 0));
  if (!session) {
    yacut::cli::CliResult closed{};
    closed.exit_code = yacut::cli::ExitCode::cancelled;
    closed.stderr_text = "Error [session_closed]: CLI session is closed\n";
    return make_cli_result_obj(env, closed);
  }
  const std::string cmd = get_string(env, cli_arg_at(argv, 1));
  const std::int64_t cancel_handle = get_int64(env, cli_arg_at(argv, 2), 0);
  napi_value js_on_stdout = cli_arg_at(argv, 3);
  napi_value js_on_stderr = cli_arg_at(argv, 4);

  yacut::cli::CliRunOptions opts{};
  opts.capture_output = true;
  opts.cancel_source = lookup_cli_cancel(cancel_handle);

  napi_valuetype stdout_type = napi_undefined;
  if (!is_null_or_undefined(env, js_on_stdout) &&
      napi_typeof(env, js_on_stdout, &stdout_type) == napi_ok && stdout_type == napi_function) {
    opts.on_stdout = [env, js_on_stdout](std::string_view chunk) {
      napi_value arg = make_string(env, chunk);
      napi_value global = nullptr;
      napi_get_global(env, &global);
      napi_value ignored = nullptr;
      napi_call_function(env, global, js_on_stdout, 1, &arg, &ignored);
    };
  }
  napi_valuetype stderr_type = napi_undefined;
  if (!is_null_or_undefined(env, js_on_stderr) &&
      napi_typeof(env, js_on_stderr, &stderr_type) == napi_ok && stderr_type == napi_function) {
    opts.on_stderr = [env, js_on_stderr](std::string_view chunk) {
      napi_value arg = make_string(env, chunk);
      napi_value global = nullptr;
      napi_get_global(env, &global);
      napi_value ignored = nullptr;
      napi_call_function(env, global, js_on_stderr, 1, &arg, &ignored);
    };
  }

  const yacut::cli::CliResult res = session->run_command(cmd, opts);
  return make_cli_result_obj(env, res);
}

napi_value napi_cli_session_execute_async(napi_env env, napi_callback_info info) {
  // args: (sessionHandle, commandLine, cancelHandle?, onStdout?, onStderr?) -> Promise<CliResult>
  const auto argv = get_cli_args(env, info, 5);
  auto ctx = std::make_unique<CliAsyncWorkContext>();
  ctx->session = lookup_cli_session(get_int64(env, cli_arg_at(argv, 0), 0));
  ctx->command_line = get_string(env, cli_arg_at(argv, 1));
  ctx->cancel_source = lookup_cli_cancel(get_int64(env, cli_arg_at(argv, 2), 0));
  ctx->on_stdout_tsfn = TsfnCallback<std::string>::create(
      env, cli_arg_at(argv, 3), "YACutCliStdout", &dispatch_cli_chunk_js);
  ctx->on_stderr_tsfn = TsfnCallback<std::string>::create(
      env, cli_arg_at(argv, 4), "YACutCliStderr", &dispatch_cli_chunk_js);

  napi_value promise = nullptr;
  if (napi_create_promise(env, &ctx->deferred, &promise) != napi_ok) {
    throw_yacut_error(env, SdkErrorCode::kInternal, "Failed to create CLI async Promise");
    return make_undefined(env);
  }

  napi_value work_name = make_string(env, "YACutCliExecuteAsync");
  if (napi_create_async_work(env, nullptr, work_name, &cli_async_execute, &cli_async_complete,
                             ctx.get(), &ctx->work) != napi_ok) {
    throw_yacut_error(env, SdkErrorCode::kInternal, "Failed to create CLI async work");
    return make_undefined(env);
  }
  if (napi_queue_async_work(env, ctx->work) != napi_ok) {
    napi_delete_async_work(env, ctx->work);
    throw_yacut_error(env, SdkErrorCode::kInternal, "Failed to queue CLI async work");
    return make_undefined(env);
  }

  ctx.release();  // owned by async work until cli_async_complete
  return promise;
}

napi_property_descriptor make_cli_method(const char* name, napi_callback cb) {
  return napi_property_descriptor{name, nullptr, cb, nullptr, nullptr, nullptr, napi_default,
                                  nullptr};
}

}  // namespace

void register_cli_exports(std::vector<napi_property_descriptor>& props) {
  const napi_property_descriptor methods[] = {
      make_cli_method("cliCommandReferenceMarkdown", napi_cli_command_reference_markdown),
      make_cli_method("cliCreateCancelSource", napi_cli_create_cancel_source),
      make_cli_method("cliCancelSource", napi_cli_cancel_source),
      make_cli_method("cliReleaseCancelSource", napi_cli_release_cancel_source),
      make_cli_method("cliSessionCreate", napi_cli_session_create),
      make_cli_method("cliSessionClose", napi_cli_session_close),
      make_cli_method("cliSessionDestroy", napi_cli_session_close),
      make_cli_method("cliSessionCancelAll", napi_cli_session_cancel_all),
      make_cli_method("cliSessionIsClosed", napi_cli_session_is_closed),
      make_cli_method("cliSessionActiveCount", napi_cli_session_active_count),
      make_cli_method("cliSessionExecute", napi_cli_session_execute),
      make_cli_method("cliSessionExecuteAsync", napi_cli_session_execute_async),
  };
  props.insert(props.end(), std::begin(methods), std::end(methods));
}

}  // namespace yacut::ohos_napi
