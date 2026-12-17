// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 跨平台进程内存水位与硬件元信息采集（零第三方依赖）：
// - VSS：虚拟地址空间大小（macOS virtual_size / Linux VmSize / Windows PagefileUsage）
// - RSS：常驻物理内存（macOS resident_size / Linux VmRSS / Windows WorkingSetSize）
// - PSS/Footprint：真实物理足迹（macOS phys_footprint / Linux smaps_rollup Pss / Windows PrivateUsage）
// - Peak RSS：进程历史峰值常驻内存
// - GPU Allocated：macOS Metal device.currentAllocatedSize（其余平台为 -1）

#include <string>

namespace yacut::bench {

struct MemorySample {
  double vss_mb = 0.0;
  double rss_mb = 0.0;
  double pss_mb = 0.0;
  double peak_rss_mb = 0.0;
  double gpu_alloc_mb = -1.0;

  void take_max(const MemorySample& other) noexcept {
    if (other.vss_mb > vss_mb) vss_mb = other.vss_mb;
    if (other.rss_mb > rss_mb) rss_mb = other.rss_mb;
    if (other.pss_mb > pss_mb) pss_mb = other.pss_mb;
    if (other.peak_rss_mb > peak_rss_mb) peak_rss_mb = other.peak_rss_mb;
    if (other.gpu_alloc_mb > gpu_alloc_mb) gpu_alloc_mb = other.gpu_alloc_mb;
  }
};

struct SystemInfo {
  std::string os;
  std::string arch;
  std::string cpu;
  std::string gpu;
  std::string compiler;
  std::string build_type;
  double total_ram_gb = 0.0;
};

MemorySample sample_memory() noexcept;
SystemInfo detect_system_info();

#if defined(__APPLE__) && defined(YACUT_HAS_METAL)
double sample_apple_metal_gpu_alloc_mb() noexcept;
std::string detect_apple_metal_gpu_name();
#endif

}  // namespace yacut::bench
