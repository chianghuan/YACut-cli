// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <array>
#include <cstdint>
#include <vector>

#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/core/runtime/epoch_source.hpp"
#include "yacut/core/runtime/video_result.hpp"
#include "yacut/core/runtime/video_token.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/platform/vulkan/vulkan_renderer.hpp"
#include "support/gpu_renderer_conformance.hpp"
#include "support/test_framework.hpp"

namespace {

using yacut::core::FrameRef;
using yacut::core::VideoToken;
using yacut::hal::BitDepth;
using yacut::hal::BlendMode;
using yacut::hal::ColorInfo;
using yacut::hal::ColorPrimaries;
using yacut::hal::ColorRange;
using yacut::hal::ExternalTexture;
using yacut::hal::ColorConvertRequest;
using yacut::hal::GpuTexture;
using yacut::hal::MatrixCoefficients;
using yacut::hal::PixelFormat;
using yacut::hal::RenderLayer;
using yacut::hal::RenderRequest;
using yacut::hal::TextureDescriptor;
using yacut::hal::TextureKind;
using yacut::hal::TransferFunction;
using yacut::platform::vulkan::VulkanRenderer;

namespace gpu = yacut::test::gpu_conformance;
using gpu::readback_texture;
using gpu::working_color;

}  // namespace

TEST(VulkanRenderer, ConvertsNv12AndYuv420pLimitedAndFullRangeToBgra8) {
  VulkanRenderer renderer;
  if (!renderer.valid()) {
    return;
  }
  gpu::expect_nv12_and_yuv420_conversion(renderer);
}

TEST(VulkanRenderer, ConvertsDisplayP3PrimariesToBt709PreservingGray) {
  VulkanRenderer renderer;
  if (!renderer.valid()) {
    return;
  }
  gpu::expect_p3_to_bt709_preserving_gray(renderer, /*verify_oetf=*/false);
}

TEST(VulkanRenderer, AppliesOrientationRotationAndFlipInSinglePass) {
  VulkanRenderer renderer;
  if (!renderer.valid()) {
    return;
  }
  gpu::expect_orientation_rotation_and_flip(renderer, /*verify_flip=*/true);
}

TEST(VulkanRenderer, ComposesMultipleLayersWithTransformOpacityAndBlendModes) {
  VulkanRenderer renderer;
  if (!renderer.valid()) {
    return;
  }
  gpu::expect_compositor_blend_modes(renderer);
}

TEST(VulkanRenderer, RespectsCancelledTokenAndResetsPoolsSafely) {
  VulkanRenderer renderer;
  if (!renderer.valid()) {
    return;
  }

  std::atomic<std::uint64_t> current_epoch{2};
  std::atomic<std::uint64_t> floor_epoch{2};
  VideoToken stale_token;
  stale_token.context.epoch = 1;
  stale_token.context.cancel = yacut::core::CancelView(&current_epoch, &floor_epoch);

  RenderRequest req;
  req.output = TextureDescriptor{TextureKind::cpu_buffer, PixelFormat::bgra8, 4, 4};
  req.output_color = working_color();
  auto res = yacut::core::sync_wait(renderer.compositor_renderer()->render(req, stale_token));
  EXPECT_FALSE(res.has_value());
  EXPECT_EQ(res.error(), yacut::core::ErrorCode::cancelled);

  renderer.reset_pools();
}

TEST(VulkanRenderer, ImportAndGpuColorConvertNv12WorksEndToEnd) {
  VulkanRenderer renderer;
  if (!renderer.valid()) {
    return;
  }

  constexpr std::uint32_t kW = 8;
  constexpr std::uint32_t kH = 4;
  std::vector<std::uint8_t> nv12(static_cast<std::size_t>(kW) * kH * 3U / 2U);
  const std::size_t y_bytes = static_cast<std::size_t>(kW) * kH;
  // BT.709 limited 纯蓝 (Y=32, U=240, V=118)
  std::fill(nv12.begin(), nv12.begin() + static_cast<std::ptrdiff_t>(y_bytes), std::uint8_t{32});
  for (std::size_t i = y_bytes; i + 1 < nv12.size(); i += 2) {
    nv12[i] = 240;
    nv12[i + 1] = 118;
  }

  ExternalTexture ext;
  ext.native_handle = nv12.data();
  ext.kind = TextureKind::cpu_buffer;
  ext.format = PixelFormat::nv12;
  ext.width = kW;
  ext.height = kH;
  ext.color = ColorInfo{ColorPrimaries::bt709, TransferFunction::sdr, MatrixCoefficients::bt709,
                        ColorRange::limited, BitDepth::bit8};
  auto imported = renderer.context().import_texture(ext);
  ASSERT_TRUE(imported.has_value());

  ColorConvertRequest creq;
  creq.input = imported.value().frame;
  creq.output_width = kW;
  creq.output_height = kH;
  creq.output_format = PixelFormat::bgra8;
  creq.output_color = working_color();
  auto converted = yacut::core::sync_wait(renderer.render(creq, VideoToken{}));
  ASSERT_TRUE(converted.has_value());
  ASSERT_TRUE(converted.value().frame.valid());

  const auto px = readback_texture(renderer, converted.value().frame, kW, kH);
  ASSERT_EQ(px.size(), static_cast<std::size_t>(kW * kH * 4U));
  EXPECT_NEAR(px[0], 255, 5);  // B
  EXPECT_NEAR(px[1], 0, 5);    // G
  EXPECT_NEAR(px[2], 0, 5);    // R
  EXPECT_EQ(px[3], 255);       // A
}

TEST(VulkanRenderer, ReadbackNativeTextureSupportsBgraRgbaAndStride) {
  VulkanRenderer renderer;
  if (!renderer.valid()) {
    return;
  }

  // 4x2 BGRA 纯色输入（B=30, G=120, R=220, A=255）
  std::vector<std::uint8_t> src(4U * 2U * 4U);
  for (std::size_t i = 0; i < 8; ++i) {
    src[i * 4 + 0] = 30;
    src[i * 4 + 1] = 120;
    src[i * 4 + 2] = 220;
    src[i * 4 + 3] = 255;
  }
  ExternalTexture ext;
  ext.native_handle = src.data();
  ext.kind = TextureKind::cpu_buffer;
  ext.format = PixelFormat::bgra8;
  ext.width = 4;
  ext.height = 2;
  ext.color = working_color();
  auto imported = renderer.context().import_texture(ext);
  ASSERT_TRUE(imported.has_value());

  RenderLayer layer;
  layer.texture = imported.value().frame;
  std::array<RenderLayer, 1> layers{layer};
  RenderRequest req;
  req.layers = layers;
  req.output = TextureDescriptor{TextureKind::native_texture, PixelFormat::bgra8, 4, 2};
  req.output_color = working_color();
  auto rendered = yacut::core::sync_wait(renderer.compositor_renderer()->render(req, VideoToken{}));
  ASSERT_TRUE(rendered.has_value());
  ASSERT_TRUE(rendered.value().frame.valid());

  // 1) 紧密 BGRA8 回读
  std::vector<std::uint8_t> bgra(4U * 2U * 4U, 0);
  yacut::hal::ReadbackTarget t_bgra{bgra.data(), 0, 4, 2, PixelFormat::bgra8};
  ASSERT_TRUE(renderer.context().readback(rendered.value().frame, t_bgra).ok());
  EXPECT_NEAR(bgra[0], 30, 2);
  EXPECT_NEAR(bgra[1], 120, 2);
  EXPECT_NEAR(bgra[2], 220, 2);
  EXPECT_EQ(bgra[3], 255);

  // 2) 带自定义 stride 的 RGBA8 回读（验证同命令缓冲布局闭环还原后可重复回读）
  constexpr std::size_t kStride = 32;
  std::vector<std::uint8_t> rgba(kStride * 2U, 0);
  yacut::hal::ReadbackTarget t_rgba{rgba.data(), kStride, 4, 2, PixelFormat::rgba8};
  ASSERT_TRUE(renderer.context().readback(rendered.value().frame, t_rgba).ok());
  EXPECT_NEAR(rgba[0], 220, 2);           // row 0 R
  EXPECT_NEAR(rgba[1], 120, 2);           // row 0 G
  EXPECT_NEAR(rgba[2], 30, 2);            // row 0 B
  EXPECT_NEAR(rgba[kStride + 0], 220, 2); // row 1 R
  EXPECT_NEAR(rgba[kStride + 2], 30, 2);  // row 1 B
}

TEST(VulkanRenderer, FrameRefOutlivingContextDestroysSafely) {
  FrameRef escaped_imported;
  FrameRef escaped_rendered;
  {
    VulkanRenderer renderer;
    if (!renderer.valid()) {
      return;
    }

    std::vector<std::uint8_t> src(4U * 4U * 4U, 128);
    ExternalTexture ext;
    ext.native_handle = src.data();
    ext.kind = TextureKind::cpu_buffer;
    ext.format = PixelFormat::bgra8;
    ext.width = 4;
    ext.height = 4;
    ext.color = working_color();
    auto imported = renderer.context().import_texture(ext);
    ASSERT_TRUE(imported.has_value());
    escaped_imported = imported.value().frame;

    RenderLayer layer;
    layer.texture = escaped_imported;
    std::array<RenderLayer, 1> layers{layer};
    RenderRequest req;
    req.layers = layers;
    req.output = TextureDescriptor{TextureKind::native_texture, PixelFormat::bgra8, 4, 4};
    req.output_color = working_color();
    auto rendered = yacut::core::sync_wait(renderer.compositor_renderer()->render(req, VideoToken{}));
    ASSERT_TRUE(rendered.has_value());
    escaped_rendered = rendered.value().frame;
    ASSERT_TRUE(escaped_rendered.valid());
  }  // VulkanRenderer 与 VulkanGpuContext 在此销毁，escaped_* 仍持有 VkImage / VkDeviceMemory。

  // 释放晚于上下文存活的 FrameRef，由内部 VkDeviceHolder 保活至安全销毁后再释 VkDevice。
  escaped_rendered = FrameRef{};
  escaped_imported = FrameRef{};
  EXPECT_FALSE(escaped_rendered.valid());
  EXPECT_FALSE(escaped_imported.valid());
}
