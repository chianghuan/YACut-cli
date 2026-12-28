// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "preview_server/preview_cli.hpp"
#include "preview_server/preview_server.hpp"
#include "yacut/cli/cli.hpp"

namespace {

#if defined(_WIN32)
std::string wide_arg_to_utf8(const wchar_t* arg) {
  if (arg == nullptr) {
    return {};
  }
  const int needed = WideCharToMultiByte(CP_UTF8, 0, arg, -1, nullptr, 0, nullptr, nullptr);
  if (needed <= 1) {
    return {};
  }
  std::string out(static_cast<std::size_t>(needed - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, arg, -1, out.data(), needed, nullptr, nullptr);
  return out;
}
#endif

int run_desktop_cli(const std::vector<std::string>& args) {
  if (!args.empty() && args[0] == "preview-server") {
    std::vector<std::string> sub_args(args.begin() + 1, args.end());
    return yacut::preview_server::run(sub_args);
  }
  if (!args.empty() && args[0] == "preview") {
    std::vector<std::string> sub_args(args.begin() + 1, args.end());
    return yacut::preview_server::run_preview_cli(sub_args);
  }
  yacut::cli::CliRunOptions opts{};
  opts.capture_output = false;
  opts.on_stdout = [](std::string_view chunk) {
    std::cout.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    std::cout.flush();
  };
  opts.on_stderr = [](std::string_view chunk) {
    std::cerr.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    std::cerr.flush();
  };
  const yacut::cli::CliResult result = yacut::cli::run_args(args, opts);
  return static_cast<int>(result.exit_code);
}

}  // namespace

#if defined(_WIN32)
int wmain(int argc, wchar_t** argv) {
  SetConsoleOutputCP(CP_UTF8);
  SetConsoleCP(CP_UTF8);
  std::vector<std::string> args;
  args.reserve(argc > 1 ? static_cast<std::size_t>(argc - 1) : 0U);
  for (int i = 1; i < argc; ++i) {
    args.push_back(wide_arg_to_utf8(argv[i]));
  }
  return run_desktop_cli(args);
}
#else
int main(int argc, char** argv) {
  std::vector<std::string> args;
  args.reserve(argc > 1 ? static_cast<std::size_t>(argc - 1) : 0U);
  for (int i = 1; i < argc; ++i) {
    args.emplace_back(argv[i] != nullptr ? argv[i] : "");
  }
  return run_desktop_cli(args);
}
#endif
