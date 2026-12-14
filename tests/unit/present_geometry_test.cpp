// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <cstddef>
#include <cstdint>
#include <vector>

#include "yacut/core/runtime/frame_ref.hpp"
#include "yacut/core/present_geometry.hpp"
#include "yacut/platform/common/present_blit.hpp"
#include "support/test_framework.hpp"

namespace {

using yacut::core::fit_into;
using yacut::core::PresentRect;

}  // namespace

TEST(PresentGeometry, SameSizeFillsViewport) {
  const PresentRect rect = fit_into(1280, 720, 1280, 720);
  EXPECT_EQ(rect.x, std::uint32_t{0});
  EXPECT_EQ(rect.y, std::uint32_t{0});
  EXPECT_EQ(rect.width, std::uint32_t{1280});
  EXPECT_EQ(rect.height, std::uint32_t{720});
}

TEST(PresentGeometry, ScaledDownKeepsAspectAndCenters) {
  // 画布与视口同为 16:9：等比缩小到视口，无留边。
  const PresentRect rect = fit_into(1280, 720, 640, 360);
  EXPECT_EQ(rect.x, std::uint32_t{0});
  EXPECT_EQ(rect.y, std::uint32_t{0});
  EXPECT_EQ(rect.width, std::uint32_t{640});
  EXPECT_EQ(rect.height, std::uint32_t{360});
}

TEST(PresentGeometry, MismatchedAspectLetterboxes) {
  // 16:9 画布放进正方形视口：宽度铺满，上下留黑边，不拉伸。
  const PresentRect rect = fit_into(1280, 720, 1000, 1000);
  EXPECT_EQ(rect.x, std::uint32_t{0});
  EXPECT_EQ(rect.width, std::uint32_t{1000});
  EXPECT_EQ(rect.height, std::uint32_t{563});
  EXPECT_EQ(rect.y, std::uint32_t{218});
  EXPECT_TRUE(rect.y + rect.height <= 1000);
}

TEST(PresentGeometry, TallCanvasPillarboxesHorizontally) {
  // 9:16 竖屏画布放进横屏视口：高度铺满，左右留边。
  const PresentRect rect = fit_into(720, 1280, 1000, 500);
  EXPECT_EQ(rect.y, std::uint32_t{0});
  EXPECT_EQ(rect.height, std::uint32_t{500});
  EXPECT_EQ(rect.width, std::uint32_t{281});
  EXPECT_EQ(rect.x, std::uint32_t{359});
}

TEST(PresentGeometry, ZeroDimensionYieldsEmptyRect) {
  const PresentRect zero_canvas = fit_into(0, 720, 640, 360);
  EXPECT_EQ(zero_canvas.width, std::uint32_t{0});
  EXPECT_EQ(zero_canvas.height, std::uint32_t{0});

  const PresentRect zero_viewport = fit_into(1280, 720, 0, 360);
  EXPECT_EQ(zero_viewport.width, std::uint32_t{0});
  EXPECT_EQ(zero_viewport.height, std::uint32_t{0});
}

TEST(PresentGeometry, AspectFillCenterCropsHorizontallyForTallTarget) {
  // 16:9 横屏画布铺满 9:16 竖屏目标：目标全铺满，源画布保留完整高度并居中裁切左右。
  const yacut::core::PresentMapping mapping = yacut::core::compute_present_mapping(
      1280, 720, 720, 1280, yacut::core::FillMode::aspect_fill);
  EXPECT_EQ(mapping.dst.x, std::uint32_t{0});
  EXPECT_EQ(mapping.dst.y, std::uint32_t{0});
  EXPECT_EQ(mapping.dst.width, std::uint32_t{720});
  EXPECT_EQ(mapping.dst.height, std::uint32_t{1280});
  EXPECT_EQ(mapping.src.y, std::uint32_t{0});
  EXPECT_EQ(mapping.src.height, std::uint32_t{720});
  EXPECT_EQ(mapping.src.width, std::uint32_t{405});
  EXPECT_EQ(mapping.src.x, std::uint32_t{437});
}

TEST(PresentGeometry, StretchMapsFullCanvasToFullTarget) {
  const yacut::core::PresentMapping mapping = yacut::core::compute_present_mapping(
      1280, 720, 800, 800, yacut::core::FillMode::stretch);
  EXPECT_EQ(mapping.src.x, std::uint32_t{0});
  EXPECT_EQ(mapping.src.y, std::uint32_t{0});
  EXPECT_EQ(mapping.src.width, std::uint32_t{1280});
  EXPECT_EQ(mapping.src.height, std::uint32_t{720});
  EXPECT_EQ(mapping.dst.x, std::uint32_t{0});
  EXPECT_EQ(mapping.dst.y, std::uint32_t{0});
  EXPECT_EQ(mapping.dst.width, std::uint32_t{800});
  EXPECT_EQ(mapping.dst.height, std::uint32_t{800});
}

TEST(PresentGeometry, BlitPresentBgraSupportsPassthroughLetterboxAspectFillAndRgbaSwap) {
  using yacut::core::FillMode;
  using yacut::core::PresentMapping;
  using yacut::core::compute_present_mapping;
  using yacut::platform::common::blit_present_bgra;

  // 4x2 源图：左半红（BGRA: 0,0,255,255），右半蓝（BGRA: 255,0,0,255）
  std::vector<std::uint8_t> src(4U * 2U * 4U, 0);
  for (std::uint32_t y = 0; y < 2; ++y) {
    for (std::uint32_t x = 0; x < 4; ++x) {
      const std::size_t off = (static_cast<std::size_t>(y) * 4U + x) * 4U;
      if (x < 2) {
        src[off + 0] = 0;
        src[off + 1] = 0;
        src[off + 2] = 255;
        src[off + 3] = 255;
      } else {
        src[off + 0] = 255;
        src[off + 1] = 0;
        src[off + 2] = 0;
        src[off + 3] = 255;
      }
    }
  }

  std::vector<std::uint8_t> out;
  // 1) 1:1 BGRA 满视口直通应返回 false（零拷贝）。
  const PresentMapping m_pass = compute_present_mapping(4, 2, 4, 2, FillMode::aspect_fit);
  EXPECT_FALSE(blit_present_bgra(src.data(), 4, 2, false, 4, 2, m_pass, out));

  // 2) RGBA 交换 R/B 通道应触发写入，把 BGRA 红(0,0,255) 转为蓝(255,0,0)。
  EXPECT_TRUE(blit_present_bgra(src.data(), 4, 2, true, 4, 2, m_pass, out));
  ASSERT_EQ(out.size(), std::size_t{4U * 2U * 4U});
  EXPECT_EQ(out[0], std::uint8_t{255});
  EXPECT_EQ(out[2], std::uint8_t{0});

  // 3) aspect_fit：4x2 放入 4x4，上下应有不透明黑边（0,0,0,255），中间两行保留红/蓝。
  const PresentMapping m_fit = compute_present_mapping(4, 2, 4, 4, FillMode::aspect_fit);
  EXPECT_TRUE(blit_present_bgra(src.data(), 4, 2, false, 4, 4, m_fit, out));
  ASSERT_EQ(out.size(), std::size_t{4U * 4U * 4U});
  EXPECT_EQ(out[0], std::uint8_t{0});
  EXPECT_EQ(out[2], std::uint8_t{0});
  EXPECT_EQ(out[3], std::uint8_t{255});
  const std::size_t mid_left = (static_cast<std::size_t>(m_fit.dst.y) * 4U + 0U) * 4U;
  const std::size_t mid_right = (static_cast<std::size_t>(m_fit.dst.y) * 4U + 3U) * 4U;
  EXPECT_EQ(out[mid_left + 2], std::uint8_t{255});
  EXPECT_EQ(out[mid_right + 0], std::uint8_t{255});

  // 4) aspect_fill：4x2 铺满 2x2，居中裁切源 x=[1,3)，左列取 x=1（红），右列取 x=2（蓝）。
  const PresentMapping m_fill = compute_present_mapping(4, 2, 2, 2, FillMode::aspect_fill);
  EXPECT_TRUE(blit_present_bgra(src.data(), 4, 2, false, 2, 2, m_fill, out));
  ASSERT_EQ(out.size(), std::size_t{2U * 2U * 4U});
  EXPECT_EQ(out[0 + 2], std::uint8_t{255});  // (0,0) 红
  EXPECT_EQ(out[4 + 0], std::uint8_t{255});  // (1,0) 蓝
}
