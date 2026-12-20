// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "cli_commands.hpp"

#include <iostream>
#include <string>
#include <vector>

#include "cli_common.hpp"

namespace yacut::cli {

ExitCode run_cli(const std::vector<std::string>& args) {
  if (args.empty()) {
    print_usage(std::cout);
    return ExitCode::usage_error;
  }

  const std::string& cmd = args[0];
  if (cmd == "--help" || cmd == "-h" || cmd == "help") {
    print_usage(std::cout);
    return ExitCode::ok;
  }
  if (cmd == "--version" || cmd == "-v" || cmd == "version") {
    return cmd_version(args);
  }
  if (cmd == "doctor") {
    return cmd_doctor(args);
  }
  if (cmd == "presets") {
    return cmd_presets(args);
  }
  if (cmd == "probe") {
    return cmd_probe(args);
  }
  if (cmd == "inspect-video") {
    return cmd_inspect_video(args);
  }
  if (cmd == "extract-audio") {
    return cmd_extract_audio(args);
  }
  if (cmd == "validate") {
    return cmd_validate(args);
  }
  if (cmd == "export") {
    return cmd_export(args);
  }
  if (cmd == "audio") {
    return cmd_audio(args);
  }

  return emit_error(has_json_flag(args), cmd, "unknown_command",
                    "unknown command: " + cmd, ExitCode::usage_error);
}

}  // namespace yacut::cli
