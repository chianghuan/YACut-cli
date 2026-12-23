// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// Anchor translation unit & unified SDK helpers for the aggregated `YACut::yacut` library.

#include "yacut/sdk.hpp"

#include "yacut/config.hpp"
#include "yacut/core/version.hpp"
#include "yacut/export.hpp"

#if defined(YACUT_SDK_HAS_WINDOWS_BACKENDS)
#include "yacut/platform/windows/windows_backends.hpp"
#elif defined(YACUT_SDK_HAS_APPLE_BACKENDS)
#include "yacut/platform/apple/apple_backends.hpp"
#elif defined(YACUT_SDK_HAS_ANDROID_BACKENDS)
#include "yacut/platform/android/android_backends.hpp"
#elif defined(YACUT_SDK_HAS_LINUX_BACKENDS)
#include "yacut/platform/linux/linux_backends.hpp"
#endif

namespace yacut {

YACUT_API const char* sdk_abi_anchor() noexcept { return core::version().data(); }

YACUT_API core::Status register_default_backends(core::BackendRegistry& registry) {
#if defined(YACUT_SDK_HAS_WINDOWS_BACKENDS)
  return platform::windows::register_windows_backends(registry);
#elif defined(YACUT_SDK_HAS_APPLE_BACKENDS)
  return platform::apple::register_apple_backends(registry);
#elif defined(YACUT_SDK_HAS_ANDROID_BACKENDS)
  return platform::android::register_android_backends(registry);
#elif defined(YACUT_SDK_HAS_LINUX_BACKENDS)
  return platform::linux_platform::register_linux_backends(registry);
#else
  static_cast<void>(registry);
  return {};
#endif
}

}  // namespace yacut
