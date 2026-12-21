// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// 后端一致性断言集：Metal / Vulkan 两个渲染后端必须满足相同的色彩、朝向与合成语义。
//
// 为什么抽出来：两个测试文件原本各自复制了一份完全相同的用例体（约 1900 tokens），
// 改一处漏一处会导致「只有一个后端被验证」的隐性缺口。这里用模板参数化后端类型，
// 让被测语义只有一份定义，新增后端只需在测试文件里加一个薄封装。

#ifndef YACUT_TESTS_SUPPORT_GPU_RENDERER_CONFORMANCE_HPP
#define YACUT_TESTS_SUPPORT_GPU_RENDERER_CONFORMANCE_HPP

#include <array>
#include <cstdint>
#include <vector>

#include "support/test_framework.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/runtime/video_token.hpp"
#include "yacut/hal/renderer.hpp"

namespace yacut::test::gpu_conformance {

using core::FrameRef;
using core::VideoToken;
using hal::BitDepth;
using hal::BlendMode;
using hal::ColorConvertRequest;
using hal::ColorInfo;
using hal::ColorPrimaries;
using hal::ColorRange;
using hal::ExternalTexture;
using hal::GpuTexture;
using hal::MatrixCoefficients;
using hal::PixelFormat;
using hal::RenderLayer;
using hal::RenderRequest;
using hal::TextureDescriptor;
using hal::TextureKind;
using hal::TransferFunction;

inline ColorInfo working_color() {
  return ColorInfo{ColorPrimaries::bt709, TransferFunction::sdr, MatrixCoefficients::identity,
                   ColorRange::full, BitDepth::bit8};
}

// 把单张工作空间 native_texture 1:1 渲染到 cpu_buffer 读回像素。
template <typename Renderer>
std::vector<std::uint8_t> readback_texture(Renderer& renderer, const FrameRef& native_frame,
                                           std::uint32_t w, std::uint32_t h) {
  std::array<RenderLayer, 1> layers;
  layers[0].texture = native_frame;
  layers[0].opacity = 1.0F;
  layers[0].blend = BlendMode::source_over;
  RenderRequest req;
  req.layers = layers;
  req.output = TextureDescriptor{TextureKind::cpu_buffer, PixelFormat::bgra8, w, h};
  req.output_color = working_color();
  auto res = core::sync_wait(renderer.compositor_renderer()->render(req, VideoToken{}));
  if (!res) {
    return {};
  }
  const auto* tex = res.value().frame.template as<GpuTexture>();
  const auto* px = static_cast<const std::uint8_t*>(tex->native_texture);
  return std::vector<std::uint8_t>(px, px + static_cast<std::size_t>(w) * h * 4U);
}

// NV12 BT.709 limited 与 YUV420P full range 都必须正确映射到 BGRA8。
template <typename Renderer>
void expect_nv12_and_yuv420_conversion(Renderer& renderer) {
  // 1) NV12 BT.709 limited 纯红 (Y=63, U=102, V=240) → BGRA ≈ (0, 0, 255, 255)
  const std::uint32_t w = 8;
  const std::uint32_t h = 4;
  const std::size_t luma_size = static_cast<std::size_t>(w) * h;
  std::vector<std::uint8_t> nv12(luma_size + luma_size / 2U, 0);
  std::fill(nv12.begin(), nv12.begin() + static_cast<std::ptrdiff_t>(luma_size), 63);
  for (std::size_t i = luma_size; i + 1 < nv12.size(); i += 2) {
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
  auto converted = core::sync_wait(renderer.render(creq, VideoToken{}));
  ASSERT_TRUE(converted.has_value());

  const auto px = readback_texture(renderer, converted.value().frame, w, h);
  ASSERT_EQ(px.size(), static_cast<std::size_t>(w * h * 4));
  EXPECT_NEAR(px[0], 0, 4);    // B
  EXPECT_NEAR(px[1], 0, 4);    // G
  EXPECT_NEAR(px[2], 255, 4);  // R
  EXPECT_EQ(px[3], 255);       // A

  // 2) YUV420P full range (Y=16, U=128, V=128) → BGRA ≈ (16, 16, 16, 255) 不压黑
  std::vector<std::uint8_t> yuv420(luma_size * 3U / 2U, 128);
  std::fill(yuv420.begin(), yuv420.begin() + static_cast<std::ptrdiff_t>(luma_size), 16);
  ext.native_handle = yuv420.data();
  ext.format = PixelFormat::yuv420p;
  ext.color.range = ColorRange::full;
  auto imp2 = renderer.context().import_texture(ext);
  ASSERT_TRUE(imp2.has_value());
  creq.input = imp2.value().frame;
  auto conv2 = core::sync_wait(renderer.render(creq, VideoToken{}));
  ASSERT_TRUE(conv2.has_value());

  const auto px2 = readback_texture(renderer, conv2.value().frame, w, h);
  ASSERT_EQ(px2.size(), static_cast<std::size_t>(w * h * 4));
  EXPECT_NEAR(px2[0], 16, 2);
  EXPECT_NEAR(px2[1], 16, 2);
  EXPECT_NEAR(px2[2], 16, 2);
  EXPECT_EQ(px2[3], 255);
}

// Display P3 原色转换到 BT.709 时必须保持 D65 中性灰不变。
// verify_oetf：额外校验 sRGB 与 BT.709 传递函数的数值差异（各后端测试覆盖范围不同，由调用方决定）。
template <typename Renderer>
void expect_p3_to_bt709_preserving_gray(Renderer& renderer, bool verify_oetf) {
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
  auto converted = core::sync_wait(renderer.render(creq, VideoToken{}));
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
  if (!verify_oetf) {
    return;
  }
  creq.output_color.transfer = TransferFunction::sdr;
  auto converted_709 = core::sync_wait(renderer.render(creq, VideoToken{}));
  ASSERT_TRUE(converted_709.has_value());
  const auto px709 = readback_texture(renderer, converted_709.value().frame, 2, 1);
  ASSERT_EQ(px709.size(), static_cast<std::size_t>(8));
  EXPECT_NEAR(px709[0], 115, 2);
  EXPECT_NEAR(px709[1], 115, 2);
  EXPECT_NEAR(px709[2], 115, 2);
}

// 单趟内完成的朝向变换（旋转 + 可选水平翻转）必须与 CPU 参考语义一致。
template <typename Renderer>
void expect_orientation_rotation_and_flip(Renderer& renderer, bool verify_flip) {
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
  auto converted = core::sync_wait(renderer.render(creq, VideoToken{}));
  ASSERT_TRUE(converted.has_value());

  const auto px = readback_texture(renderer, converted.value().frame, 2, 2);
  ASSERT_EQ(px.size(), static_cast<std::size_t>(16));
  // (0,0) = Blue
  EXPECT_NEAR(px[0], 255, 2);
  EXPECT_NEAR(px[2], 0, 2);
  // (1,0) = Red
  EXPECT_NEAR(px[4], 0, 2);
  EXPECT_NEAR(px[6], 255, 2);

  if (!verify_flip) {
    return;
  }
  // 水平翻转（0°）：原左上红(0,0) ↔ 原右上绿(1,0)
  creq.rotation_cw = 0;
  creq.flip_horizontal = true;
  auto flipped = core::sync_wait(renderer.render(creq, VideoToken{}));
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

// 多图层合成：source_over / add / multiply 三种混合模式与不透明度必须给出相同的像素结果。
template <typename Renderer>
void expect_compositor_blend_modes(Renderer& renderer) {
  auto make_solid_tex = [&](std::uint8_t b, std::uint8_t g, std::uint8_t r, std::uint8_t a) {
    std::vector<std::uint8_t> data(static_cast<std::size_t>(4) * 4U * 4U);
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
  auto r1 = core::sync_wait(renderer.compositor_renderer()->render(req, VideoToken{}));
  ASSERT_TRUE(r1.has_value());
  const auto* p1 = static_cast<const std::uint8_t*>(r1.value().frame.template as<GpuTexture>()->native_texture);
  EXPECT_NEAR(p1[0], 50, 2);
  EXPECT_NEAR(p1[1], 50, 2);
  EXPECT_NEAR(p1[2], 150, 2);

  // 2) add, opacity = 0.5 → R = 100 + 100 = 200, G/B = 100
  layers[1].blend = BlendMode::add;
  auto r2 = core::sync_wait(renderer.compositor_renderer()->render(req, VideoToken{}));
  ASSERT_TRUE(r2.has_value());
  const auto* p2 = static_cast<const std::uint8_t*>(r2.value().frame.template as<GpuTexture>()->native_texture);
  EXPECT_NEAR(p2[0], 100, 2);
  EXPECT_NEAR(p2[2], 200, 2);

  // 3) multiply, opacity = 1.0 → R = 100 * (200/255) ≈ 78, G/B = 0
  layers[1].opacity = 1.0F;
  layers[1].blend = BlendMode::multiply;
  auto r3 = core::sync_wait(renderer.compositor_renderer()->render(req, VideoToken{}));
  ASSERT_TRUE(r3.has_value());
  const auto* p3 = static_cast<const std::uint8_t*>(r3.value().frame.template as<GpuTexture>()->native_texture);
  EXPECT_NEAR(p3[0], 0, 2);
  EXPECT_NEAR(p3[2], 78, 3);
}

}  // namespace yacut::test::gpu_conformance

#endif  // YACUT_TESTS_SUPPORT_GPU_RENDERER_CONFORMANCE_HPP
