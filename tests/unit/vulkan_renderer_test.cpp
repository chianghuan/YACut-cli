// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

#include "yacut/core/color_math.hpp"
#include "yacut/core/coroutine/callback_awaiter.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/executor/executor.hpp"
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
  ASSERT_EQ(px.size(), static_cast<std::size_t>(kW) * kH * 4U);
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
  std::vector<std::uint8_t> src(std::size_t{4} * 2U * 4U);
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
  std::vector<std::uint8_t> bgra(std::size_t{4} * 2U * 4U, 0);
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

    std::vector<std::uint8_t> src(std::size_t{4} * 4U * 4U, 128);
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

TEST(ColorMathPostOdt, BlendsPqHlgScrgbEdrSdrAndPreserveAlphaInDisplayLight) {
  namespace cm = yacut::core::color_math;

  // 1) PQ (ST.2084)：1000 nits 白视频底 + 50% 透明 203 nits 白字幕 → 线性显示光平均 601.5 nits（无 ~11.7x 暗光晕）
  const float pq_1000 = cm::nits_to_pq(1000.0F);
  const float pq_203 = cm::nits_to_pq(203.0F);
  const auto pq_out = cm::composite_subtitle_post_odt_pq(
      {pq_1000, pq_1000, pq_1000}, 1.0F, {1.0F, 1.0F, 1.0F}, 0.5F, 203.0F, false);
  const float pq_out_nits = cm::pq_to_nits(pq_out[0]);
  EXPECT_NEAR(pq_out_nits, 601.5F, 1.5F);
  EXPECT_NEAR(pq_out[3], 1.0F, 1e-5F);
  const auto pq_over_black = cm::composite_subtitle_post_odt_pq(
      {0.0F, 0.0F, 0.0F}, 1.0F, {1.0F, 1.0F, 1.0F}, 0.5F, 203.0F, false);
  EXPECT_NEAR(cm::pq_to_nits(pq_over_black[0]), 101.5F, 1.0F);
  EXPECT_TRUE(pq_over_black[0] > 0.5F * pq_203 + 0.15F);

  // 2) HLG (BT.2100)：75% HLG (~203 nits) 底 + 50% 透明 203 nits 白字幕 → 维持 ~203 nits；ref_white 裁剪至 1000 nits
  const auto hlg_203 = cm::nits_to_hlg_rgb(203.0F, 203.0F, 203.0F);
  const auto hlg_same = cm::composite_subtitle_post_odt_hlg(
      hlg_203, 1.0F, {1.0F, 1.0F, 1.0F}, 0.5F, 203.0F, false);
  EXPECT_NEAR(hlg_same[0], hlg_203[0], 1e-3F);
  const auto hlg_clamped = cm::composite_subtitle_post_odt_hlg(
      {0.0F, 0.0F, 0.0F}, 1.0F, {1.0F, 1.0F, 1.0F}, 1.0F, 2500.0F, false);
  EXPECT_NEAR(hlg_clamped[0], 1.0F, 1e-3F);

  // 3) Vulkan scRGB (1.0 == 80 nits)：自定义 300 nits 字幕叠加在 1.0 (80 nits) 底上
  const auto scrgb_out = cm::composite_subtitle_post_odt_scrgb(
      {1.0F, 1.0F, 1.0F}, 1.0F, {1.0F, 1.0F, 1.0F}, 0.5F, 300.0F, false);
  EXPECT_NEAR(scrgb_out[0], 0.5F * (300.0F / 80.0F) + 0.5F * 1.0F, 1e-4F);

  // 4) macOS Metal EDR (1.0 == 203 nits)：纯红 sRGB 转 Display P3 原色并按 ref_white/203 缩放
  const auto edr_out = cm::composite_subtitle_post_odt_edr(
      {0.0F, 0.0F, 0.0F}, 1.0F, {1.0F, 0.0F, 0.0F}, 1.0F, ColorPrimaries::display_p3, 406.0F, false);
  const auto p3_mat = cm::gamut_matrix(ColorPrimaries::bt709, ColorPrimaries::display_p3);
  EXPECT_NEAR(edr_out[0], p3_mat.m[0][0] * 2.0F, 1e-4F);
  EXPECT_NEAR(edr_out[1], p3_mat.m[1][0] * 2.0F, 1e-4F);
  EXPECT_NEAR(edr_out[2], p3_mat.m[2][0] * 2.0F, 1e-4F);

  // 5) SDR sRGB 线性显示光混合：黑底 + 50% 白字幕 → 线性 0.5 → sRGB ~0.73536（而非伽马域 0.5）
  const auto sdr_out = cm::composite_subtitle_post_odt_sdr(
      {0.0F, 0.0F, 0.0F}, 1.0F, {1.0F, 1.0F, 1.0F}, 0.5F, cm::kTransferSrgb,
      ColorPrimaries::bt709, false);
  EXPECT_NEAR(sdr_out[0], cm::linear_to_srgb(0.5F), 1e-4F);

  // 6) preserve_alpha Straight-Alpha Porter-Duff source_over
  const auto alpha_out = cm::composite_subtitle_post_odt_sdr(
      {0.0F, 0.0F, 1.0F}, 0.5F, {1.0F, 0.0F, 0.0F}, 0.5F, cm::kTransferLinear,
      ColorPrimaries::bt709, true);
  EXPECT_NEAR(alpha_out[3], 0.75F, 1e-5F);
  EXPECT_NEAR(alpha_out[0], 2.0F / 3.0F, 1e-5F);
  EXPECT_NEAR(alpha_out[1], 0.0F, 1e-5F);
  EXPECT_NEAR(alpha_out[2], 1.0F / 3.0F, 1e-5F);
}

TEST(VulkanRenderer, ReadbackCompositesPostOdtSubtitleInSdrPqAndPreserveAlpha) {
  VulkanRenderer renderer;
  if (!renderer.valid()) {
    return;
  }
  namespace cm = yacut::core::color_math;

  constexpr std::uint32_t kW = 8;
  constexpr std::uint32_t kH = 4;

  // 1) SDR BGRA8 场景（纯黑）+ 局部矩形 (2,1,4,2) 50% 透明白字幕 → 线性显示光 sRGB(0.5) ≈ 188，矩形外保持 0
  std::vector<std::uint8_t> black_bgra(static_cast<std::size_t>(kW) * kH * 4U, 0);
  for (std::size_t i = 0; i < static_cast<std::size_t>(kW) * kH; ++i) {
    black_bgra[i * 4 + 3] = 255;
  }
  ExternalTexture ext;
  ext.native_handle = black_bgra.data();
  ext.kind = TextureKind::cpu_buffer;
  ext.format = PixelFormat::bgra8;
  ext.width = kW;
  ext.height = kH;
  ext.color = ColorInfo{ColorPrimaries::bt709, TransferFunction::srgb, MatrixCoefficients::identity,
                        ColorRange::full, BitDepth::bit8};
  auto imported = renderer.context().import_texture(ext);
  ASSERT_TRUE(imported.has_value());

  RenderLayer layer;
  layer.texture = imported.value().frame;
  std::array<RenderLayer, 1> layers{layer};
  RenderRequest req;
  req.layers = layers;
  req.output = TextureDescriptor{TextureKind::native_texture, PixelFormat::bgra8, kW, kH};
  req.output_color = ext.color;
  auto rendered_sdr =
      yacut::core::sync_wait(renderer.compositor_renderer()->render(req, VideoToken{}));
  ASSERT_TRUE(rendered_sdr.has_value());

  std::vector<std::uint8_t> sub_rgba(std::size_t{4} * 2U * 4U);
  for (std::size_t i = 0; i < 8U; ++i) {
    sub_rgba[i * 4 + 0] = 255;
    sub_rgba[i * 4 + 1] = 255;
    sub_rgba[i * 4 + 2] = 255;
    sub_rgba[i * 4 + 3] = 128;
  }
  yacut::hal::SubtitleOverlayDesc sub{};
  sub.cpu_pixels = sub_rgba.data();
  sub.src_width = 4;
  sub.src_height = 2;
  sub.format = PixelFormat::rgba8;
  sub.dst_x = 2;
  sub.dst_y = 1;
  sub.dst_width = 4;
  sub.dst_height = 2;
  sub.reference_white_nits = 203.0F;
  sub.generation = 1;

  std::vector<std::uint8_t> out_bgra(static_cast<std::size_t>(kW) * kH * 4U, 0);
  yacut::hal::ReadbackTarget t_sdr{};
  t_sdr.data = out_bgra.data();
  t_sdr.width = kW;
  t_sdr.height = kH;
  t_sdr.format = PixelFormat::bgra8;
  t_sdr.output_color = ext.color;
  t_sdr.subtitle_overlay = &sub;
  ASSERT_TRUE(renderer.context().readback(rendered_sdr.value().frame, t_sdr).ok());

  EXPECT_EQ(out_bgra[0], 0);
  EXPECT_EQ(out_bgra[1], 0);
  EXPECT_EQ(out_bgra[2], 0);
  EXPECT_EQ(out_bgra[3], 255);
  const std::size_t idx_in = (std::size_t{1} * kW + 3U) * 4U;
  const float expected_srgb = cm::linear_to_srgb(128.0F / 255.0F) * 255.0F;
  EXPECT_NEAR(out_bgra[idx_in + 0], expected_srgb, 3.0F);
  EXPECT_NEAR(out_bgra[idx_in + 1], expected_srgb, 3.0F);
  EXPECT_NEAR(out_bgra[idx_in + 2], expected_srgb, 3.0F);
  EXPECT_EQ(out_bgra[idx_in + 3], 255);

  // 2) HDR10 PQ P010 回读：RGBA16F 线性黑底 + 全画幅 50% 白字幕 (203 nits) → 101.5 nits PQ 亮度
  RenderRequest hdr_req;
  hdr_req.output = TextureDescriptor{TextureKind::native_texture, PixelFormat::rgba16f, kW, kH};
  hdr_req.output_color = ColorInfo{ColorPrimaries::bt2020, TransferFunction::linear,
                                   MatrixCoefficients::identity, ColorRange::full,
                                   BitDepth::float16};
  auto rendered_hdr =
      yacut::core::sync_wait(renderer.compositor_renderer()->render(hdr_req, VideoToken{}));
  ASSERT_TRUE(rendered_hdr.has_value());

  yacut::hal::SubtitleOverlayDesc full_sub = sub;
  full_sub.dst_x = 0;
  full_sub.dst_y = 0;
  full_sub.dst_width = kW;
  full_sub.dst_height = kH;
  full_sub.generation = 2;

  std::vector<std::uint16_t> y_p010(static_cast<std::size_t>(kW) * kH, 0);
  std::vector<std::uint16_t> uv_p010(static_cast<std::size_t>(kW / 2U) * (kH / 2U) * 2U, 0);
  yacut::hal::ReadbackTarget t_p010{};
  t_p010.data = reinterpret_cast<std::uint8_t*>(y_p010.data());
  t_p010.width = kW;
  t_p010.height = kH;
  t_p010.format = PixelFormat::p010;
  t_p010.uv_data = reinterpret_cast<std::uint8_t*>(uv_p010.data());
  t_p010.output_color = ColorInfo{ColorPrimaries::bt2020, TransferFunction::pq,
                                  MatrixCoefficients::bt2020_ncl, ColorRange::limited,
                                  BitDepth::bit10};
  t_p010.subtitle_overlay = &full_sub;
  ASSERT_TRUE(renderer.context().readback(rendered_hdr.value().frame, t_p010).ok());

  const float expected_pq = cm::nits_to_pq(203.0F * (128.0F / 255.0F));
  const float expected_y10 = (64.0F / 1023.0F + (876.0F / 1023.0F) * expected_pq) * 1023.0F;
  const std::uint16_t actual_y10 = static_cast<std::uint16_t>(y_p010[kW + 2U] >> 6U);
  EXPECT_NEAR(actual_y10, expected_y10, 4.0F);

  // 3) preserve_alpha (unpremultiply_alpha=true)：透明 RGBA16F 画布 + 50% 白字幕 → Straight-Alpha 输出 (255,255,255,128)
  RenderRequest alpha_req;
  alpha_req.output = TextureDescriptor{TextureKind::native_texture, PixelFormat::rgba16f, kW, kH};
  alpha_req.output_color = ColorInfo{ColorPrimaries::bt709, TransferFunction::linear,
                                     MatrixCoefficients::identity, ColorRange::full,
                                     BitDepth::float16, yacut::hal::AlphaMode::premultiplied};
  alpha_req.clear_transparent = true;
  auto rendered_alpha =
      yacut::core::sync_wait(renderer.compositor_renderer()->render(alpha_req, VideoToken{}));
  ASSERT_TRUE(rendered_alpha.has_value());

  std::vector<std::uint8_t> out_alpha(static_cast<std::size_t>(kW) * kH * 4U, 0);
  yacut::hal::ReadbackTarget t_alpha{};
  t_alpha.data = out_alpha.data();
  t_alpha.width = kW;
  t_alpha.height = kH;
  t_alpha.format = PixelFormat::rgba8;
  t_alpha.output_color = ColorInfo{ColorPrimaries::bt709, TransferFunction::srgb,
                                   MatrixCoefficients::identity, ColorRange::full,
                                   BitDepth::bit8};
  t_alpha.unpremultiply_alpha = true;
  t_alpha.subtitle_overlay = &full_sub;
  ASSERT_TRUE(renderer.context().readback(rendered_alpha.value().frame, t_alpha).ok());

  EXPECT_NEAR(out_alpha[0], 255, 3);
  EXPECT_NEAR(out_alpha[1], 255, 3);
  EXPECT_NEAR(out_alpha[2], 255, 3);
  EXPECT_NEAR(out_alpha[3], 128, 2);
}

TEST(VulkanRenderer, TrimCachesReleasesIdleBuffersWithoutInvalidatingLiveFrames) {
  VulkanRenderer renderer;
  if (!renderer.valid()) {
    return;
  }

  constexpr std::uint32_t kW = 8;
  constexpr std::uint32_t kH = 4;
  std::vector<std::uint8_t> src(static_cast<std::size_t>(kW) * kH * 4U);
  for (std::size_t i = 0; i < static_cast<std::size_t>(kW) * kH; ++i) {
    src[i * 4 + 0] = 40;
    src[i * 4 + 1] = 150;
    src[i * 4 + 2] = 210;
    src[i * 4 + 3] = 255;
  }

  ExternalTexture ext;
  ext.native_handle = src.data();
  ext.kind = TextureKind::cpu_buffer;
  ext.format = PixelFormat::bgra8;
  ext.width = kW;
  ext.height = kH;
  ext.color = working_color();
  auto imported = renderer.context().import_texture(ext);
  ASSERT_TRUE(imported.has_value());

  RenderLayer layer;
  layer.texture = imported.value().frame;
  std::array<RenderLayer, 1> layers{layer};
  const TextureDescriptor out_desc{TextureKind::native_texture, PixelFormat::bgra8, kW, kH};
  RenderRequest req;
  req.layers = layers;
  req.output = out_desc;
  req.output_color = working_color();

  auto live = yacut::core::sync_wait(renderer.compositor_renderer()->render(req, VideoToken{}));
  ASSERT_TRUE(live.has_value());
  ASSERT_TRUE(live.value().frame.valid());

  // 从同一纹理池借出并归还一个临时缓冲，确定性地在空闲链表中留存槽位（避免异步 watcher 竞态）。
  auto& out_pool = renderer.context().texture_pool(out_desc);
  {
    yacut::core::BufferHandle idle_handle = out_pool.acquire();
    ASSERT_TRUE(idle_handle.valid());
  }
  EXPECT_TRUE(out_pool.retained_count() >= 1U);

  renderer.trim_caches();
  EXPECT_EQ(out_pool.retained_count(), 0U);

  // 已借出的 live 帧不受 trim_caches 影响，可继续正确回读。
  const auto px = readback_texture(renderer, live.value().frame, kW, kH);
  ASSERT_EQ(px.size(), static_cast<std::size_t>(kW) * kH * 4U);
  EXPECT_NEAR(px[0], 40, 2);
  EXPECT_NEAR(px[1], 150, 2);
  EXPECT_NEAR(px[2], 210, 2);
  EXPECT_EQ(px[3], 255);

  // trim_caches 之后仍可继续正常导入与渲染。
  auto after_trim =
      yacut::core::sync_wait(renderer.compositor_renderer()->render(req, VideoToken{}));
  ASSERT_TRUE(after_trim.has_value());
  ASSERT_TRUE(after_trim.value().frame.valid());
}

TEST(VulkanRenderer, DeviceLostStatePropagatesExplicitErrorCode) {
  VulkanRenderer renderer;
  if (!renderer.valid()) {
    return;
  }

  auto& vk_ctx = renderer.vulkan_context();
  EXPECT_FALSE(vk_ctx.device_lost());

  std::vector<std::uint8_t> src(std::size_t{4} * 4U * 4U, 200);
  ExternalTexture ext;
  ext.native_handle = src.data();
  ext.kind = TextureKind::cpu_buffer;
  ext.format = PixelFormat::bgra8;
  ext.width = 4;
  ext.height = 4;
  ext.color = working_color();
  auto imported = vk_ctx.import_texture(ext);
  ASSERT_TRUE(imported.has_value());

  vk_ctx.mark_device_lost();
  EXPECT_TRUE(vk_ctx.device_lost());

  auto import_after_loss = vk_ctx.import_texture(ext);
  EXPECT_FALSE(import_after_loss.has_value());
  EXPECT_EQ(import_after_loss.error(), yacut::core::ErrorCode::device_lost);

  std::vector<std::uint8_t> dst(std::size_t{4} * 4U * 4U, 0);
  yacut::hal::ReadbackTarget target{dst.data(), 0, 4, 4, PixelFormat::bgra8};
  const yacut::core::Status rb_status = vk_ctx.readback(imported.value().frame, target);
  EXPECT_EQ(rb_status.error(), yacut::core::ErrorCode::device_lost);
}

TEST(VulkanRenderer, ConsecutiveGpuOpsBatchIntoSingleSubmitAndMatchPixels) {
  VulkanRenderer renderer;
  if (!renderer.valid()) {
    return;
  }

  constexpr std::uint32_t kW = 16;
  constexpr std::uint32_t kH = 16;
  std::vector<std::uint8_t> src(static_cast<std::size_t>(kW) * kH * 4U);
  for (std::size_t i = 0; i < static_cast<std::size_t>(kW) * kH; ++i) {
    src[i * 4 + 0] = 40;   // B
    src[i * 4 + 1] = 120;  // G
    src[i * 4 + 2] = 200;  // R
    src[i * 4 + 3] = 255;  // A
  }
  ExternalTexture ext;
  ext.native_handle = src.data();
  ext.kind = TextureKind::cpu_buffer;
  ext.format = PixelFormat::bgra8;
  ext.width = kW;
  ext.height = kH;
  ext.color = working_color();
  auto imported = renderer.context().import_texture(ext);
  ASSERT_TRUE(imported.has_value());

  renderer.reset_batch_stats();

  const bool has_clahe = (renderer.clahe_renderer() != nullptr);
  const std::uint64_t expected_ops = has_clahe ? 5U : 4U;

  auto chain_task = [&]() -> yacut::core::Task<yacut::core::Expected<FrameRef>> {
    co_await yacut::core::schedule_on(renderer.context().executor());

    // Pass 1: ColorConvert (BGRA8 -> BGRA8 native_texture)
    ColorConvertRequest cc_req;
    cc_req.input = imported.value().frame;
    cc_req.output_width = kW;
    cc_req.output_height = kH;
    cc_req.output_format = PixelFormat::bgra8;
    cc_req.output_color = working_color();
    auto r1 = co_await renderer.color_convert_renderer()->render(cc_req, VideoToken{});
    if (!r1.has_value()) {
      co_return r1.error();
    }

    // Pass 2: ColorGrade (identity WB)
    yacut::hal::ColorGradeRequest cg_req;
    cg_req.input = r1.value().frame;
    cg_req.output = TextureDescriptor{TextureKind::native_texture, PixelFormat::bgra8, kW, kH};
    cg_req.output_color = working_color();
    cg_req.apply_wb = true;
    cg_req.wb_gain = {1.0F, 1.0F, 1.0F};
    auto r2 = co_await renderer.color_grade_renderer()->render(cg_req, VideoToken{});
    if (!r2.has_value()) {
      co_return r2.error();
    }

    // Pass 3: ColorGrade (identity levels)
    cg_req.input = r2.value().frame;
    cg_req.apply_wb = false;
    cg_req.apply_levels = true;
    auto r3 = co_await renderer.color_grade_renderer()->render(cg_req, VideoToken{});
    if (!r3.has_value()) {
      co_return r3.error();
    }

    FrameRef cur = r3.value().frame;

    // Pass 4 (optional): CLAHE with strength=0 (verifies RenderPass -> Compute barrier inside batch)
    if (has_clahe) {
      yacut::hal::ClaheRequest clahe_req;
      clahe_req.input = cur;
      clahe_req.output = TextureDescriptor{TextureKind::native_texture, PixelFormat::bgra8, kW, kH};
      clahe_req.output_color = working_color();
      clahe_req.strength = 0.0F;
      auto r4 = co_await renderer.clahe_renderer()->render(clahe_req, VideoToken{});
      if (!r4.has_value()) {
        co_return r4.error();
      }
      cur = r4.value().frame;
    }

    // Pass 5: Compositor (1 layer, native_texture)
    RenderLayer layer;
    layer.texture = cur;
    std::array<RenderLayer, 1> layers{layer};
    RenderRequest comp_req;
    comp_req.layers = layers;
    comp_req.output = TextureDescriptor{TextureKind::native_texture, PixelFormat::bgra8, kW, kH};
    comp_req.output_color = working_color();
    auto r5 = co_await renderer.compositor_renderer()->render(comp_req, VideoToken{});
    if (!r5.has_value()) {
      co_return r5.error();
    }
    co_return r5.value().frame;
  };

  auto final_frame = yacut::core::sync_wait(chain_task());
  ASSERT_TRUE(final_frame.has_value());
  ASSERT_TRUE(final_frame.value().valid());

  const auto stats = renderer.batch_stats();
  EXPECT_EQ(stats.batched_ops_count, expected_ops);
  EXPECT_EQ(stats.submit_count, 1U);
  EXPECT_EQ(stats.idle_flush_count, 1U);

  const auto px = readback_texture(renderer, final_frame.value(), kW, kH);
  ASSERT_EQ(px.size(), static_cast<std::size_t>(kW) * kH * 4U);
  EXPECT_NEAR(px[0], 40, 3);
  EXPECT_NEAR(px[1], 120, 3);
  EXPECT_NEAR(px[2], 200, 3);
  EXPECT_EQ(px[3], 255);

  // Two consecutive CLAHE passes must force-flush between them to avoid scratch WAR hazards.
  if (has_clahe) {
    renderer.reset_batch_stats();
    auto double_clahe = [&]() -> yacut::core::Task<yacut::core::Expected<FrameRef>> {
      co_await yacut::core::schedule_on(renderer.context().executor());
      yacut::hal::ClaheRequest req;
      req.input = final_frame.value();
      req.output = TextureDescriptor{TextureKind::native_texture, PixelFormat::bgra8, kW, kH};
      req.output_color = working_color();
      req.strength = 0.0F;
      auto c1 = co_await renderer.clahe_renderer()->render(req, VideoToken{});
      if (!c1.has_value()) {
        co_return c1.error();
      }
      req.input = c1.value().frame;
      auto c2 = co_await renderer.clahe_renderer()->render(req, VideoToken{});
      if (!c2.has_value()) {
        co_return c2.error();
      }
      co_return c2.value().frame;
    };
    auto clahe_out = yacut::core::sync_wait(double_clahe());
    ASSERT_TRUE(clahe_out.has_value());
    const auto cstats = renderer.batch_stats();
    EXPECT_EQ(cstats.batched_ops_count, 2U);
    EXPECT_EQ(cstats.submit_count, 2U);
    EXPECT_TRUE(cstats.forced_flush_count >= 1U);
    const auto cpx = readback_texture(renderer, clahe_out.value(), kW, kH);
    EXPECT_NEAR(cpx[0], 40, 4);
    EXPECT_NEAR(cpx[1], 120, 4);
    EXPECT_NEAR(cpx[2], 200, 4);
  }
}

TEST(VulkanRenderer, IdleDrainFlushesImmediatelyWithoutStallingBehindSlowNonGpuOp) {
  VulkanRenderer renderer;
  if (!renderer.valid()) {
    return;
  }

  constexpr std::uint32_t kW = 8;
  constexpr std::uint32_t kH = 8;
  std::vector<std::uint8_t> src(static_cast<std::size_t>(kW) * kH * 4U);
  for (std::size_t i = 0; i < static_cast<std::size_t>(kW) * kH; ++i) {
    src[i * 4 + 0] = 80;
    src[i * 4 + 1] = 160;
    src[i * 4 + 2] = 240;
    src[i * 4 + 3] = 255;
  }
  ExternalTexture ext;
  ext.native_handle = src.data();
  ext.kind = TextureKind::cpu_buffer;
  ext.format = PixelFormat::bgra8;
  ext.width = kW;
  ext.height = kH;
  ext.color = working_color();
  auto imported = renderer.context().import_texture(ext);
  ASSERT_TRUE(imported.has_value());

  renderer.reset_batch_stats();

  std::mutex gate_mu;
  std::condition_variable gate_cv;
  bool slow_op_entered = false;
  bool release_slow_op = false;
  std::thread slow_worker;

  auto gated_task = [&]() -> yacut::core::Task<yacut::core::Expected<FrameRef>> {
    co_await yacut::core::schedule_on(renderer.context().executor());

    // Op1 + Op2 run consecutively on the GPU strand.
    ColorConvertRequest cc_req;
    cc_req.input = imported.value().frame;
    cc_req.output_width = kW;
    cc_req.output_height = kH;
    cc_req.output_format = PixelFormat::bgra8;
    cc_req.output_color = working_color();
    auto r1 = co_await renderer.color_convert_renderer()->render(cc_req, VideoToken{});
    if (!r1.has_value()) {
      co_return r1.error();
    }

    RenderLayer layer;
    layer.texture = r1.value().frame;
    std::array<RenderLayer, 1> layers{layer};
    RenderRequest comp_req;
    comp_req.layers = layers;
    comp_req.output = TextureDescriptor{TextureKind::native_texture, PixelFormat::bgra8, kW, kH};
    comp_req.output_color = working_color();
    auto r2 = co_await renderer.compositor_renderer()->render(comp_req, VideoToken{});
    if (!r2.has_value()) {
      co_return r2.error();
    }

    // Suspend off the GPU strand onto a slow non-GPU worker thread.
    // The GPU strand queue is now empty, so idle-drain MUST flush Op1+Op2 immediately.
    auto slow_done = std::make_shared<yacut::core::CallbackAwaiter>(&renderer.context().executor());
    slow_worker = std::thread([&gate_mu, &gate_cv, &slow_op_entered, &release_slow_op, slow_done]() {
      {
        std::unique_lock<std::mutex> lock(gate_mu);
        slow_op_entered = true;
        gate_cv.notify_all();
        gate_cv.wait(lock, [&release_slow_op]() { return release_slow_op; });
      }
      slow_done->complete();
    });
    co_await *slow_done;

    // Op3 runs after the slow non-GPU op finishes.
    layer.texture = r2.value().frame;
    auto r3 = co_await renderer.compositor_renderer()->render(comp_req, VideoToken{});
    if (!r3.has_value()) {
      co_return r3.error();
    }
    co_return r3.value().frame;
  };

  yacut::core::Expected<FrameRef> task_result = yacut::core::ErrorCode::not_ready;
  std::thread runner([&]() { task_result = yacut::core::sync_wait(gated_task()); });

  // Wait until the slow non-GPU op has started (Op1+Op2 are done, Op3 has NOT started).
  {
    std::unique_lock<std::mutex> lock(gate_mu);
    ASSERT_TRUE(gate_cv.wait_for(lock, std::chrono::seconds(5),
                                 [&slow_op_entered]() { return slow_op_entered; }));
  }

  // Verify idle-drain flushes Op1+Op2 while the slow non-GPU op is still blocked.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  yacut::platform::vulkan::VulkanBatchStats mid_stats{};
  while (std::chrono::steady_clock::now() < deadline) {
    mid_stats = renderer.batch_stats();
    if (mid_stats.idle_flush_count >= 1U) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  EXPECT_EQ(mid_stats.batched_ops_count, 2U);
  EXPECT_EQ(mid_stats.submit_count, 1U);
  EXPECT_EQ(mid_stats.idle_flush_count, 1U);

  // Release the slow non-GPU op so Op3 can run and flush.
  {
    std::lock_guard<std::mutex> lock(gate_mu);
    release_slow_op = true;
  }
  gate_cv.notify_all();

  runner.join();
  if (slow_worker.joinable()) {
    slow_worker.join();
  }

  ASSERT_TRUE(task_result.has_value());
  const auto end_stats = renderer.batch_stats();
  EXPECT_EQ(end_stats.batched_ops_count, 3U);
  EXPECT_EQ(end_stats.submit_count, 2U);
  EXPECT_EQ(end_stats.idle_flush_count, 2U);

  const auto px = readback_texture(renderer, task_result.value(), kW, kH);
  ASSERT_EQ(px.size(), static_cast<std::size_t>(kW) * kH * 4U);
  EXPECT_NEAR(px[0], 80, 3);
  EXPECT_NEAR(px[1], 160, 3);
  EXPECT_NEAR(px[2], 240, 3);
  EXPECT_EQ(px[3], 255);
}

TEST(VulkanRenderer, ReadbackWaitCpuCpuBufferErrorAndTeardownFlushCleanly) {
  constexpr std::uint32_t kW = 8;
  constexpr std::uint32_t kH = 8;
  std::vector<std::uint8_t> src(static_cast<std::size_t>(kW) * kH * 4U);
  for (std::size_t i = 0; i < static_cast<std::size_t>(kW) * kH; ++i) {
    src[i * 4 + 0] = 55;
    src[i * 4 + 1] = 135;
    src[i * 4 + 2] = 215;
    src[i * 4 + 3] = 255;
  }

  {
    VulkanRenderer renderer;
    if (!renderer.valid()) {
      return;
    }

    ExternalTexture ext;
    ext.native_handle = src.data();
    ext.kind = TextureKind::cpu_buffer;
    ext.format = PixelFormat::bgra8;
    ext.width = kW;
    ext.height = kH;
    ext.color = working_color();
    auto imported = renderer.context().import_texture(ext);
    ASSERT_TRUE(imported.has_value());

    renderer.reset_batch_stats();

    // 1) In-strand readback & wait_cpu while a batch is still open (before idle-drain).
    struct BoundaryOutcome {
      bool ok = false;
      yacut::platform::vulkan::VulkanBatchStats before_rb{};
      yacut::platform::vulkan::VulkanBatchStats after_rb{};
      yacut::platform::vulkan::VulkanBatchStats before_wait{};
      yacut::platform::vulkan::VulkanBatchStats after_wait{};
      yacut::platform::vulkan::VulkanBatchStats cpu_stats{};
      std::array<std::uint8_t, 4> rb_pixel{};
      std::array<std::uint8_t, 4> cpu_pixel{};
      bool wait_ok = false;
      bool bad_failed = false;
      yacut::core::ErrorCode bad_err = yacut::core::ErrorCode::none;
    };

    auto boundary_task = [&]() -> yacut::core::Task<BoundaryOutcome> {
      BoundaryOutcome out{};
      co_await yacut::core::schedule_on(renderer.context().executor());

      RenderLayer layer;
      layer.texture = imported.value().frame;
      std::array<RenderLayer, 1> layers{layer};
      RenderRequest req;
      req.layers = layers;
      req.output = TextureDescriptor{TextureKind::native_texture, PixelFormat::bgra8, kW, kH};
      req.output_color = working_color();

      auto r1 = co_await renderer.compositor_renderer()->render(req, VideoToken{});
      if (!r1.has_value()) {
        co_return out;
      }
      // Still on strand: batch is open, not yet submitted.
      out.before_rb = renderer.batch_stats();

      // readback() must force-flush active batch cleanly without deadlock.
      std::vector<std::uint8_t> rb_px(static_cast<std::size_t>(kW) * kH * 4U, 0);
      yacut::hal::ReadbackTarget target{rb_px.data(), 0, kW, kH, PixelFormat::bgra8};
      if (!renderer.context().readback(r1.value().frame, target).ok()) {
        co_return out;
      }
      out.rb_pixel = {rb_px[0], rb_px[1], rb_px[2], rb_px[3]};
      out.after_rb = renderer.batch_stats();

      // Op2 followed by wait_cpu() while batch is open.
      auto r2 = co_await renderer.compositor_renderer()->render(req, VideoToken{});
      if (!r2.has_value()) {
        co_return out;
      }
      out.before_wait = renderer.batch_stats();
      out.wait_ok = renderer.context().wait_cpu(r2.value().frame.sync());
      out.after_wait = renderer.batch_stats();

      // 2) Async op + cpu_buffer sync op merge into 1 submit and flush synchronously.
      renderer.reset_batch_stats();
      ColorConvertRequest cc_req;
      cc_req.input = imported.value().frame;
      cc_req.output_width = kW;
      cc_req.output_height = kH;
      cc_req.output_format = PixelFormat::bgra8;
      cc_req.output_color = working_color();
      auto r3 = co_await renderer.color_convert_renderer()->render(cc_req, VideoToken{});
      if (!r3.has_value()) {
        co_return out;
      }

      RenderLayer cpu_layer;
      cpu_layer.texture = r3.value().frame;
      std::array<RenderLayer, 1> cpu_layers{cpu_layer};
      RenderRequest cpu_req;
      cpu_req.layers = cpu_layers;
      cpu_req.output = TextureDescriptor{TextureKind::cpu_buffer, PixelFormat::bgra8, kW, kH};
      cpu_req.output_color = working_color();
      auto r4 = co_await renderer.compositor_renderer()->render(cpu_req, VideoToken{});
      if (!r4.has_value()) {
        co_return out;
      }
      out.cpu_stats = renderer.batch_stats();

      const auto* gtex = r4.value().frame.as<GpuTexture>();
      if (gtex == nullptr || gtex->native_texture == nullptr) {
        co_return out;
      }
      const auto* cpu_px = static_cast<const std::uint8_t*>(gtex->native_texture);
      out.cpu_pixel = {cpu_px[0], cpu_px[1], cpu_px[2], cpu_px[3]};

      // 3) Error path after recording an async op leaves batch valid and flushes cleanly.
      auto r5 = co_await renderer.compositor_renderer()->render(req, VideoToken{});
      if (!r5.has_value()) {
        co_return out;
      }
      RenderRequest bad_req;
      bad_req.output = TextureDescriptor{TextureKind::native_texture, PixelFormat::bgra8, 0, 0};
      auto bad_res = co_await renderer.compositor_renderer()->render(bad_req, VideoToken{});
      out.bad_failed = !bad_res.has_value();
      if (out.bad_failed) {
        out.bad_err = bad_res.error();
      }
      out.ok = true;
      co_return out;
    };

    const BoundaryOutcome res = yacut::core::sync_wait(boundary_task());
    ASSERT_TRUE(res.ok);
    EXPECT_EQ(res.before_rb.batched_ops_count, 1U);
    EXPECT_EQ(res.before_rb.submit_count, 0U);
    EXPECT_NEAR(res.rb_pixel[0], 55, 3);
    EXPECT_NEAR(res.rb_pixel[1], 135, 3);
    EXPECT_NEAR(res.rb_pixel[2], 215, 3);
    EXPECT_EQ(res.rb_pixel[3], 255);
    EXPECT_EQ(res.after_rb.submit_count, 1U);
    EXPECT_EQ(res.after_rb.forced_flush_count, 1U);

    EXPECT_EQ(res.before_wait.submit_count, 1U);
    EXPECT_TRUE(res.wait_ok);
    EXPECT_EQ(res.after_wait.submit_count, 2U);
    EXPECT_EQ(res.after_wait.forced_flush_count, 2U);

    EXPECT_EQ(res.cpu_stats.batched_ops_count, 2U);
    EXPECT_EQ(res.cpu_stats.submit_count, 1U);
    EXPECT_EQ(res.cpu_stats.forced_flush_count, 1U);
    EXPECT_NEAR(res.cpu_pixel[0], 55, 3);
    EXPECT_NEAR(res.cpu_pixel[1], 135, 3);
    EXPECT_NEAR(res.cpu_pixel[2], 215, 3);
    EXPECT_EQ(res.cpu_pixel[3], 255);

    EXPECT_TRUE(res.bad_failed);
    EXPECT_EQ(res.bad_err, yacut::core::ErrorCode::invalid_argument);
    // Renderer destructor tears down cleanly after all batches & fences.
  }
}
