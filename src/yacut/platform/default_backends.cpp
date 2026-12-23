// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// Default platform backend registration entry point shared by YACut::yacut and yacut::cli_core.

#include "yacut/sdk.hpp"

#include "yacut/config.hpp"
#include "yacut/export.hpp"

#if defined(YACUT_SDK_HAS_WINDOWS_BACKENDS)
#include "yacut/platform/windows/windows_backends.hpp"
#elif defined(YACUT_SDK_HAS_APPLE_BACKENDS)
#include "yacut/platform/apple/apple_backends.hpp"
#elif defined(YACUT_SDK_HAS_ANDROID_BACKENDS)
#include "yacut/platform/android/android_backends.hpp"
#elif defined(YACUT_SDK_HAS_OHOS_BACKENDS)
#include "yacut/platform/ohos/ohos_backends.hpp"
#elif defined(YACUT_SDK_HAS_LINUX_BACKENDS)
#include "yacut/platform/linux/linux_backends.hpp"
#endif

namespace yacut {

YACUT_API core::Status register_default_backends(core::BackendRegistry& registry) {
#if defined(YACUT_SDK_HAS_WINDOWS_BACKENDS)
  return platform::windows::register_windows_backends(registry);
#elif defined(YACUT_SDK_HAS_APPLE_BACKENDS)
  return platform::apple::register_apple_backends(registry);
#elif defined(YACUT_SDK_HAS_ANDROID_BACKENDS)
  return platform::android::register_android_backends(registry);
#elif defined(YACUT_SDK_HAS_OHOS_BACKENDS)
  return platform::ohos::register_ohos_backends(registry);
#elif defined(YACUT_SDK_HAS_LINUX_BACKENDS)
  return platform::linux_platform::register_linux_backends(registry);
#else
  static_cast<void>(registry);
  return {};
#endif
}

}  // namespace yacut
