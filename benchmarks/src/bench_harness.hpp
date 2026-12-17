// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "bench_memory.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/editor/editor.hpp"

namespace yacut::bench {

using Clock = std::chrono::steady_clock;

// 播放 / Scrub 呈现质量统计（信息性遥测指标：随测试硬件存在差异，不作跨机强红线，但完整落盘追踪）。
struct PlaybackStats {
  bool valid = false;
  std::uint64_t presented_frames = 0;   // 实际收到上屏回调帧数
  std::uint64_t expected_frames = 0;    // 理论应呈现帧数
  std::uint64_t dropped_frames = 0;     // 缺失/掉帧数
  std::uint64_t jank_count = 0;         // 卡顿次数（相邻帧间隔 > 1.5x 目标帧周期）
  std::uint64_t severe_jank_count = 0;  // 严重卡顿次数（相邻帧间隔 > 3.0x 目标帧周期）
  double max_frame_gap_ms = 0.0;        // 最大单次帧间间隔
  double presented_fps = 0.0;           // 实测上屏帧率
};

struct BenchResult {
  std::string name;
  std::string category;  // core | gpu | lottie | ocio | playback | scrub | grab | export
  int iterations = 0;
  double median_ms = 0.0;
  double mean_ms = 0.0;
  double p95_ms = 0.0;
  double min_ms = 0.0;
  double unit_scale = 1.0;
  std::string unit_label;

  MemorySample mem_before;
  MemorySample mem_peak;
  MemorySample mem_after;

  PlaybackStats playback;
};

struct BenchOptions {
  bool json_mode = false;
  bool csv_mode = false;
  bool cpu_only = false;
  bool list_only = false;
  std::string filter;
  std::string profile_name;
};

class BenchContext {
 public:
  explicit BenchContext(BenchOptions opts);
  ~BenchContext();

  const BenchOptions& options() const noexcept { return opts_; }
  const std::filesystem::path& temp_dir() const noexcept { return temp_dir_; }
  const std::vector<BenchResult>& results() const noexcept { return results_; }

  bool matches(std::string_view name) const noexcept;
  void record(BenchResult result);

  // 运行计时基准并自动采样内存水位（运行前 / 每轮迭代后峰值 / 用例结束后残留）。
  template <typename Fn>
  void run(std::string name, std::string category, int warmup, int iterations, Fn&& fn,
           double unit_scale = 1.0, std::string unit_label = "ops/s",
           PlaybackStats* out_playback = nullptr) {
    if (!matches(name)) {
      return;
    }
    if (opts_.list_only) {
      BenchResult stub;
      stub.name = std::move(name);
      stub.category = std::move(category);
      results_.push_back(std::move(stub));
      return;
    }
    const MemorySample mem_before = sample_memory();
    MemorySample mem_peak = mem_before;

    for (int i = 0; i < warmup; ++i) {
      fn();
      mem_peak.take_max(sample_memory());
    }

    std::vector<double> samples;
    samples.reserve(static_cast<std::size_t>(iterations));
    for (int i = 0; i < iterations; ++i) {
      const auto t0 = Clock::now();
      fn();
      const auto t1 = Clock::now();
      const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
      samples.push_back(ms);
      mem_peak.take_max(sample_memory());
    }

    const MemorySample mem_after = sample_memory();
    mem_peak.take_max(mem_after);

    std::sort(samples.begin(), samples.end());
    const double sum = std::accumulate(samples.begin(), samples.end(), 0.0);
    const std::size_t n = samples.size();
    const double median =
        (n % 2 == 1) ? samples[n / 2] : 0.5 * (samples[n / 2 - 1] + samples[n / 2]);
    const std::size_t p95_idx =
        std::min(n - 1, static_cast<std::size_t>(std::ceil(static_cast<double>(n) * 0.95) - 1.0));

    BenchResult res;
    res.name = std::move(name);
    res.category = std::move(category);
    res.iterations = iterations;
    res.median_ms = median;
    res.mean_ms = sum / static_cast<double>(n);
    res.p95_ms = samples[p95_idx];
    res.min_ms = samples.front();
    res.unit_scale = unit_scale;
    res.unit_label = std::move(unit_label);
    res.mem_before = mem_before;
    res.mem_peak = mem_peak;
    res.mem_after = mem_after;
    if (out_playback != nullptr && out_playback->valid) {
      res.playback = *out_playback;
    }
    results_.push_back(std::move(res));
  }

  // 防止编译器将无副作用计算结果优化消除。
  static volatile double sink;

 private:
  BenchOptions opts_;
  std::filesystem::path temp_dir_;
  std::vector<BenchResult> results_;
};

class FileAssetOpener final : public draft::AssetOpener {
 public:
  core::Expected<core::SourceId> open(std::string_view /*asset_id*/,
                                      std::string_view resolved_path) override {
    if (!std::filesystem::exists(std::filesystem::path(resolved_path))) {
      return core::ErrorCode::container_open_failed;
    }
    return next_id_++;
  }

 private:
  core::SourceId next_id_ = 1;
};

std::filesystem::path data_path(const char* relative);
std::string read_text_file(const std::filesystem::path& p);
void register_desktop_backends(editor::YACutEditor& editor, bool cpu_only);
std::string active_backends_summary(bool cpu_only);

void print_table(const BenchContext& ctx, const SystemInfo& sys, const MemorySample& end_mem);
void print_csv(const BenchContext& ctx);
void print_json(const BenchContext& ctx, const SystemInfo& sys, const MemorySample& end_mem);

// 各模块基准注册函数。
void run_core_benchmarks(BenchContext& ctx);
void run_gpu_benchmarks(BenchContext& ctx);
void run_lottie_benchmarks(BenchContext& ctx);
void run_playback_scrub_benchmarks(BenchContext& ctx);
void run_e2e_benchmarks(BenchContext& ctx);

}  // namespace yacut::bench
