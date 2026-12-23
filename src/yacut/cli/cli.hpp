// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// YACut 嵌入式 CLI 命令解释器公共入口（全平台：桌面 / iOS / Android）。
//
// 设计契约：
// - 零第三方头泄漏（nlohmann/json 等依赖完全收口在实现文件内）；
// - 零全局标准流污染（每次调用独享输出缓冲与回调，支持多线程并发执行）；
// - 线程安全与析构安全：CliSession 内部采用 shared_ptr<Impl> 自保活，
//   ~CliSession() / close() 仅做标闭与锁外广播取消，绝不在析构期阻塞等待或引发 UAF。

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/core/error.hpp"
#include "yacut/export.hpp"

namespace yacut::cli {

struct CliCancelHookAccess;

enum class ExitCode : int {
  ok = 0,
  runtime_error = 1,
  usage_error = 2,
  validation_error = 3,
  cancelled = 4,
};

// 线程安全取消源：宿主可在任意线程触发 cancel()；
// 长任务通过内部同步排空钩子立即响应，确保 cancel() 回调与局部引擎对象析构无竞态。
class YACUT_API CliCancelSource {
 public:
  CliCancelSource();
  ~CliCancelSource();

  CliCancelSource(const CliCancelSource&) = delete;
  CliCancelSource& operator=(const CliCancelSource&) = delete;

  void cancel() noexcept;
  bool is_cancelled() const noexcept;

 private:
  friend struct CliCancelHookAccess;
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

// 会话级默认配置（适合移动端按“对话/任务”创建并持有）。
struct CliSessionConfig {
  // 相对路径基准目录（移动端不可依赖进程全局 cwd，且不会修改 chdir）。
  std::string working_dir;
  // 可选：路径沙箱根目录；非空时拒绝越界访问该目录之外的路径。
  std::string sandbox_root;
  // 可选：默认启用 JSON 输出模式（等价于自动附加 --json）。
  bool default_json = false;
};

// 单次命令执行选项。
struct CliRunOptions {
  // 可选：覆盖会话级 working_dir / sandbox_root / default_json（为空时沿用会话配置）。
  std::string working_dir;
  std::string sandbox_root;
  std::optional<bool> default_json;
  // 可选：单次命令取消源（仍自动联动所属 CliSession::cancel_all() / close()）。
  std::shared_ptr<CliCancelSource> cancel_source;
  // 可选：流式输出回调（在命令执行结束前严格排空，返回后绝不再触发）。
  std::function<void(std::string_view)> on_stdout;
  std::function<void(std::string_view)> on_stderr;
  // 是否将输出同步收集至 CliResult::stdout_text / stderr_text。
  bool capture_output = true;
};

struct CliResult {
  ExitCode exit_code = ExitCode::ok;
  std::string stdout_text;
  std::string stderr_text;
};

// 轻量 CLI 会话实例：
// - 支持多线程并发调用 run_command / run_args / cancel_all / close；
// - ~CliSession() 非阻塞：标记关闭并在锁外取消全部在途任务，在途线程通过 Impl 自保活安全收尾。
class YACUT_API CliSession {
 public:
  explicit CliSession(CliSessionConfig config = {});
  ~CliSession();

  CliSession(const CliSession&) = delete;
  CliSession& operator=(const CliSession&) = delete;
  CliSession(CliSession&&) noexcept;
  CliSession& operator=(CliSession&&) noexcept;

  CliResult run_command(std::string_view command_line, const CliRunOptions& options = {}) const;
  CliResult run_args(std::span<const std::string> args, const CliRunOptions& options = {}) const;

  // 取消该会话下当前全部在途命令（会话仍可继续接收后续命令）。
  void cancel_all() noexcept;

  // 关闭会话：拒绝后续新命令并广播取消全部在途命令；幂等、线程安全、不阻塞。
  void close() noexcept;

  // 显式等待全部在途命令结束（若从本会话在途命令/回调线程自调用则直接返回避免死锁）。
  void wait_all() const noexcept;

  bool is_closed() const noexcept;
  std::size_t active_command_count() const noexcept;

 private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

// 便捷无状态入口（单次执行，无需预先创建会话）。
YACUT_API CliResult run_command(std::string_view command_line, const CliRunOptions& options = {});
YACUT_API CliResult run_args(std::span<const std::string> args, const CliRunOptions& options = {});

// 命令行字符串分词工具（支持单双引号与转义，校验未闭合引号）。
YACUT_API core::Expected<std::vector<std::string>> tokenize_command_line(
    std::string_view command_line);

// 自描述命令参考手册（Markdown），可直接提供给 Agent App 注入 Tool Description / Prompt。
YACUT_API std::string_view command_reference_markdown() noexcept;

}  // namespace yacut::cli
