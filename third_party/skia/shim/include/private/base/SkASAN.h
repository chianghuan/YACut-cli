/*
 * Copyright 2020 Google LLC
 *
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 *
 * YACut ABI compatibility shim:
 * Prebuilt libyacut_skia.a / yacut_skia.lib is compiled as an official non-ASan
 * archive (without SK_SANITIZE_ADDRESS). When YACut itself is compiled with
 * -fsanitize=address (asan-ubsan / fuzz presets), defining SK_SANITIZE_ADDRESS
 * in consumer translation units would append `bool fPoisoned` to
 * skia_private::TArray (SkTArray.h), breaking C++ class layout ABI across the
 * prebuilt static library boundary (e.g. SkSVGNode / SkSVGSVG).
 * Keep SK_SANITIZE_ADDRESS undefined so TArray layout matches the prebuilt archive.
 */

#ifndef SkASAN_DEFINED
#define SkASAN_DEFINED

#include <cstddef>

static inline void sk_asan_poison_memory_region([[maybe_unused]] void const volatile* addr,
                                                [[maybe_unused]] size_t size) {}

static inline void sk_asan_unpoison_memory_region([[maybe_unused]] void const volatile* addr,
                                                  [[maybe_unused]] size_t size) {}

static inline int sk_asan_address_is_poisoned([[maybe_unused]] void const volatile* addr) {
    return 0;
}

#endif  // SkASAN_DEFINED
