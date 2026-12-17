// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "bench_harness.hpp"

#include <ctime>
#include <iomanip>
#include <iostream>
#include <sstream>

#include "yacut/core/color_management.hpp"
#if defined(_WIN32)
#include "yacut/platform/windows/windows_backends.hpp"
#endif
#if defined(__APPLE__) && defined(YACUT_HAS_METAL)
#include "yacut/platform/apple/apple_backends.hpp"
#endif

namespace yacut::bench {

volatile double BenchContext::sink = 0.0;

namespace {

std::string json_escape(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (const char ch : s) {
    switch (ch) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        out.push_back(ch);
        break;
    }
  }
  return out;
}

std::string utc_iso8601_now() {
  const std::time_t now = std::time(nullptr);
  std::tm tm_utc{};
#if defined(_WIN32)
  gmtime_s(&tm_utc, &now);
#else
  gmtime_r(&now, &tm_utc);
#endif
  char buf[32] = {};
  std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm_utc);
  return std::string(buf);
}

}  // namespace

BenchContext::BenchContext(BenchOptions opts) : opts_(std::move(opts)) {
  temp_dir_ = std::filesystem::temp_directory_path() /
              ("yacut_bench_" + std::to_string(Clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(temp_dir_);
}

BenchContext::~BenchContext() {
  std::error_code ec;
  std::filesystem::remove_all(temp_dir_, ec);
}

bool BenchContext::matches(std::string_view name) const noexcept {
  if (opts_.filter.empty()) {
    return true;
  }
  return name.find(opts_.filter) != std::string_view::npos;
}

void BenchContext::record(BenchResult result) { results_.push_back(std::move(result)); }

std::filesystem::path data_path(const char* relative) {
  return std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / relative;
}

std::string read_text_file(const std::filesystem::path& p) {
  std::ifstream in(p, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void register_desktop_backends(editor::YACutEditor& editor, bool cpu_only) {
  if (cpu_only) {
    return;
  }
#if defined(_WIN32)
  static_cast<void>(platform::windows::register_windows_backends(editor.backends()));
#elif defined(__APPLE__) && defined(YACUT_HAS_METAL)
  static_cast<void>(platform::apple::register_apple_backends(editor.backends()));
#else
  (void)editor;
#endif
}

std::string active_backends_summary(bool cpu_only) {
  if (cpu_only) {
    return "cpu+ffmpeg";
  }
#if defined(__APPLE__) && defined(YACUT_HAS_METAL)
  return "metal+videotoolbox+audiotoolbox";
#elif defined(_WIN32) && defined(YACUT_HAS_VULKAN)
  return "vulkan+d3d11va+mediafoundation";
#elif defined(YACUT_HAS_VULKAN)
  return "vulkan+ffmpeg";
#else
  return "cpu+ffmpeg";
#endif
}

void print_table(const BenchContext& ctx, const SystemInfo& sys, const MemorySample& end_mem) {
  std::cout << "=== YACut Benchmark (" << sys.os << " " << sys.arch << ", " << sys.cpu;
  if (!sys.gpu.empty()) {
    std::cout << ", GPU: " << sys.gpu;
  }
  std::cout << ", " << sys.compiler << " " << sys.build_type << ", backends: "
            << active_backends_summary(ctx.options().cpu_only)
            << ", OCIO: " << (core::ocio_backend_available() ? "ON" : "OFF") << ") ===\n\n";

  std::cout << std::left << std::setw(42) << "Benchmark" << std::right << std::setw(6) << "Iters"
            << std::setw(11) << "Median(ms)" << std::setw(10) << "P95(ms)" << std::setw(10)
            << "Min(ms)" << "  " << std::setw(18) << "Throughput" << std::setw(9) << "PSS(MB)"
            << std::setw(9) << "RSS(MB)" << std::setw(10) << "VSS(MB)" << std::setw(9) << "GPU(MB)"
            << "\n";
  std::cout << std::string(136, '-') << "\n";

  bool has_playback = false;
  for (const auto& r : ctx.results()) {
    if (r.playback.valid) {
      has_playback = true;
    }
    const double tp = (r.median_ms > 0.0) ? (r.unit_scale * 1000.0 / r.median_ms) : 0.0;
    std::ostringstream tps;
    tps << std::fixed << std::setprecision(1) << tp << " " << r.unit_label;

    std::ostringstream gpu_s;
    if (r.mem_peak.gpu_alloc_mb >= 0.0) {
      gpu_s << std::fixed << std::setprecision(1) << r.mem_peak.gpu_alloc_mb;
    } else {
      gpu_s << "-";
    }

    std::cout << std::left << std::setw(42) << r.name << std::right << std::setw(6) << r.iterations
              << std::setw(11) << std::fixed << std::setprecision(3) << r.median_ms << std::setw(10)
              << r.p95_ms << std::setw(10) << r.min_ms << "  " << std::setw(18) << tps.str()
              << std::setw(9) << std::setprecision(1) << r.mem_peak.pss_mb << std::setw(9)
              << r.mem_peak.rss_mb << std::setw(10) << r.mem_peak.vss_mb << std::setw(9)
              << gpu_s.str() << "\n";
  }

  if (has_playback) {
    std::cout << "\n=== Playback / Scrub Telemetry (Informational) ===\n";
    std::cout << std::left << std::setw(42) << "Benchmark" << std::right << std::setw(10)
              << "Presented" << std::setw(10) << "Expected" << std::setw(9) << "Dropped"
              << std::setw(8) << "Janks" << std::setw(10) << "SevJanks" << std::setw(12)
              << "MaxGap(ms)" << std::setw(11) << "PresFPS" << "\n";
    std::cout << std::string(112, '-') << "\n";
    for (const auto& r : ctx.results()) {
      if (!r.playback.valid) {
        continue;
      }
      const auto& p = r.playback;
      std::cout << std::left << std::setw(42) << r.name << std::right << std::setw(10)
                << p.presented_frames << std::setw(10) << p.expected_frames << std::setw(9)
                << p.dropped_frames << std::setw(8) << p.jank_count << std::setw(10)
                << p.severe_jank_count << std::setw(12) << std::fixed << std::setprecision(2)
                << p.max_frame_gap_ms << std::setw(11) << std::setprecision(1) << p.presented_fps
                << "\n";
    }
  }

  std::cout << "\nProcess Memory Watermark: Peak RSS = " << std::fixed << std::setprecision(1)
            << end_mem.peak_rss_mb << " MB | End PSS/Footprint = " << end_mem.pss_mb
            << " MB | End RSS = " << end_mem.rss_mb << " MB | End VSS = " << end_mem.vss_mb
            << " MB";
  if (end_mem.gpu_alloc_mb >= 0.0) {
    std::cout << " | End GPU Alloc = " << end_mem.gpu_alloc_mb << " MB";
  }
  std::cout << "\n";
}

void print_csv(const BenchContext& ctx) {
  std::cout << "name,category,iterations,median_ms,mean_ms,p95_ms,min_ms,throughput,unit,"
               "vss_peak_mb,rss_peak_mb,pss_peak_mb,pss_after_mb,pss_delta_mb,gpu_peak_mb,"
               "presented_frames,expected_frames,dropped_frames,jank_count,severe_jank_count,"
               "max_frame_gap_ms\n";
  for (const auto& r : ctx.results()) {
    const double tp = (r.median_ms > 0.0) ? (r.unit_scale * 1000.0 / r.median_ms) : 0.0;
    const double pss_delta = r.mem_after.pss_mb - r.mem_before.pss_mb;
    std::cout << r.name << "," << r.category << "," << r.iterations << "," << std::fixed
              << std::setprecision(4) << r.median_ms << "," << r.mean_ms << "," << r.p95_ms << ","
              << r.min_ms << "," << std::setprecision(2) << tp << "," << r.unit_label << ","
              << r.mem_peak.vss_mb << "," << r.mem_peak.rss_mb << "," << r.mem_peak.pss_mb << ","
              << r.mem_after.pss_mb << "," << pss_delta << "," << r.mem_peak.gpu_alloc_mb << ","
              << r.playback.presented_frames << "," << r.playback.expected_frames << ","
              << r.playback.dropped_frames << "," << r.playback.jank_count << ","
              << r.playback.severe_jank_count << "," << r.playback.max_frame_gap_ms << "\n";
  }
}

void print_json(const BenchContext& ctx, const SystemInfo& sys, const MemorySample& end_mem) {
  std::cout << "{\n";
  std::cout << "  \"schema_version\": 1,\n";
  std::cout << "  \"timestamp_utc\": \"" << utc_iso8601_now() << "\",\n";
#if defined(YACUT_GIT_COMMIT)
  std::cout << "  \"git_commit\": \"" << json_escape(YACUT_GIT_COMMIT) << "\",\n";
#else
  std::cout << "  \"git_commit\": \"unknown\",\n";
#endif
  std::cout << "  \"profile\": \"" << json_escape(ctx.options().profile_name) << "\",\n";
  std::cout << "  \"environment\": {\n";
  std::cout << "    \"os\": \"" << json_escape(sys.os) << "\",\n";
  std::cout << "    \"arch\": \"" << json_escape(sys.arch) << "\",\n";
  std::cout << "    \"cpu\": \"" << json_escape(sys.cpu) << "\",\n";
  std::cout << "    \"gpu\": \"" << json_escape(sys.gpu) << "\",\n";
  std::cout << "    \"total_ram_gb\": " << std::fixed << std::setprecision(1) << sys.total_ram_gb
            << ",\n";
  std::cout << "    \"compiler\": \"" << json_escape(sys.compiler) << "\",\n";
  std::cout << "    \"build_type\": \"" << json_escape(sys.build_type) << "\",\n";
  std::cout << "    \"backends\": \"" << json_escape(active_backends_summary(ctx.options().cpu_only))
            << "\",\n";
  std::cout << "    \"ocio_enabled\": " << (core::ocio_backend_available() ? "true" : "false")
            << ",\n";
  std::cout << "    \"cpu_only\": " << (ctx.options().cpu_only ? "true" : "false") << "\n";
  std::cout << "  },\n";
  std::cout << "  \"process_memory\": {\n";
  std::cout << "    \"peak_rss_mb\": " << std::fixed << std::setprecision(2) << end_mem.peak_rss_mb
            << ",\n";
  std::cout << "    \"end_vss_mb\": " << end_mem.vss_mb << ",\n";
  std::cout << "    \"end_rss_mb\": " << end_mem.rss_mb << ",\n";
  std::cout << "    \"end_pss_mb\": " << end_mem.pss_mb << ",\n";
  if (end_mem.gpu_alloc_mb >= 0.0) {
    std::cout << "    \"end_gpu_alloc_mb\": " << end_mem.gpu_alloc_mb << "\n";
  } else {
    std::cout << "    \"end_gpu_alloc_mb\": null\n";
  }
  std::cout << "  },\n";
  std::cout << "  \"benchmarks\": [\n";
  const auto& res = ctx.results();
  for (std::size_t i = 0; i < res.size(); ++i) {
    const auto& r = res[i];
    const double tp = (r.median_ms > 0.0) ? (r.unit_scale * 1000.0 / r.median_ms) : 0.0;
    const double pss_delta = r.mem_after.pss_mb - r.mem_before.pss_mb;
    std::cout << "    {\n";
    std::cout << "      \"name\": \"" << json_escape(r.name) << "\",\n";
    std::cout << "      \"category\": \"" << json_escape(r.category) << "\",\n";
    std::cout << "      \"iterations\": " << r.iterations << ",\n";
    std::cout << "      \"median_ms\": " << std::fixed << std::setprecision(4) << r.median_ms
              << ",\n";
    std::cout << "      \"mean_ms\": " << r.mean_ms << ",\n";
    std::cout << "      \"p95_ms\": " << r.p95_ms << ",\n";
    std::cout << "      \"min_ms\": " << r.min_ms << ",\n";
    std::cout << "      \"throughput\": " << std::setprecision(2) << tp << ",\n";
    std::cout << "      \"unit\": \"" << json_escape(r.unit_label) << "\",\n";
    std::cout << "      \"memory\": {\n";
    std::cout << "        \"vss_peak_mb\": " << r.mem_peak.vss_mb << ",\n";
    std::cout << "        \"rss_peak_mb\": " << r.mem_peak.rss_mb << ",\n";
    std::cout << "        \"pss_peak_mb\": " << r.mem_peak.pss_mb << ",\n";
    std::cout << "        \"pss_before_mb\": " << r.mem_before.pss_mb << ",\n";
    std::cout << "        \"pss_after_mb\": " << r.mem_after.pss_mb << ",\n";
    std::cout << "        \"pss_delta_mb\": " << pss_delta << ",\n";
    if (r.mem_peak.gpu_alloc_mb >= 0.0) {
      std::cout << "        \"gpu_peak_mb\": " << r.mem_peak.gpu_alloc_mb << "\n";
    } else {
      std::cout << "        \"gpu_peak_mb\": null\n";
    }
    std::cout << "      }";
    if (r.playback.valid) {
      std::cout << ",\n      \"playback\": {\n";
      std::cout << "        \"presented_frames\": " << r.playback.presented_frames << ",\n";
      std::cout << "        \"expected_frames\": " << r.playback.expected_frames << ",\n";
      std::cout << "        \"dropped_frames\": " << r.playback.dropped_frames << ",\n";
      std::cout << "        \"jank_count\": " << r.playback.jank_count << ",\n";
      std::cout << "        \"severe_jank_count\": " << r.playback.severe_jank_count << ",\n";
      std::cout << "        \"max_frame_gap_ms\": " << std::setprecision(3)
                << r.playback.max_frame_gap_ms << ",\n";
      std::cout << "        \"presented_fps\": " << std::setprecision(2) << r.playback.presented_fps
                << "\n";
      std::cout << "      }\n";
    } else {
      std::cout << "\n";
    }
    std::cout << "    }" << (i + 1 < res.size() ? "," : "") << "\n";
  }
  std::cout << "  ]\n";
  std::cout << "}\n";
}

}  // namespace yacut::bench
