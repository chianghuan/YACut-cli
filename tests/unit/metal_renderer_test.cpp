// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <array>
#include <cstdint>
#include <vector>

#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/core/runtime/video_result.hpp"
#include "yacut/core/runtime/video_token.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/platform/apple/metal_renderer.hpp"
#include "support/test_framework.hpp"

namespace {

using yacut::core::BufferHandle;
using yacut::core::FrameBufferPool;
using yacut::core::FrameRef;
using yacut::core::ExecStatus;
using yacut::core::VideoResult;
using yacut::core::VideoToken;
using yacut::hal::AlphaMode;
using yacut::hal::BitDepth;
using yacut::hal::BlendMode;
using yacut::hal::ReadbackTarget;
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
using yacut::platform::apple::MetalRenderer;

ColorInfo working_color() {
  return ColorInfo{ColorPrimaries::bt709, TransferFunction::sdr, MatrixCoefficients::identity,
                   ColorRange::full, BitDepth::bit8};
}

// 辅助：用 MetalRenderer 把单张工作空间 native_texture 1:1 渲染到 cpu_buffer 读回像素。
std::vector<std::uint8_t> readback_texture(MetalRenderer& renderer, const FrameRef& native_frame,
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

TEST(MetalRenderer, ConvertsNv12AndYuv420pLimitedAndFullRangeToBgra8) {
  MetalRenderer renderer;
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

TEST(MetalRenderer, ConvertsDisplayP3PrimariesToBt709PreservingGray) {
  MetalRenderer renderer;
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
  // 同传递函数（sRGB -> sRGB）下验证纯原色映射保持 D65 中性灰不变。
  creq.output_color.transfer = TransferFunction::srgb;
  auto converted = yacut::core::sync_wait(renderer.render(creq, VideoToken{}));
  ASSERT_TRUE(converted.has_value());

  const auto px = readback_texture(renderer, converted.value().frame, 2, 1);
  ASSERT_EQ(px.size(), static_cast<std::size_t>(8));
  // 像素0：D65 中性灰保持不变
  EXPECT_NEAR(px[0], 128, 2);
  EXPECT_NEAR(px[1], 128, 2);
  EXPECT_NEAR(px[2], 128, 2);
  // 像素1：P3 饱和红映射到更窄的 BT.709，R 明显提高（> 220）
  EXPECT_TRUE(px[6] > 220);

  // 精确区分 sRGB vs BT.709 传递函数：sRGB 128 (lin≈0.216) 经 BT.709 OETF 应为 ~115。
  creq.output_color.transfer = TransferFunction::sdr;
  auto converted_709 = yacut::core::sync_wait(renderer.render(creq, VideoToken{}));
  ASSERT_TRUE(converted_709.has_value());
  const auto px709 = readback_texture(renderer, converted_709.value().frame, 2, 1);
  ASSERT_EQ(px709.size(), static_cast<std::size_t>(8));
  EXPECT_NEAR(px709[0], 115, 2);
  EXPECT_NEAR(px709[1], 115, 2);
  EXPECT_NEAR(px709[2], 115, 2);
}

TEST(MetalRenderer, AppliesOrientationRotationAndFlipInSinglePass) {
  MetalRenderer renderer;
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
}

TEST(MetalRenderer, ComposesMultipleLayersWithTransformOpacityAndBlendModes) {
  MetalRenderer renderer;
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
  const auto* p1 = static_cast<const std::uint8_t*>(r1.value().frame.as<GpuTexture>()->native_texture);
  EXPECT_NEAR(p1[0], 50, 2);
  EXPECT_NEAR(p1[1], 50, 2);
  EXPECT_NEAR(p1[2], 150, 2);

  // 2) add, opacity = 0.5 → R = 100 + 100 = 200, G/B = 100
  layers[1].blend = BlendMode::add;
  auto r2 = yacut::core::sync_wait(renderer.compositor_renderer()->render(req, VideoToken{}));
  ASSERT_TRUE(r2.has_value());
  const auto* p2 = static_cast<const std::uint8_t*>(r2.value().frame.as<GpuTexture>()->native_texture);
  EXPECT_NEAR(p2[0], 100, 2);
  EXPECT_NEAR(p2[2], 200, 2);

  // 3) multiply, opacity = 1.0 → R = 100 * (200/255) ≈ 78, G/B = 0
  layers[1].opacity = 1.0F;
  layers[1].blend = BlendMode::multiply;
  auto r3 = yacut::core::sync_wait(renderer.compositor_renderer()->render(req, VideoToken{}));
  ASSERT_TRUE(r3.has_value());
  const auto* p3 = static_cast<const std::uint8_t*>(r3.value().frame.as<GpuTexture>()->native_texture);
  EXPECT_NEAR(p3[0], 0, 2);
  EXPECT_NEAR(p3[2], 78, 3);
}

TEST(MetalRenderer, Rgba16fLinearWorkingSpaceBlendsLinearlyAndReadsBackNv12) {
  MetalRenderer renderer;
  if (!renderer.valid()) {
    return;
  }

  // 1) 验证能力声明包含 rgba16f 与 linear。
  const auto caps = renderer.compositor_renderer()->query_capabilities();
  bool has_f16 = false;
  bool has_linear = false;
  for (auto fmt : caps.supported_output_formats) {
    if (fmt == PixelFormat::rgba16f) has_f16 = true;
  }
  for (auto tf : caps.supported_transfer_functions) {
    if (tf == TransferFunction::linear) has_linear = true;
  }
  EXPECT_TRUE(has_f16);
  EXPECT_TRUE(has_linear);

  // 2) 白底 (255,255,255) 与黑底 (0,0,0) 在 rgba16f 线性工作空间做 50% source_over：
  //    线性 0.5 经 sRGB OETF 应约为 188（而非非线性混合的 128）！
  auto make_linear_f16_solid = [&](std::uint8_t b, std::uint8_t g, std::uint8_t r,
                                   std::uint8_t a) -> yacut::core::FrameRef {
    std::vector<std::uint8_t> buf(4 * 4 * 4);
    for (std::size_t i = 0; i < 16; ++i) {
      buf[i * 4 + 0] = b;
      buf[i * 4 + 1] = g;
      buf[i * 4 + 2] = r;
      buf[i * 4 + 3] = a;
    }
    ExternalTexture ext;
    ext.native_handle = buf.data();
    ext.kind = TextureKind::cpu_buffer;
    ext.format = PixelFormat::bgra8;
    ext.width = 4;
    ext.height = 4;
    ext.color = ColorInfo{ColorPrimaries::bt709, TransferFunction::srgb,
                          MatrixCoefficients::identity, ColorRange::full, BitDepth::bit8,
                          AlphaMode::straight};
    auto imp = renderer.context().import_texture(ext);
    if (!imp) return {};
    ColorConvertRequest creq;
    creq.input = imp.value().frame;
    creq.output_width = 4;
    creq.output_height = 4;
    creq.output_format = PixelFormat::rgba16f;
    creq.output_color = ColorInfo{ColorPrimaries::bt709, TransferFunction::linear,
                                  MatrixCoefficients::identity, ColorRange::full,
                                  BitDepth::float16, AlphaMode::premultiplied};
    auto conv = yacut::core::sync_wait(renderer.render(creq, VideoToken{}));
    return conv ? conv.value().frame : yacut::core::FrameRef{};
  };

  auto black_f16 = make_linear_f16_solid(0, 0, 0, 255);
  auto white_f16 = make_linear_f16_solid(255, 255, 255, 255);
  ASSERT_TRUE(black_f16.valid());
  ASSERT_TRUE(white_f16.valid());

  std::array<RenderLayer, 2> layers{};
  layers[0].texture = black_f16;
  layers[1].texture = white_f16;
  layers[1].opacity = 0.5F;
  layers[1].blend = BlendMode::source_over;

  RenderRequest req;
  req.layers = layers;
  req.output = TextureDescriptor{TextureKind::native_texture, PixelFormat::rgba16f, 4, 4};
  req.output_color = ColorInfo{ColorPrimaries::bt709, TransferFunction::linear,
                               MatrixCoefficients::identity, ColorRange::full, BitDepth::float16,
                               AlphaMode::premultiplied};
  auto comp = yacut::core::sync_wait(renderer.compositor_renderer()->render(req, VideoToken{}));
  ASSERT_TRUE(comp.has_value());

  // 3) GPU Compute 回读 rgba16f -> bgra8 (sRGB)：linear 0.5 -> sRGB ~188。
  std::vector<std::uint8_t> srgb_out(4 * 4 * 4, 0);
  ReadbackTarget rb_srgb{srgb_out.data(), 16, 4, 4, PixelFormat::bgra8, nullptr, 0,
                         ColorInfo{ColorPrimaries::bt709, TransferFunction::srgb,
                                   MatrixCoefficients::identity, ColorRange::full, BitDepth::bit8}};
  ASSERT_TRUE(renderer.context().readback(comp.value().frame, rb_srgb).ok());
  EXPECT_NEAR(srgb_out[0], 188, 3);
  EXPECT_NEAR(srgb_out[1], 188, 3);
  EXPECT_NEAR(srgb_out[2], 188, 3);
  EXPECT_EQ(srgb_out[3], 255);

  // 4) GPU Compute 回读 rgba16f -> NV12 (BT.709 limited)：linear 0.5 -> BT.709 ~0.705 -> Y ≈ 16 + 219*0.705 ≈ 170, U/V ≈ 128。
  std::vector<std::uint8_t> y_plane(4 * 4, 0);
  std::vector<std::uint8_t> uv_plane(2 * 2 * 2, 0);
  ReadbackTarget rb_nv12{
      y_plane.data(), 4, 4, 4, PixelFormat::nv12, uv_plane.data(), 4,
      ColorInfo{ColorPrimaries::bt709, TransferFunction::sdr, MatrixCoefficients::bt709,
                ColorRange::limited, BitDepth::bit8}};
  ASSERT_TRUE(renderer.context().readback(comp.value().frame, rb_nv12).ok());
  EXPECT_NEAR(y_plane[0], 170, 4);
  EXPECT_NEAR(uv_plane[0], 128, 2);
  EXPECT_NEAR(uv_plane[1], 128, 2);
}

TEST(MetalRenderer, PremultipliedTransparentCanvasPreservesAlpha) {
  MetalRenderer renderer;
  if (!renderer.valid()) {
    return;
  }

  // 半透明红色 (BGRA straight: 0, 0, 200, 128) 合成到透明画布 (clear_transparent = true)
  std::vector<std::uint8_t> buf(4 * 4 * 4);
  for (std::size_t i = 0; i < 16; ++i) {
    buf[i * 4 + 0] = 0;
    buf[i * 4 + 1] = 0;
    buf[i * 4 + 2] = 200;
    buf[i * 4 + 3] = 128;
  }
  ExternalTexture ext;
  ext.native_handle = buf.data();
  ext.kind = TextureKind::cpu_buffer;
  ext.format = PixelFormat::bgra8;
  ext.width = 4;
  ext.height = 4;
  ext.color = ColorInfo{ColorPrimaries::bt709, TransferFunction::sdr,
                        MatrixCoefficients::identity, ColorRange::full, BitDepth::bit8,
                        AlphaMode::straight};
  auto imp = renderer.context().import_texture(ext);
  ASSERT_TRUE(imp.has_value());

  std::array<RenderLayer, 1> layers{};
  layers[0].texture = imp.value().frame;
  layers[0].blend = BlendMode::source_over;

  RenderRequest req;
  req.layers = layers;
  req.output = TextureDescriptor{TextureKind::cpu_buffer, PixelFormat::bgra8, 4, 4};
  req.output_color = working_color();
  req.clear_transparent = true;
  auto res = yacut::core::sync_wait(renderer.compositor_renderer()->render(req, VideoToken{}));
  ASSERT_TRUE(res.has_value());
  const auto* p = static_cast<const std::uint8_t*>(res.value().frame.as<GpuTexture>()->native_texture);
  // Premultiplied 输出：R ≈ 200 * (128/255) ≈ 100，A ≈ 128（而非不透明 255）。
  EXPECT_NEAR(p[0], 0, 2);
  EXPECT_NEAR(p[2], 100, 3);
  EXPECT_NEAR(p[3], 128, 2);
}
