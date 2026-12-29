// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// Apple (macOS / iOS) 原生系统字体定位（CoreText + CoreFoundation，仅在 APPLE 构建目标编译）。

#include "yacut/text/font_registry_internal.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreText/CoreText.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>

#include <array>
#include <cmath>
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

template <typename T>
class CfRef {
 public:
  explicit CfRef(T ref = nullptr) noexcept : ref_(ref) {}
  ~CfRef() {
    if (ref_ != nullptr) CFRelease(ref_);
  }
  CfRef(const CfRef&) = delete;
  CfRef& operator=(const CfRef&) = delete;
  CfRef(CfRef&& o) noexcept : ref_(std::exchange(o.ref_, nullptr)) {}
  CfRef& operator=(CfRef&& o) noexcept {
    if (this != &o) {
      if (ref_ != nullptr) CFRelease(ref_);
      ref_ = std::exchange(o.ref_, nullptr);
    }
    return *this;
  }
  T get() const noexcept { return ref_; }
  explicit operator bool() const noexcept { return ref_ != nullptr; }

 private:
  T ref_ = nullptr;
};

std::string cfstring_to_utf8(CFStringRef s) {
  if (s == nullptr) return {};
  if (const char* fast = CFStringGetCStringPtr(s, kCFStringEncodingUTF8); fast != nullptr) {
    return std::string(fast);
  }
  const CFIndex max_bytes =
      CFStringGetMaximumSizeForEncoding(CFStringGetLength(s), kCFStringEncodingUTF8) + 1;
  if (max_bytes <= 1) return {};
  std::string buf(static_cast<std::size_t>(max_bytes), '\0');
  if (!CFStringGetCString(s, buf.data(), max_bytes, kCFStringEncodingUTF8)) {
    return {};
  }
  buf.resize(std::char_traits<char>::length(buf.c_str()));
  return buf;
}

std::optional<SystemFontMatch> extract_ct_font_match(CTFontRef ct_font) {
  if (ct_font == nullptr) return std::nullopt;
  const CfRef<CFTypeRef> url_attr(CTFontCopyAttribute(ct_font, kCTFontURLAttribute));
  if (!url_attr || CFGetTypeID(url_attr.get()) != CFURLGetTypeID()) {
    return std::nullopt;
  }
  std::array<UInt8, 4096> path_buf{};
  if (!CFURLGetFileSystemRepresentation(static_cast<CFURLRef>(url_attr.get()), true,
                                        path_buf.data(),
                                        static_cast<CFIndex>(path_buf.size()))) {
    return std::nullopt;
  }
  std::string file_path(reinterpret_cast<const char*>(path_buf.data()));
  const CfRef<CFStringRef> ps_ref(CTFontCopyPostScriptName(ct_font));
  const CfRef<CFStringRef> fam_ref(CTFontCopyFamilyName(ct_font));
  std::string ps_name = cfstring_to_utf8(ps_ref.get());
  std::string fam_name = cfstring_to_utf8(fam_ref.get());

  if (is_ignored_fallback_font(file_path, fam_name, ps_name)) {
    return std::nullopt;
  }
  std::error_code ec;
  if (!std::filesystem::is_regular_file(core::utf8_to_path(file_path), ec) || ec) {
    return std::nullopt;
  }
  return SystemFontMatch{std::move(file_path), 0U, std::move(ps_name), std::move(fam_name)};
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
  std::uint32_t exe_sz = 0;
  static_cast<void>(_NSGetExecutablePath(nullptr, &exe_sz));
  if (exe_sz > 0U) {
    std::string exe_buf(exe_sz + 1U, '\0');
    if (_NSGetExecutablePath(exe_buf.data(), &exe_sz) == 0) {
      std::error_code ec;
      const auto raw = core::utf8_to_path(exe_buf.c_str());
      const auto canon = std::filesystem::weakly_canonical(raw, ec);
      dirs.push_back((ec ? raw : canon).parent_path());
    }
  }
  return dirs;
}

std::vector<std::filesystem::path> platform_os_font_root_dirs() {
  std::vector<std::filesystem::path> dirs = {
      "/System/Library/Fonts",
      "/System/Library/Fonts/Supplemental",
      "/Library/Fonts",
  };
  if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
    dirs.push_back(core::utf8_to_path(home) / "Library" / "Fonts");
  }
  return dirs;
}

std::optional<SystemFontMatch> platform_locate_system_font_for_family(std::string_view family,
                                                                      std::uint16_t weight,
                                                                      bool italic) {
  const CfRef<CFStringRef> cf_fam(CFStringCreateWithBytes(
      kCFAllocatorDefault, reinterpret_cast<const UInt8*>(family.data()),
      static_cast<CFIndex>(family.size()), kCFStringEncodingUTF8, false));
  if (!cf_fam) return std::nullopt;

  const void* keys[] = {kCTFontFamilyNameAttribute};
  const void* vals[] = {cf_fam.get()};
  const CfRef<CFDictionaryRef> attrs(CFDictionaryCreate(
      kCFAllocatorDefault, keys, vals, 1, &kCFTypeDictionaryKeyCallBacks,
      &kCFTypeDictionaryValueCallBacks));
  if (!attrs) return std::nullopt;

  const CfRef<CTFontDescriptorRef> query(CTFontDescriptorCreateWithAttributes(attrs.get()));
  const CfRef<CFSetRef> mandatory(
      CFSetCreate(kCFAllocatorDefault, keys, 1, &kCFTypeSetCallBacks));
  if (!query || !mandatory) return std::nullopt;

  const CfRef<CFArrayRef> matches(
      CTFontDescriptorCreateMatchingFontDescriptors(query.get(), mandatory.get()));
  if (!matches || CFArrayGetCount(matches.get()) == 0) return std::nullopt;

  const double target_ct_weight = (static_cast<double>(weight) - 400.0) / 500.0;
  CTFontDescriptorRef best_desc = nullptr;
  double best_score = 1e9;
  const CFIndex count = CFArrayGetCount(matches.get());
  for (CFIndex i = 0; i < count; ++i) {
    const auto* desc =
        static_cast<CTFontDescriptorRef>(CFArrayGetValueAtIndex(matches.get(), i));
    if (desc == nullptr) continue;
    double ct_w = 0.0;
    bool is_ital = false;
    const CfRef<CFTypeRef> traits(CTFontDescriptorCopyAttribute(desc, kCTFontTraitsAttribute));
    if (traits && CFGetTypeID(traits.get()) == CFDictionaryGetTypeID()) {
      const auto* dict = static_cast<CFDictionaryRef>(traits.get());
      if (const auto* w_num =
              static_cast<CFNumberRef>(CFDictionaryGetValue(dict, kCTFontWeightTrait));
          w_num != nullptr) {
        static_cast<void>(CFNumberGetValue(w_num, kCFNumberDoubleType, &ct_w));
      }
      if (const auto* sym_num =
              static_cast<CFNumberRef>(CFDictionaryGetValue(dict, kCTFontSymbolicTrait));
          sym_num != nullptr) {
        std::int32_t sym = 0;
        static_cast<void>(CFNumberGetValue(sym_num, kCFNumberSInt32Type, &sym));
        is_ital = (static_cast<CTFontSymbolicTraits>(sym) & kCTFontTraitItalic) != 0U;
      }
    }
    const double score = std::fabs(ct_w - target_ct_weight) + (is_ital == italic ? 0.0 : 0.6);
    if (score < best_score) {
      best_score = score;
      best_desc = desc;
    }
  }
  if (best_desc == nullptr) return std::nullopt;
  const CfRef<CTFontRef> ct_font(CTFontCreateWithFontDescriptor(best_desc, 16.0, nullptr));
  return extract_ct_font_match(ct_font.get());
}

std::optional<SystemFontMatch> platform_locate_system_font_for_cluster(
    std::u32string_view cluster, std::uint16_t /*weight*/, bool /*italic*/) {
  const std::vector<std::uint16_t> u16 = utf32_to_utf16_no_vs(cluster);
  if (u16.empty()) return std::nullopt;

  static CTFontRef base_font = []() -> CTFontRef {
    CTFontRef f = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, 16.0, nullptr);
    if (f == nullptr) {
      f = CTFontCreateWithName(CFSTR("Helvetica"), 16.0, nullptr);
    }
    return f;
  }();
  if (base_font == nullptr) return std::nullopt;

  const CfRef<CFStringRef> cf_str(CFStringCreateWithCharacters(
      kCFAllocatorDefault, reinterpret_cast<const UniChar*>(u16.data()),
      static_cast<CFIndex>(u16.size())));
  if (!cf_str) return std::nullopt;

  const CfRef<CTFontRef> matched(CTFontCreateForString(
      base_font, cf_str.get(), CFRangeMake(0, CFStringGetLength(cf_str.get()))));
  return extract_ct_font_match(matched.get());
}

}  // namespace yacut::text::detail
