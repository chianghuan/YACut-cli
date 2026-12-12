// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/language.hpp"
#include "yacut/core/version.hpp"
#include "yacut/hal/hal.hpp"
#include "support/test_framework.hpp"

TEST(CoreSmoke, VersionIsReported) {
  EXPECT_FALSE(yacut::core::version().empty());
  EXPECT_EQ(yacut::core::version(), std::string_view{"0.1.0"});
}

TEST(CoreSmoke, CoroutinePrerequisiteIsAvailable) {
  EXPECT_TRUE(yacut::core::kCoroutineAvailable);
}

TEST(CoreSmoke, HalLayerIsReachableFromCoreTarget) {
  EXPECT_EQ(std::string_view{yacut::hal::kLayerName}, std::string_view{"hal"});
}
