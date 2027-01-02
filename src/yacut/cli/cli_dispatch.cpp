// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "cli_internal.hpp"

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace yacut::cli {

// ---- CliSession::Impl (self-kept alive via shared_ptr by in-flight calls) --

struct CliSession::Impl {
  const CliSessionConfig config;
  mutable std::mutex mutex;
  mutable std::condition_variable drain_cv;
  bool closed = false;
  std::size_t active_count = 0;
  std::vector<std::weak_ptr<CliCancelSource>> active_cancels;
  std::vector<std::thread::id> active_threads;

  explicit Impl(CliSessionConfig cfg) : config(std::move(cfg)) {}

  struct ActiveRunGuard {
    std::shared_ptr<Impl> state;
    std::thread::id tid{};

    ActiveRunGuard() = default;
    ActiveRunGuard(std::shared_ptr<Impl> s, std::thread::id t) noexcept
        : state(std::move(s)), tid(t) {}
    ActiveRunGuard(const ActiveRunGuard&) = delete;
    ActiveRunGuard& operator=(const ActiveRunGuard&) = delete;
    ActiveRunGuard(ActiveRunGuard&&) = delete;
    ActiveRunGuard& operator=(ActiveRunGuard&&) = delete;

    ~ActiveRunGuard() {
      if (!state) {
        return;
      }
      bool notify = false;
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->active_count > 0U) {
          --state->active_count;
        }
        auto it = std::find(state->active_threads.begin(), state->active_threads.end(), tid);
        if (it != state->active_threads.end()) {
          state->active_threads.erase(it);
        }
        // Prune expired weak cancel entries opportunistically.
        state->active_cancels.erase(
            std::remove_if(state->active_cancels.begin(), state->active_cancels.end(),
                           [](const std::weak_ptr<CliCancelSource>& w) { return w.expired(); }),
            state->active_cancels.end());
        notify = (state->active_count == 0U);
      }
      if (notify) {
        state->drain_cv.notify_all();
      }
    }
  };

  void broadcast_cancel_unlocked_snapshot(bool mark_closed) noexcept {
    try {
      std::vector<std::shared_ptr<CliCancelSource>> to_cancel;
      {
        std::lock_guard<std::mutex> lock(mutex);
        if (mark_closed) {
          closed = true;
        }
        to_cancel.reserve(active_cancels.size());
        for (const auto& weak : active_cancels) {
          if (auto locked = weak.lock()) {
            to_cancel.push_back(std::move(locked));
          }
        }
        active_cancels.clear();
      }
      // Always invoke cancel() outside session mutex to preserve strict lock ordering.
      for (const auto& src : to_cancel) {
        src->cancel();
      }
    } catch (...) {
      return;
    }
  }

  static bool is_leading_program_name(std::string_view token) {
    const std::string lower = to_lower_ascii(token);
    return lower == "yacut" || lower == "yacut.exe";
  }

  static CliResult execute(const std::shared_ptr<Impl>& state,
                           const std::vector<std::string>& args,
                           const CliRunOptions& options) {
    CliResult result{};
    const std::string working_dir =
        !options.working_dir.empty()
            ? options.working_dir
            : (state ? state->config.working_dir : std::string{});
    const std::string sandbox_root =
        !options.sandbox_root.empty()
            ? options.sandbox_root
            : (state ? state->config.sandbox_root : std::string{});
    const bool default_json =
        options.default_json.has_value()
            ? *options.default_json
            : (state ? state->config.default_json : false);

    std::shared_ptr<CliCancelSource> cancel_src =
        options.cancel_source ? options.cancel_source : std::make_shared<CliCancelSource>();

    std::unique_ptr<ActiveRunGuard> run_guard;
    if (state) {
      bool is_closed = false;
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->closed) {
          is_closed = true;
        } else {
          ++state->active_count;
          const std::thread::id tid = std::this_thread::get_id();
          state->active_threads.push_back(tid);
          state->active_cancels.push_back(cancel_src);
          run_guard = std::make_unique<ActiveRunGuard>(state, tid);
        }
      }
      if (is_closed) {
        CliContext closed_ctx(result, options, working_dir, sandbox_root, default_json, cancel_src);
        const std::string_view cmd =
            args.empty() ? std::string_view("cli") : std::string_view(args[0]);
        result.exit_code = closed_ctx.emit_error(closed_ctx.effective_json(args), cmd,
                                                 "session_closed", "CLI session is closed",
                                                 ExitCode::cancelled);
        return result;
      }
    }

    CliContext ctx(result, options, working_dir, sandbox_root, default_json, cancel_src);
    if (ctx.is_cancelled()) {
      const std::string_view cmd =
          args.empty() ? std::string_view("cli") : std::string_view(args[0]);
      result.exit_code = ctx.emit_cancelled(ctx.effective_json(args), cmd);
      return result;
    }

    result.exit_code = dispatch_cli(ctx, args);
    return result;
  }

  static CliResult execute_command_line(const std::shared_ptr<Impl>& state,
                                        std::string_view command_line,
                                        const CliRunOptions& options) {
    const auto tokenized = tokenize_command_line(command_line);
    if (!tokenized) {
      CliResult result{};
      const std::string working_dir =
          !options.working_dir.empty()
              ? options.working_dir
              : (state ? state->config.working_dir : std::string{});
      const std::string sandbox_root =
          !options.sandbox_root.empty()
              ? options.sandbox_root
              : (state ? state->config.sandbox_root : std::string{});
      const bool default_json =
          options.default_json.has_value()
              ? *options.default_json
              : (state ? state->config.default_json : false);
      const bool want_json =
          default_json || command_line.find("--json") != std::string_view::npos;
      CliContext ctx(result, options, working_dir, sandbox_root, default_json,
                     options.cancel_source);
      result.exit_code = ctx.emit_error(want_json, "cli", "invalid_command_line",
                                        "unterminated quote in command line",
                                        ExitCode::usage_error);
      return result;
    }

    std::vector<std::string> args = tokenized.value();
    if (!args.empty() && is_leading_program_name(args[0])) {
      args.erase(args.begin());
    }
    return execute(state, args, options);
  }
};

// ---- Dispatch --------------------------------------------------------------

ExitCode dispatch_cli(CliContext& ctx, const std::vector<std::string>& args) {
  if (args.empty()) {
    print_usage(ctx);
    return ExitCode::usage_error;
  }

  const std::string& cmd = args[0];
  if (cmd == "--help" || cmd == "-h" || cmd == "help") {
    print_usage(ctx);
    return ExitCode::ok;
  }
  if (cmd == "--version" || cmd == "-v" || cmd == "version") {
    return cmd_version(ctx, args);
  }
  if (cmd == "doctor") {
    return cmd_doctor(ctx, args);
  }
  if (cmd == "presets") {
    return cmd_presets(ctx, args);
  }
  if (cmd == "probe") {
    return cmd_probe(ctx, args);
  }
  if (cmd == "inspect-video") {
    return cmd_inspect_video(ctx, args);
  }
  if (cmd == "extract-audio") {
    return cmd_extract_audio(ctx, args);
  }
  if (cmd == "validate") {
    return cmd_validate(ctx, args);
  }
  if (cmd == "export") {
    return cmd_export(ctx, args);
  }
  if (cmd == "audio") {
    return cmd_audio(ctx, args);
  }
  if (cmd == "color") {
    return cmd_color(ctx, args);
  }
  if (cmd == "effect") {
    return cmd_effect(ctx, args);
  }
  if (cmd == "history") {
    return cmd_history(ctx, args);
  }
  if (cmd == "undo") {
    return cmd_undo(ctx, args);
  }
  if (cmd == "redo") {
    return cmd_redo(ctx, args);
  }

  return ctx.emit_error(ctx.effective_json(args), cmd, "unknown_command",
                        "unknown command: " + cmd, ExitCode::usage_error);
}

// ---- CliSession public methods ---------------------------------------------

CliSession::CliSession(CliSessionConfig config)
    : impl_(std::make_shared<Impl>(std::move(config))) {}

CliSession::~CliSession() { close(); }

CliSession::CliSession(CliSession&&) noexcept = default;
CliSession& CliSession::operator=(CliSession&& other) noexcept {
  if (this != &other) {
    close();
    impl_ = std::move(other.impl_);
  }
  return *this;
}

CliResult CliSession::run_command(std::string_view command_line,
                                  const CliRunOptions& options) const {
  // Capture shared_ptr copy so in-flight execution outlives concurrent destruction safely.
  const std::shared_ptr<Impl> state = impl_;
  if (!state) {
    CliResult result{};
    CliContext ctx(result, options, options.working_dir, options.sandbox_root,
                   options.default_json.value_or(false), options.cancel_source);
    const bool want_json =
        ctx.default_json() || command_line.find("--json") != std::string_view::npos;
    result.exit_code = ctx.emit_error(want_json, "cli", "session_closed",
                                      "CLI session has been moved from", ExitCode::cancelled);
    return result;
  }
  return Impl::execute_command_line(state, command_line, options);
}

CliResult CliSession::run_args(std::span<const std::string> args,
                               const CliRunOptions& options) const {
  const std::shared_ptr<Impl> state = impl_;
  std::vector<std::string> copy(args.begin(), args.end());
  if (!state) {
    CliResult result{};
    CliContext ctx(result, options, options.working_dir, options.sandbox_root,
                   options.default_json.value_or(false), options.cancel_source);
    const std::string_view cmd = copy.empty() ? std::string_view("cli") : std::string_view(copy[0]);
    result.exit_code = ctx.emit_error(ctx.effective_json(copy), cmd, "session_closed",
                                      "CLI session has been moved from", ExitCode::cancelled);
    return result;
  }
  return Impl::execute(state, copy, options);
}

void CliSession::cancel_all() noexcept {
  const std::shared_ptr<Impl> state = impl_;
  if (state) {
    state->broadcast_cancel_unlocked_snapshot(false);
  }
}

void CliSession::close() noexcept {
  const std::shared_ptr<Impl> state = impl_;
  if (state) {
    state->broadcast_cancel_unlocked_snapshot(true);
  }
}

void CliSession::wait_all() const noexcept {
  const std::shared_ptr<Impl> state = impl_;
  if (!state) {
    return;
  }
  const std::thread::id self = std::this_thread::get_id();
  std::unique_lock<std::mutex> lock(state->mutex);
  if (std::find(state->active_threads.begin(), state->active_threads.end(), self) !=
      state->active_threads.end()) {
    // Calling wait_all() from inside an active command/callback thread would self-deadlock.
    return;
  }
  state->drain_cv.wait(lock, [&]() { return state->active_count == 0U; });
}

bool CliSession::is_closed() const noexcept {
  const std::shared_ptr<Impl> state = impl_;
  if (!state) {
    return true;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return state->closed;
}

std::size_t CliSession::active_command_count() const noexcept {
  const std::shared_ptr<Impl> state = impl_;
  if (!state) {
    return 0U;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return state->active_count;
}

// ---- Stateless convenience functions ---------------------------------------

CliResult run_command(std::string_view command_line, const CliRunOptions& options) {
  CliSession session;
  return session.run_command(command_line, options);
}

CliResult run_args(std::span<const std::string> args, const CliRunOptions& options) {
  CliSession session;
  return session.run_args(args, options);
}

}  // namespace yacut::cli
