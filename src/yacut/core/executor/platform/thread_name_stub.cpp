// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "../thread_name.hpp"

namespace yacut::core::detail {

void set_current_thread_name(std::string_view name) noexcept {
  (void)name;
}

}  // namespace yacut::core::detail
