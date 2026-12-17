// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "bench_memory.hpp"

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/task_info.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#elif defined(__linux__)
#include <sys/resource.h>
#include <sys/sysinfo.h>
#endif

namespace yacut::bench {
namespace {

constexpr double kBytesPerMiB = 1024.0 * 1024.0;
constexpr double kBytesPerGiB = 1024.0 * 1024.0 * 1024.0;

#if defined(__linux__)
double parse_proc_kb(const char* path, const char* key) noexcept {
  std::ifstream in(path);
  if (!in.is_open()) {
    return -1.0;
  }
  std::string line;
  const std::string prefix(key);
  while (std::getline(in, line)) {
    if (line.rfind(prefix, 0) == 0) {
      std::istringstream iss(line.substr(prefix.size()));
      double kb = 0.0;
      if (iss >> kb) {
        return kb / 1024.0;
      }
    }
  }
  return -1.0;
}
#endif

std::string detect_compiler() {
  std::ostringstream os;
#if defined(__clang__)
#if defined(__apple_build_version__)
  os << "AppleClang " << __clang_major__ << "." << __clang_minor__ << "." << __clang_patchlevel__;
#else
  os << "Clang " << __clang_major__ << "." << __clang_minor__ << "." << __clang_patchlevel__;
#endif
#elif defined(_MSC_VER)
  os << "MSVC " << _MSC_VER;
#elif defined(__GNUC__)
  os << "GCC " << __GNUC__ << "." << __GNUC_MINOR__ << "." << __GNUC_PATCHLEVEL__;
#else
  os << "Unknown";
#endif
  return os.str();
}

}  // namespace

MemorySample sample_memory() noexcept {
  MemorySample s;
#if defined(__APPLE__)
  task_vm_info_data_t vm_info{};
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vm_info), &count) ==
      KERN_SUCCESS) {
    s.vss_mb = static_cast<double>(vm_info.virtual_size) / kBytesPerMiB;
    s.rss_mb = static_cast<double>(vm_info.resident_size) / kBytesPerMiB;
    s.pss_mb = static_cast<double>(vm_info.phys_footprint) / kBytesPerMiB;
    s.peak_rss_mb = s.rss_mb;
  }
  rusage ru{};
  if (getrusage(RUSAGE_SELF, &ru) == 0) {
    // macOS 上 ru_maxrss 单位为 bytes。
    const double ru_mb = static_cast<double>(ru.ru_maxrss) / kBytesPerMiB;
    if (ru_mb > s.peak_rss_mb) {
      s.peak_rss_mb = ru_mb;
    }
  }
#if defined(YACUT_HAS_METAL)
  s.gpu_alloc_mb = sample_apple_metal_gpu_alloc_mb();
#endif
#elif defined(_WIN32)
  PROCESS_MEMORY_COUNTERS_EX pmc{};
  pmc.cb = sizeof(pmc);
  if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                           sizeof(pmc))) {
    s.rss_mb = static_cast<double>(pmc.WorkingSetSize) / kBytesPerMiB;
    s.peak_rss_mb = static_cast<double>(pmc.PeakWorkingSetSize) / kBytesPerMiB;
    // Windows PrivateUsage 为私有提交内存（最贴近无共享库重复计入的 PSS/Footprint 语义）。
    s.pss_mb = static_cast<double>(pmc.PrivateUsage) / kBytesPerMiB;
    s.vss_mb = static_cast<double>(pmc.PagefileUsage) / kBytesPerMiB;
  }
  MEMORYSTATUSEX mst{};
  mst.dwLength = sizeof(mst);
  if (GlobalMemoryStatusEx(&mst) && mst.ullTotalVirtual >= mst.ullAvailVirtual) {
    s.vss_mb = static_cast<double>(mst.ullTotalVirtual - mst.ullAvailVirtual) / kBytesPerMiB;
  }
#elif defined(__linux__)
  const double vss = parse_proc_kb("/proc/self/status", "VmSize:");
  const double rss = parse_proc_kb("/proc/self/status", "VmRSS:");
  const double hwm = parse_proc_kb("/proc/self/status", "VmHWM:");
  const double pss = parse_proc_kb("/proc/self/smaps_rollup", "Pss:");
  if (vss >= 0.0) s.vss_mb = vss;
  if (rss >= 0.0) s.rss_mb = rss;
  if (hwm >= 0.0) s.peak_rss_mb = hwm;
  s.pss_mb = (pss >= 0.0) ? pss : s.rss_mb;
#endif
  return s;
}

SystemInfo detect_system_info() {
  SystemInfo info;
  info.compiler = detect_compiler();
#if defined(NDEBUG)
  info.build_type = "Release";
#else
  info.build_type = "Debug";
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
  info.arch = "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
  info.arch = "x64";
#else
  info.arch = "unknown";
#endif

#if defined(__APPLE__)
  info.os = "macOS";
  char buf[256] = {};
  std::size_t len = sizeof(buf);
  if (sysctlbyname("machdep.cpu.brand_string", buf, &len, nullptr, 0) == 0 && len > 0) {
    info.cpu = std::string(buf);
  }
  std::uint64_t mem_bytes = 0;
  len = sizeof(mem_bytes);
  if (sysctlbyname("hw.memsize", &mem_bytes, &len, nullptr, 0) == 0) {
    info.total_ram_gb = static_cast<double>(mem_bytes) / kBytesPerGiB;
  }
#if defined(YACUT_HAS_METAL)
  info.gpu = detect_apple_metal_gpu_name();
#endif
#elif defined(_WIN32)
  info.os = "Windows";
  MEMORYSTATUSEX mst{};
  mst.dwLength = sizeof(mst);
  if (GlobalMemoryStatusEx(&mst)) {
    info.total_ram_gb = static_cast<double>(mst.ullTotalPhys) / kBytesPerGiB;
  }
  HKEY hkey = nullptr;
  if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", 0,
                    KEY_READ, &hkey) == ERROR_SUCCESS) {
    char cpu_buf[256] = {};
    DWORD sz = sizeof(cpu_buf);
    if (RegQueryValueExA(hkey, "ProcessorNameString", nullptr, nullptr,
                         reinterpret_cast<LPBYTE>(cpu_buf), &sz) == ERROR_SUCCESS) {
      info.cpu = std::string(cpu_buf);
    }
    RegCloseKey(hkey);
  }
#elif defined(__linux__)
  info.os = "Linux";
  struct sysinfo si{};
  if (sysinfo(&si) == 0) {
    info.total_ram_gb =
        static_cast<double>(si.totalram) * static_cast<double>(si.mem_unit) / kBytesPerGiB;
  }
  std::ifstream cpuin("/proc/cpuinfo");
  std::string line;
  while (std::getline(cpuin, line)) {
    if (line.rfind("model name", 0) == 0) {
      const auto pos = line.find(':');
      if (pos != std::string::npos) {
        info.cpu = line.substr(pos + 2);
        break;
      }
    }
  }
#else
  info.os = "Unknown";
#endif
  return info;
}

}  // namespace yacut::bench
