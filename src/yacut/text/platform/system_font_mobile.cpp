// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// Android / HarmonyOS (OHOS) / 其余嵌入式 POSIX 系统字体目录锚点（仅在对应构建目标编译）。

#include "yacut/text/font_registry_internal.hpp"

#include <dlfcn.h>

#include <filesystem>
#include <optional>
#include <string_view>
#include <vector>

#include "yacut/core/platform/atomic_file.hpp"

namespace yacut::text::detail {

std::vector<std::filesystem::path> platform_module_anchor_dirs() {
  std::vector<std::filesystem::path> dirs;
  Dl_info dl_info{};
  if (dladdr(reinterpret_cast<const void*>(&platform_module_anchor_dirs), &dl_info) != 0 &&
      dl_info.dli_fname != nullptr && dl_info.dli_fname[0] != '\0') {
    std::error_code ec;
    const auto raw = core::utf8_to_path(dl_info.dli_fname);
    const auto canon = std::filesystem::weakly_canonical(raw, ec);
    dirs.push_back((ec ? raw : canon).parent_path());
  }
  return dirs;
}

std::vector<std::filesystem::path> platform_os_font_root_dirs() {
  return {
      "/system/fonts",
      "/product/fonts",
      "/usr/share/fonts",
  };
}

std::optional<SystemFontMatch> platform_locate_system_font_for_family(std::string_view /*family*/,
                                                                      std::uint16_t /*weight*/,
                                                                      bool /*italic*/) {
  return std::nullopt;
}

std::optional<SystemFontMatch> platform_locate_system_font_for_cluster(
    std::u32string_view /*cluster*/, std::uint16_t /*weight*/, bool /*italic*/) {
  return std::nullopt;
}

}  // namespace yacut::text::detail
