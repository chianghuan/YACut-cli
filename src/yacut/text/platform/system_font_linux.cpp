// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// Linux 桌面/服务器系统字体定位（运行期按需 dlopen libfontconfig.so.1，仅在 Linux 构建目标编译）。

#include "yacut/text/font_registry_internal.hpp"

#include <dlfcn.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "yacut/core/platform/atomic_file.hpp"

namespace yacut::text::detail {
namespace {

struct FcConfig;
struct FcPattern;
struct FcCharSet;

struct FcFontSet {
  int nfont;
  int sfont;
  FcPattern** fonts;
};

struct FcApi {
  void* handle = nullptr;
  FcConfig* (*init_load)() = nullptr;
  FcPattern* (*pattern_create)() = nullptr;
  void (*pattern_destroy)(FcPattern*) = nullptr;
  int (*pattern_add_string)(FcPattern*, const char*, const unsigned char*) = nullptr;
  int (*pattern_add_integer)(FcPattern*, const char*, int) = nullptr;
  int (*pattern_add_charset)(FcPattern*, const char*, const FcCharSet*) = nullptr;
  int (*pattern_get_string)(const FcPattern*, const char*, int, unsigned char**) = nullptr;
  int (*pattern_get_integer)(const FcPattern*, const char*, int, int*) = nullptr;
  int (*pattern_get_charset)(const FcPattern*, const char*, int, FcCharSet**) = nullptr;
  FcCharSet* (*charset_create)() = nullptr;
  void (*charset_destroy)(FcCharSet*) = nullptr;
  int (*charset_add_char)(FcCharSet*, std::uint32_t) = nullptr;
  int (*charset_has_char)(const FcCharSet*, std::uint32_t) = nullptr;
  int (*config_substitute)(FcConfig*, FcPattern*, int) = nullptr;
  void (*default_substitute)(FcPattern*) = nullptr;
  FcPattern* (*font_match)(FcConfig*, FcPattern*, int*) = nullptr;
  FcFontSet* (*font_sort)(FcConfig*, FcPattern*, int, FcCharSet**, int*) = nullptr;
  void (*fontset_destroy)(FcFontSet*) = nullptr;
  FcConfig* config = nullptr;
  bool ready = false;
};

const FcApi& get_fc_api() {
  static const FcApi kApi = []() -> FcApi {
    FcApi api;
    api.handle = dlopen("libfontconfig.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (api.handle == nullptr) return api;
    auto sym = [&](const char* name) -> void* { return dlsym(api.handle, name); };
    api.init_load = reinterpret_cast<decltype(api.init_load)>(sym("FcInitLoadConfigAndFonts"));
    api.pattern_create = reinterpret_cast<decltype(api.pattern_create)>(sym("FcPatternCreate"));
    api.pattern_destroy = reinterpret_cast<decltype(api.pattern_destroy)>(sym("FcPatternDestroy"));
    api.pattern_add_string =
        reinterpret_cast<decltype(api.pattern_add_string)>(sym("FcPatternAddString"));
    api.pattern_add_integer =
        reinterpret_cast<decltype(api.pattern_add_integer)>(sym("FcPatternAddInteger"));
    api.pattern_add_charset =
        reinterpret_cast<decltype(api.pattern_add_charset)>(sym("FcPatternAddCharSet"));
    api.pattern_get_string =
        reinterpret_cast<decltype(api.pattern_get_string)>(sym("FcPatternGetString"));
    api.pattern_get_integer =
        reinterpret_cast<decltype(api.pattern_get_integer)>(sym("FcPatternGetInteger"));
    api.pattern_get_charset =
        reinterpret_cast<decltype(api.pattern_get_charset)>(sym("FcPatternGetCharSet"));
    api.charset_create = reinterpret_cast<decltype(api.charset_create)>(sym("FcCharSetCreate"));
    api.charset_destroy = reinterpret_cast<decltype(api.charset_destroy)>(sym("FcCharSetDestroy"));
    api.charset_add_char =
        reinterpret_cast<decltype(api.charset_add_char)>(sym("FcCharSetAddChar"));
    api.charset_has_char =
        reinterpret_cast<decltype(api.charset_has_char)>(sym("FcCharSetHasChar"));
    api.config_substitute =
        reinterpret_cast<decltype(api.config_substitute)>(sym("FcConfigSubstitute"));
    api.default_substitute =
        reinterpret_cast<decltype(api.default_substitute)>(sym("FcDefaultSubstitute"));
    api.font_match = reinterpret_cast<decltype(api.font_match)>(sym("FcFontMatch"));
    api.font_sort = reinterpret_cast<decltype(api.font_sort)>(sym("FcFontSort"));
    api.fontset_destroy = reinterpret_cast<decltype(api.fontset_destroy)>(sym("FcFontSetDestroy"));
    if (api.init_load && api.pattern_create && api.pattern_destroy && api.pattern_add_string &&
        api.pattern_add_charset && api.pattern_get_string && api.pattern_get_integer &&
        api.pattern_get_charset && api.charset_create && api.charset_destroy &&
        api.charset_add_char && api.charset_has_char && api.config_substitute &&
        api.default_substitute && api.font_match && api.font_sort && api.fontset_destroy) {
      api.config = api.init_load();
      api.ready = (api.config != nullptr);
    }
    return api;
  }();
  return kApi;
}

}  // namespace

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
  std::array<char, 4096> link_buf{};
  const ssize_t n = readlink("/proc/self/exe", link_buf.data(), link_buf.size() - 1U);
  if (n > 0) {
    dirs.push_back(
        core::utf8_to_path(std::string_view(link_buf.data(), static_cast<std::size_t>(n)))
            .parent_path());
  }
  return dirs;
}

std::vector<std::filesystem::path> platform_os_font_root_dirs() {
  std::vector<std::filesystem::path> dirs;
  if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
    const auto home_path = core::utf8_to_path(home);
    dirs.push_back(home_path / ".local" / "share" / "fonts");
    dirs.push_back(home_path / ".fonts");
  }
  dirs.emplace_back("/usr/local/share/fonts");
  dirs.emplace_back("/usr/share/fonts");
  return dirs;
}

std::optional<SystemFontMatch> platform_locate_system_font_for_family(std::string_view family,
                                                                      std::uint16_t /*weight*/,
                                                                      bool italic) {
  const FcApi& fc = get_fc_api();
  if (!fc.ready) return std::nullopt;
  FcPattern* pat = fc.pattern_create();
  if (pat == nullptr) return std::nullopt;
  const std::string fam_str(family);
  fc.pattern_add_string(pat, "family", reinterpret_cast<const unsigned char*>(fam_str.c_str()));
  if (fc.pattern_add_integer != nullptr && italic) {
    fc.pattern_add_integer(pat, "slant", 100);
  }
  fc.config_substitute(fc.config, pat, 0);
  fc.default_substitute(pat);
  int res = 0;
  FcPattern* matched = fc.font_match(fc.config, pat, &res);
  fc.pattern_destroy(pat);
  if (matched == nullptr) return std::nullopt;

  std::optional<SystemFontMatch> out;
  const std::string target_low = ascii_lower(family);
  bool family_matched = false;
  for (int idx = 0;; ++idx) {
    unsigned char* m_fam = nullptr;
    if (fc.pattern_get_string(matched, "family", idx, &m_fam) != 0 || m_fam == nullptr) break;
    if (ascii_lower(reinterpret_cast<const char*>(m_fam)) == target_low) {
      family_matched = true;
      break;
    }
  }
  unsigned char* file_u8 = nullptr;
  if (family_matched && fc.pattern_get_string(matched, "file", 0, &file_u8) == 0 &&
      file_u8 != nullptr) {
    int face_idx = 0;
    static_cast<void>(fc.pattern_get_integer(matched, "index", 0, &face_idx));
    std::string file_path(reinterpret_cast<const char*>(file_u8));
    if (!is_ignored_fallback_font(file_path)) {
      out = SystemFontMatch{std::move(file_path), static_cast<std::uint32_t>(std::max(0, face_idx)),
                            {}, fam_str};
    }
  }
  fc.pattern_destroy(matched);
  return out;
}

std::optional<SystemFontMatch> platform_locate_system_font_for_cluster(
    std::u32string_view cluster, std::uint16_t /*weight*/, bool /*italic*/) {
  const FcApi& fc = get_fc_api();
  if (!fc.ready || cluster.empty()) return std::nullopt;
  const char32_t primary_cp = cluster.front();
  FcPattern* pat = fc.pattern_create();
  FcCharSet* cs = fc.charset_create();
  if (pat == nullptr || cs == nullptr) {
    if (pat != nullptr) fc.pattern_destroy(pat);
    if (cs != nullptr) fc.charset_destroy(cs);
    return std::nullopt;
  }
  fc.charset_add_char(cs, static_cast<std::uint32_t>(primary_cp));
  fc.pattern_add_charset(pat, "charset", cs);
  fc.charset_destroy(cs);
  fc.config_substitute(fc.config, pat, 0);
  fc.default_substitute(pat);

  int res = 0;
  FcFontSet* fset = fc.font_sort(fc.config, pat, 1, nullptr, &res);
  fc.pattern_destroy(pat);
  if (fset == nullptr) return std::nullopt;

  std::optional<SystemFontMatch> out;
  for (int i = 0; i < fset->nfont; ++i) {
    FcPattern* item = fset->fonts[i];
    if (item == nullptr) continue;
    FcCharSet* item_cs = nullptr;
    if (fc.pattern_get_charset(item, "charset", 0, &item_cs) != 0 || item_cs == nullptr ||
        fc.charset_has_char(item_cs, static_cast<std::uint32_t>(primary_cp)) == 0) {
      continue;
    }
    unsigned char* file_u8 = nullptr;
    if (fc.pattern_get_string(item, "file", 0, &file_u8) != 0 || file_u8 == nullptr) continue;
    std::string file_path(reinterpret_cast<const char*>(file_u8));
    if (is_ignored_fallback_font(file_path)) continue;
    int face_idx = 0;
    static_cast<void>(fc.pattern_get_integer(item, "index", 0, &face_idx));
    out = SystemFontMatch{std::move(file_path), static_cast<std::uint32_t>(std::max(0, face_idx)),
                          {}, {}};
    break;
  }
  fc.fontset_destroy(fset);
  return out;
}

}  // namespace yacut::text::detail
