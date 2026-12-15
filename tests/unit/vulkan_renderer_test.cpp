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

ColorInfo working_color() {
  return ColorInfo{ColorPrimaries::bt709, TransferFunction::sdr, MatrixCoefficients::identity,
                   ColorRange::full, BitDepth::bit8};
}

// 辅助：用 VulkanRenderer 把单张工作空间 native_texture 1:1 渲染到 cpu_buffer 读回像素。
std::vector<std::uint8_t> readback_texture(VulkanRenderer& renderer, const FrameRef& native_frame,
                                           std::uint32_t w, std::uint32_t h) {
  std::array<RenderLayer, 1> layers;
  layers[0].texture = native_frame;
  layers[0].opacity = 1.0F;
  layers[0].blend = BlendMode::source_over;
  RenderRequest req;
  req.layers = layers;
  req.output = TextureDescriptor{TextureKind::cpu_buffer, PixelFormat::bgra8, w, h};
  req.output_color = working_color();
  auto res = yacut::core::sync_wait(renderer.compositor_renderer()->render(req, VideoToken{}));
  if (!res) {
    return {};
  }
  const auto* tex = res.value().frame.as<GpuTexture>();
  const auto* px = static_cast<const std::uint8_t*>(tex->native_texture);
  return std::vector<std::uint8_t>(px, px + static_cast<std::size_t>(w) * h * 4U);
}

}  // namespace

TEST(VulkanRenderer, ConvertsNv12AndYuv420pLimitedAndFullRangeToBgra8) {
  VulkanRenderer renderer;
  if (!renderer.valid()) {
    return;
  }

  // 1) NV12 BT.709 limited 纯红 (Y=63, U=102, V=240) → BGRA ≈ (0, 0, 255, 255)
  const std::uint32_t w = 8;
  const std::uint32_t h = 4;
  std::vector<std::uint8_t> nv12(w * h + w * h / 2, 0);
  std::fill(nv12.begin(), nv12.begin() + w * h, 63);
  for (std::size_t i = w * h; i + 1 < nv12.size(); i += 2) {
    nv12[i] = 102;
    nv12[i + 1] = 240;
  }

  ExternalTexture ext;
  ext.native_handle = nv12.data();
  ext.kind = TextureKind::cpu_buffer;
  ext.format = PixelFormat::nv12;
  ext.width = w;
  ext.height = h;
  ext.color = ColorInfo{ColorPrimaries::bt709, TransferFunction::sdr, MatrixCoefficients::bt709,
                        ColorRange::limited, BitDepth::bit8};
  auto imported = renderer.context().import_texture(ext);
  ASSERT_TRUE(imported.has_value());

  ColorConvertRequest creq;
  creq.input = imported.value().frame;
  creq.output_width = w;
  creq.output_height = h;
  creq.output_format = PixelFormat::bgra8;
  creq.output_color = working_color();
  auto converted = yacut::core::sync_wait(renderer.render(creq, VideoToken{}));
  ASSERT_TRUE(converted.has_value());

  const auto px = readback_texture(renderer, converted.value().frame, w, h);
  ASSERT_EQ(px.size(), static_cast<std::size_t>(w * h * 4));
  EXPECT_NEAR(px[0], 0, 4);    // B
  EXPECT_NEAR(px[1], 0, 4);    // G
  EXPECT_NEAR(px[2], 255, 4);  // R
  EXPECT_EQ(px[3], 255);       // A

  // 2) YUV420P full range (Y=16, U=128, V=128) → BGRA ≈ (16, 16, 16, 255) 不压黑
  std::vector<std::uint8_t> yuv420(w * h * 3 / 2, 128);
  std::fill(yuv420.begin(), yuv420.begin() + w * h, 16);
  ext.native_handle = yuv420.data();
  ext.format = PixelFormat::yuv420p;
  ext.color.range = ColorRange::full;
  auto imp2 = renderer.context().import_texture(ext);
  ASSERT_TRUE(imp2.has_value());
  creq.input = imp2.value().frame;
  auto conv2 = yacut::core::sync_wait(renderer.render(creq, VideoToken{}));
  ASSERT_TRUE(conv2.has_value());

  const auto px2 = readback_texture(renderer, conv2.value().frame, w, h);
  ASSERT_EQ(px2.size(), static_cast<std::size_t>(w * h * 4));
  EXPECT_NEAR(px2[0], 16, 2);
  EXPECT_NEAR(px2[1], 16, 2);
  EXPECT_NEAR(px2[2], 16, 2);
  EXPECT_EQ(px2[3], 255);
}

TEST(VulkanRenderer, ConvertsDisplayP3PrimariesToBt709PreservingGray) {
  VulkanRenderer renderer;
  if (!renderer.valid()) {
    return;
  }

  // 2x1 BGRA8: 像素0 中性灰 (128,128,128)，像素1 饱和红 (40,40,210)
  std::vector<std::uint8_t> bgra = {
      128, 128, 128, 255,  // pixel 0 (gray)
      40,  40,  210, 255,  // pixel 1 (red in P3)
  };
  ExternalTexture ext;
  ext.native_handle = bgra.data();
  ext.kind = TextureKind::cpu_buffer;
  ext.format = PixelFormat::bgra8;
  ext.width = 2;
  ext.height = 1;
  ext.color = ColorInfo{ColorPrimaries::display_p3, TransferFunction::srgb,
                        MatrixCoefficients::identity, ColorRange::full, BitDepth::bit8};
  auto imported = renderer.context().import_texture(ext);
  ASSERT_TRUE(imported.has_value());

  ColorConvertRequest creq;
  creq.input = imported.value().frame;
  creq.output_width = 2;
  creq.output_height = 1;
  creq.output_format = PixelFormat::bgra8;
  creq.output_color = working_color();
  creq.output_color.transfer = TransferFunction::srgb;
  auto converted = yacut::core::sync_wait(renderer.render(creq, VideoToken{}));
  ASSERT_TRUE(converted.has_value());

  const auto px = readback_texture(renderer, converted.value().frame, 2, 1);
  ASSERT_EQ(px.size(), static_cast<std::size_t>(8));
  EXPECT_NEAR(px[0], 128, 2);
  EXPECT_NEAR(px[1], 128, 2);
  EXPECT_NEAR(px[2], 128, 2);
  EXPECT_TRUE(px[6] > 220);
}

TEST(VulkanRenderer, AppliesOrientationRotationAndFlipInSinglePass) {
  VulkanRenderer renderer;
  if (!renderer.valid()) {
    return;
  }

  // 2x2 BGRA8: 左上红，右上绿，左下蓝，右下白
  std::vector<std::uint8_t> src = {
      0,   0,   255, 255,  // (0,0) Red
      0,   255, 0,   255,  // (1,0) Green
      255, 0,   0,   255,  // (0,1) Blue
      255, 255, 255, 255,  // (1,1) White
  };
  ExternalTexture ext;
  ext.native_handle = src.data();
  ext.kind = TextureKind::cpu_buffer;
  ext.format = PixelFormat::bgra8;
  ext.width = 2;
  ext.height = 2;
  ext.color = working_color();
  auto imported = renderer.context().import_texture(ext);
  ASSERT_TRUE(imported.has_value());

  // 顺时针 90°：原左上红(0,0) → 现右上(1,0)；原左下蓝(0,1) → 现左上(0,0)
  ColorConvertRequest creq;
  creq.input = imported.value().frame;
  creq.output_width = 2;
  creq.output_height = 2;
  creq.output_format = PixelFormat::bgra8;
  creq.output_color = working_color();
  creq.rotation_cw = 90;
  auto converted = yacut::core::sync_wait(renderer.render(creq, VideoToken{}));
  ASSERT_TRUE(converted.has_value());

  const auto px = readback_texture(renderer, converted.value().frame, 2, 2);
  ASSERT_EQ(px.size(), static_cast<std::size_t>(16));
  // (0,0) = Blue
  EXPECT_NEAR(px[0], 255, 2);
  EXPECT_NEAR(px[2], 0, 2);
  // (1,0) = Red
  EXPECT_NEAR(px[4], 0, 2);
  EXPECT_NEAR(px[6], 255, 2);

  // 水平翻转（0°）：原左上红(0,0) ↔ 原右上绿(1,0)
  creq.rotation_cw = 0;
  creq.flip_horizontal = true;
  auto flipped = yacut::core::sync_wait(renderer.render(creq, VideoToken{}));
  ASSERT_TRUE(flipped.has_value());
  const auto px_flip = readback_texture(renderer, flipped.value().frame, 2, 2);
  ASSERT_EQ(px_flip.size(), static_cast<std::size_t>(16));
  // (0,0) = Green
  EXPECT_NEAR(px_flip[1], 255, 2);
  EXPECT_NEAR(px_flip[2], 0, 2);
  // (1,0) = Red
  EXPECT_NEAR(px_flip[5], 0, 2);
  EXPECT_NEAR(px_flip[6], 255, 2);
}

TEST(VulkanRenderer, ComposesMultipleLayersWithTransformOpacityAndBlendModes) {
  VulkanRenderer renderer;
  if (!renderer.valid()) {
    return;
  }

  auto make_solid_tex = [&](std::uint8_t b, std::uint8_t g, std::uint8_t r, std::uint8_t a) {
    std::vector<std::uint8_t> data(4 * 4 * 4);
    for (std::size_t i = 0; i < 16; ++i) {
      data[i * 4 + 0] = b;
      data[i * 4 + 1] = g;
      data[i * 4 + 2] = r;
      data[i * 4 + 3] = a;
    }
    ExternalTexture ext;
    ext.native_handle = data.data();
    ext.kind = TextureKind::cpu_buffer;
    ext.format = PixelFormat::bgra8;
    ext.width = 4;
    ext.height = 4;
    ext.color = working_color();
    return renderer.context().import_texture(ext).value().frame;
  };

  FrameRef base = make_solid_tex(100, 100, 100, 255);
  FrameRef top = make_solid_tex(0, 0, 200, 255);

  // 1) source_over, opacity = 0.5 → R = 100*0.5 + 200*0.5 = 150, G/B = 50
  std::array<RenderLayer, 2> layers;
  layers[0].texture = base;
  layers[1].texture = top;
  layers[1].opacity = 0.5F;
  layers[1].blend = BlendMode::source_over;
  RenderRequest req;
  req.layers = layers;
  req.output = TextureDescriptor{TextureKind::cpu_buffer, PixelFormat::bgra8, 4, 4};
  req.output_color = working_color();
  auto r1 = yacut::core::sync_wait(renderer.compositor_renderer()->render(req, VideoToken{}));
  ASSERT_TRUE(r1.has_value());
  const auto* p1 =
      static_cast<const std::uint8_t*>(r1.value().frame.as<GpuTexture>()->native_texture);
  EXPECT_NEAR(p1[0], 50, 2);
  EXPECT_NEAR(p1[1], 50, 2);
  EXPECT_NEAR(p1[2], 150, 2);

  // 2) add, opacity = 0.5 → R = 100 + 100 = 200, G/B = 100
  layers[1].blend = BlendMode::add;
  auto r2 = yacut::core::sync_wait(renderer.compositor_renderer()->render(req, VideoToken{}));
  ASSERT_TRUE(r2.has_value());
  const auto* p2 =
      static_cast<const std::uint8_t*>(r2.value().frame.as<GpuTexture>()->native_texture);
  EXPECT_NEAR(p2[0], 100, 2);
  EXPECT_NEAR(p2[2], 200, 2);

  // 3) multiply, opacity = 1.0 → R = 100 * (200/255) ≈ 78, G/B = 0
  layers[1].opacity = 1.0F;
  layers[1].blend = BlendMode::multiply;
  auto r3 = yacut::core::sync_wait(renderer.compositor_renderer()->render(req, VideoToken{}));
  ASSERT_TRUE(r3.has_value());
  const auto* p3 =
      static_cast<const std::uint8_t*>(r3.value().frame.as<GpuTexture>()->native_texture);
  EXPECT_NEAR(p3[0], 0, 2);
  EXPECT_NEAR(p3[2], 78, 3);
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
