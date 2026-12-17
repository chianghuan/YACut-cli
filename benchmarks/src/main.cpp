// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "bench_harness.hpp"

#include <iostream>
#include <string>
#include <string_view>

namespace {

void print_usage(const char* argv0) {
  std::cout << "Usage: " << argv0 << " [options]\n"
            << "  --json               Output machine-readable JSON snapshot (with metadata, VSS/RSS/PSS, playback telemetry)\n"
            << "  --csv                Output CSV table\n"
            << "  --filter=<substr>    Run only benchmarks whose name contains <substr>\n"
            << "  --profile=<name>     Tag JSON output with hardware profile name (e.g. macos-arm64-m1max-metal)\n"
            << "  --cpu-only           Disable GPU/hardware backends and benchmark CPU fallback\n"
            << "  --list               List benchmark names without running\n"
            << "  --help               Show this help\n";
}

}  // namespace

int main(int argc, char** argv) {
  yacut::bench::BenchOptions opts;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--json") {
      opts.json_mode = true;
    } else if (arg == "--csv") {
      opts.csv_mode = true;
    } else if (arg == "--cpu-only") {
      opts.cpu_only = true;
    } else if (arg == "--list") {
      opts.list_only = true;
    } else if (arg == "--new-features") {
      // 向后兼容旧脚本参数：现在默认即全量运行。
    } else if (arg.rfind("--filter=", 0) == 0) {
      opts.filter = std::string(arg.substr(9));
    } else if (arg.rfind("--profile=", 0) == 0) {
      opts.profile_name = std::string(arg.substr(10));
    } else if (arg == "--help" || arg == "-h") {
      print_usage(argv[0]);
      return 0;
    } else {
      std::cerr << "Unknown option: " << arg << "\n";
      print_usage(argv[0]);
      return 2;
    }
  }

  const auto sys = yacut::bench::detect_system_info();
  yacut::bench::BenchContext ctx(opts);

  yacut::bench::run_core_benchmarks(ctx);
  yacut::bench::run_gpu_benchmarks(ctx);
  yacut::bench::run_lottie_benchmarks(ctx);
  yacut::bench::run_playback_scrub_benchmarks(ctx);
  yacut::bench::run_e2e_benchmarks(ctx);

  if (opts.list_only) {
    for (const auto& r : ctx.results()) {
      std::cout << r.name << " (" << r.category << ")\n";
    }
    return 0;
  }

  const auto end_mem = yacut::bench::sample_memory();
  if (opts.json_mode) {
    yacut::bench::print_json(ctx, sys, end_mem);
  } else if (opts.csv_mode) {
    yacut::bench::print_csv(ctx);
  } else {
    yacut::bench::print_table(ctx, sys, end_mem);
  }
  return 0;
}
