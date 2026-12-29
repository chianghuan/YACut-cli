// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// Windows 原生系统字体定位（DirectWrite IDWriteFontFallback，仅在 WIN32 构建目标编译）。
// 不依赖 <wrl/client.h>，兼容 MSVC 与 MSYS2 UCRT64 MinGW-w64 (-Werror)。

#include "yacut/text/font_registry_internal.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dwrite_2.h>

#include <algorithm>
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
struct LocalComPtr {
  T* ptr = nullptr;
  LocalComPtr() noexcept = default;
  ~LocalComPtr() { reset(); }
  LocalComPtr(const LocalComPtr&) = delete;
  LocalComPtr& operator=(const LocalComPtr&) = delete;
  LocalComPtr(LocalComPtr&& o) noexcept : ptr(std::exchange(o.ptr, nullptr)) {}
  LocalComPtr& operator=(LocalComPtr&& o) noexcept {
    if (this != &o) {
      reset();
      ptr = std::exchange(o.ptr, nullptr);
    }
    return *this;
  }
  void reset(T* next = nullptr) noexcept {
    if (ptr != nullptr) ptr->Release();
    ptr = next;
  }
  T** put() noexcept {
    reset();
    return &ptr;
  }
  T* get() const noexcept { return ptr; }
  T* operator->() const noexcept { return ptr; }
  explicit operator bool() const noexcept { return ptr != nullptr; }
};

std::wstring utf8_to_wide(std::string_view utf8) {
  if (utf8.empty()) return {};
  const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                                    nullptr, 0);
  if (n <= 0) return {};
  std::wstring out(static_cast<std::size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), n);
  return out;
}

IDWriteFactory2* get_dwrite_factory2() {
  static LocalComPtr<IDWriteFactory2> factory = []() -> LocalComPtr<IDWriteFactory2> {
    LocalComPtr<IDWriteFactory2> f;
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory2),
                        reinterpret_cast<IUnknown**>(f.put()));
    return f;
  }();
  return factory.get();
}

std::optional<SystemFontMatch> extract_dwrite_font_match(IDWriteFont* font) {
  if (font == nullptr) return std::nullopt;
  LocalComPtr<IDWriteFontFace> face;
  if (FAILED(font->CreateFontFace(face.put())) || !face) return std::nullopt;
  UINT32 num_files = 0;
  if (FAILED(face->GetFiles(&num_files, nullptr)) || num_files == 0U) return std::nullopt;
  std::vector<LocalComPtr<IDWriteFontFile>> files(num_files);
  std::vector<IDWriteFontFile*> raw_files(num_files, nullptr);
  if (FAILED(face->GetFiles(&num_files, raw_files.data()))) return std::nullopt;
  for (UINT32 i = 0; i < num_files; ++i) files[i].reset(raw_files[i]);

  const void* ref_key = nullptr;
  UINT32 ref_key_size = 0;
  if (FAILED(files[0]->GetReferenceKey(&ref_key, &ref_key_size))) return std::nullopt;
  LocalComPtr<IDWriteFontFileLoader> loader;
  if (FAILED(files[0]->GetLoader(loader.put())) || !loader) return std::nullopt;
  LocalComPtr<IDWriteLocalFontFileLoader> local_loader;
  if (FAILED(loader->QueryInterface(__uuidof(IDWriteLocalFontFileLoader),
                                    reinterpret_cast<void**>(local_loader.put()))) ||
      !local_loader) {
    return std::nullopt;
  }

  UINT32 path_len = 0;
  if (FAILED(local_loader->GetFilePathLengthFromKey(ref_key, ref_key_size, &path_len)) ||
      path_len == 0U) {
    return std::nullopt;
  }
  std::wstring wpath(static_cast<std::size_t>(path_len) + 1U, L'\0');
  if (FAILED(local_loader->GetFilePathFromKey(ref_key, ref_key_size, wpath.data(),
                                              path_len + 1U))) {
    return std::nullopt;
  }
  wpath.resize(path_len);
  const std::string utf8_path = core::path_to_utf8(std::filesystem::path(wpath));
  if (is_ignored_fallback_font(utf8_path)) return std::nullopt;
  return SystemFontMatch{utf8_path, face->GetIndex(), {}, {}};
}

#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnon-virtual-dtor"
#endif
class StackTextAnalysisSource final : public IDWriteTextAnalysisSource {
 public:
  StackTextAnalysisSource(const wchar_t* text, UINT32 len) noexcept : text_(text), len_(len) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** obj) override {
    if (obj == nullptr) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWriteTextAnalysisSource)) {
      *obj = static_cast<IDWriteTextAnalysisSource*>(this);
      return S_OK;
    }
    *obj = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
  ULONG STDMETHODCALLTYPE Release() override { return 1; }

  HRESULT STDMETHODCALLTYPE GetTextAtPosition(UINT32 pos, const wchar_t** str,
                                              UINT32* len) override {
    if (pos >= len_) {
      *str = nullptr;
      *len = 0;
    } else {
      *str = text_ + pos;
      *len = len_ - pos;
    }
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetTextBeforePosition(UINT32 pos, const wchar_t** str,
                                                  UINT32* len) override {
    if (pos == 0 || pos > len_) {
      *str = nullptr;
      *len = 0;
    } else {
      *str = text_;
      *len = pos;
    }
    return S_OK;
  }
  DWRITE_READING_DIRECTION STDMETHODCALLTYPE GetParagraphReadingDirection() override {
    return DWRITE_READING_DIRECTION_LEFT_TO_RIGHT;
  }
  HRESULT STDMETHODCALLTYPE GetLocaleName(UINT32 pos, UINT32* len,
                                          const wchar_t** locale) override {
    *len = (pos < len_) ? (len_ - pos) : 0U;
    *locale = L"";
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetNumberSubstitution(UINT32 pos, UINT32* len,
                                                  IDWriteNumberSubstitution** sub) override {
    *len = (pos < len_) ? (len_ - pos) : 0U;
    *sub = nullptr;
    return S_OK;
  }

 private:
  const wchar_t* text_ = nullptr;
  UINT32 len_ = 0;
};
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

}  // namespace

std::vector<std::filesystem::path> platform_module_anchor_dirs() {
  std::vector<std::filesystem::path> dirs;
  auto add_win_mod = [&](HMODULE mod) {
    std::wstring buf(MAX_PATH, L'\0');
    DWORD len = GetModuleFileNameW(mod, buf.data(), static_cast<DWORD>(buf.size()));
    if (len >= buf.size()) {
      buf.resize(32768U, L'\0');
      len = GetModuleFileNameW(mod, buf.data(), static_cast<DWORD>(buf.size()));
    }
    if (len > 0 && len < buf.size()) {
      buf.resize(len);
      dirs.push_back(std::filesystem::path(buf).parent_path());
    }
  };
  HMODULE self_mod = nullptr;
  if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                             GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCWSTR>(&platform_module_anchor_dirs), &self_mod)) {
    add_win_mod(self_mod);
  }
  add_win_mod(nullptr);
  return dirs;
}

std::vector<std::filesystem::path> platform_os_font_root_dirs() {
  std::vector<std::filesystem::path> dirs = {"C:/Windows/Fonts"};
  if (const char* local_app = std::getenv("LOCALAPPDATA");
      local_app != nullptr && *local_app != '\0') {
    dirs.push_back(core::utf8_to_path(local_app) / "Microsoft" / "Windows" / "Fonts");
  }
  return dirs;
}

std::optional<SystemFontMatch> platform_locate_system_font_for_family(std::string_view family,
                                                                      std::uint16_t weight,
                                                                      bool italic) {
  IDWriteFactory2* factory = get_dwrite_factory2();
  if (factory == nullptr) return std::nullopt;
  LocalComPtr<IDWriteFontCollection> col;
  if (FAILED(factory->GetSystemFontCollection(col.put(), FALSE)) || !col) return std::nullopt;
  const std::wstring wfam = utf8_to_wide(family);
  UINT32 idx = 0;
  BOOL exists = FALSE;
  if (FAILED(col->FindFamilyName(wfam.c_str(), &idx, &exists)) || !exists) return std::nullopt;
  LocalComPtr<IDWriteFontFamily> fam_obj;
  if (FAILED(col->GetFontFamily(idx, fam_obj.put())) || !fam_obj) return std::nullopt;
  const auto dw_weight = static_cast<DWRITE_FONT_WEIGHT>(std::clamp<int>(weight, 100, 950));
  const DWRITE_FONT_STYLE dw_style = italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL;
  LocalComPtr<IDWriteFont> matched;
  if (FAILED(fam_obj->GetFirstMatchingFont(dw_weight, DWRITE_FONT_STRETCH_NORMAL, dw_style,
                                           matched.put()))) {
    return std::nullopt;
  }
  return extract_dwrite_font_match(matched.get());
}

std::optional<SystemFontMatch> platform_locate_system_font_for_cluster(
    std::u32string_view cluster, std::uint16_t weight, bool italic) {
  IDWriteFactory2* factory = get_dwrite_factory2();
  if (factory == nullptr) return std::nullopt;
  const std::vector<std::uint16_t> u16 = utf32_to_utf16_no_vs(cluster);
  if (u16.empty()) return std::nullopt;

  LocalComPtr<IDWriteFontFallback> fallback;
  if (FAILED(factory->GetSystemFontFallback(fallback.put())) || !fallback) return std::nullopt;
  LocalComPtr<IDWriteFontCollection> col;
  static_cast<void>(factory->GetSystemFontCollection(col.put(), FALSE));

  StackTextAnalysisSource src(reinterpret_cast<const wchar_t*>(u16.data()),
                              static_cast<UINT32>(u16.size()));
  UINT32 mapped_len = 0;
  FLOAT scale = 1.0F;
  LocalComPtr<IDWriteFont> mapped_font;
  const auto dw_weight = static_cast<DWRITE_FONT_WEIGHT>(std::clamp<int>(weight, 100, 950));
  const DWRITE_FONT_STYLE dw_style = italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL;
  if (FAILED(fallback->MapCharacters(&src, 0, static_cast<UINT32>(u16.size()), col.get(), nullptr,
                                     dw_weight, dw_style, DWRITE_FONT_STRETCH_NORMAL, &mapped_len,
                                     mapped_font.put(), &scale)) ||
      !mapped_font) {
    return std::nullopt;
  }
  return extract_dwrite_font_match(mapped_font.get());
}

}  // namespace yacut::text::detail
