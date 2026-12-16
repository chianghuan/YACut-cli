// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Windows 平台内部 COM / Media Foundation RAII 工具（仅供 src/yacut/platform/windows/*.cpp 使用）：
// - 消除 mf_audio_decoder / mf_audio_encoder / wic_image_decoder / wic_image_encoder 间 4 份重复实现；
// - 通过 inline 静态成员确保进程内跨编译单元共享唯一 MFStartup / MFShutdown 引用计数。

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <objbase.h>
#include <windows.h>

#include <cstddef>
#include <mutex>

namespace yacut::platform::windows {

template <typename T>
struct ComPtr {
  T* ptr = nullptr;

  ComPtr() noexcept = default;
  ~ComPtr() { reset(); }
  ComPtr(const ComPtr&) = delete;
  ComPtr& operator=(const ComPtr&) = delete;

  ComPtr(ComPtr&& other) noexcept : ptr(other.ptr) { other.ptr = nullptr; }
  ComPtr& operator=(ComPtr&& other) noexcept {
    if (this != &other) {
      reset();
      ptr = other.ptr;
      other.ptr = nullptr;
    }
    return *this;
  }

  void reset(T* next = nullptr) noexcept {
    if (ptr != nullptr) {
      ptr->Release();
    }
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

// 线程级 COM 作用域：复用已初始化 STA/MTA，仅在当前作用域成功初始化时成对 CoUninitialize。
struct ComScope {
  bool should_uninit = false;
  HRESULT hr = E_FAIL;

  ComScope() noexcept {
    hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (hr == S_OK || hr == S_FALSE) {
      should_uninit = true;
    } else if (hr == RPC_E_CHANGED_MODE) {
      hr = S_OK;
    }
  }

  ~ComScope() {
    if (should_uninit) {
      CoUninitialize();
    }
  }

  ComScope(const ComScope&) = delete;
  ComScope& operator=(const ComScope&) = delete;

  bool ok() const noexcept { return SUCCEEDED(hr); }
};

#if defined(MF_VERSION) && defined(MFSTARTUP_LITE)
// 进程级 Media Foundation 引用计数作用域（跨 TU 单一实例）：安全管理 MFStartup / MFShutdown。
class MfRuntimeScope {
 public:
  MfRuntimeScope() noexcept = default;
  ~MfRuntimeScope() { release(); }

  MfRuntimeScope(const MfRuntimeScope&) = delete;
  MfRuntimeScope& operator=(const MfRuntimeScope&) = delete;

  bool acquire() noexcept {
    if (active_) {
      return true;
    }
    std::lock_guard<std::mutex> lock(state_mutex());
    if (ref_count() == 0) {
      const HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
      if (FAILED(hr)) {
        return false;
      }
    }
    ++ref_count();
    active_ = true;
    return true;
  }

  void release() noexcept {
    if (!active_) {
      return;
    }
    std::lock_guard<std::mutex> lock(state_mutex());
    if (ref_count() > 0) {
      --ref_count();
      if (ref_count() == 0) {
        (void)MFShutdown();
      }
    }
    active_ = false;
  }

 private:
  static inline std::mutex& state_mutex() noexcept {
    static std::mutex m;
    return m;
  }

  static inline std::size_t& ref_count() noexcept {
    static std::size_t count = 0;
    return count;
  }

  bool active_ = false;
};
#endif

}  // namespace yacut::platform::windows
