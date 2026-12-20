// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Symbol visibility macro for the YACut C++20 SDK library (`YACut::yacut`).
//
// - Static library builds (`YACUT_BUILD_SHARED=OFF`): expands to nothing.
// - Shared library builds (`YACUT_BUILD_SHARED=ON`):
//   * Inside `libyacut` (`YACUT_BUILDING_SHARED=1`): dllexport / default visibility.
//   * In downstream consumers (`YACUT_SHARED=1`): dllimport / default visibility.

#if defined(YACUT_SHARED) || defined(YACUT_BUILDING_SHARED)
#if defined(_WIN32) || defined(__CYGWIN__)
#if defined(YACUT_BUILDING_SHARED)
#define YACUT_API __declspec(dllexport)
#else
#define YACUT_API __declspec(dllimport)
#endif
#elif defined(__GNUC__) || defined(__clang__)
#define YACUT_API __attribute__((visibility("default")))
#else
#define YACUT_API
#endif
#else
#define YACUT_API
#endif
