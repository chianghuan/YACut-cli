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
#include "support/gpu_renderer_conformance.hpp"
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

namespace gpu = yacut::test::gpu_conformance;
using gpu::readback_texture;
using gpu::working_color;

}  // namespace

TEST(MetalRenderer, ConvertsNv12AndYuv420pLimitedAndFullRangeToBgra8) {
  MetalRenderer renderer;
  if (!renderer.valid()) {
    return;
  }
  gpu::expect_nv12_and_yuv420_conversion(renderer);
}

TEST(MetalRenderer, ConvertsDisplayP3PrimariesToBt709PreservingGray) {
  MetalRenderer renderer;
  if (!renderer.valid()) {
    return;
  }
  gpu::expect_p3_to_bt709_preserving_gray(renderer, /*verify_oetf=*/true);
}

TEST(MetalRenderer, AppliesOrientationRotationAndFlipInSinglePass) {
  MetalRenderer renderer;
  if (!renderer.valid()) {
    return;
  }
  gpu::expect_orientation_rotation_and_flip(renderer, /*verify_flip=*/false);
}

TEST(MetalRenderer, ComposesMultipleLayersWithTransformOpacityAndBlendModes) {
  MetalRenderer renderer;
  if (!renderer.valid()) {
    return;
  }
  gpu::expect_compositor_blend_modes(renderer);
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
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(4) * 4U * 4U);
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
  std::vector<std::uint8_t> srgb_out(static_cast<std::size_t>(4) * 4U * 4U, 0);
  ReadbackTarget rb_srgb{srgb_out.data(), 16, 4, 4, PixelFormat::bgra8, nullptr, 0,
                         ColorInfo{ColorPrimaries::bt709, TransferFunction::srgb,
                                   MatrixCoefficients::identity, ColorRange::full, BitDepth::bit8}};
  ASSERT_TRUE(renderer.context().readback(comp.value().frame, rb_srgb).ok());
  EXPECT_NEAR(srgb_out[0], 188, 3);
  EXPECT_NEAR(srgb_out[1], 188, 3);
  EXPECT_NEAR(srgb_out[2], 188, 3);
  EXPECT_EQ(srgb_out[3], 255);

  // 4) GPU Compute 回读 rgba16f -> NV12 (BT.709 limited)：linear 0.5 -> BT.709 ~0.705 -> Y ≈ 16 + 219*0.705 ≈ 170, U/V ≈ 128。
  std::vector<std::uint8_t> y_plane(static_cast<std::size_t>(4) * 4U, 0);
  std::vector<std::uint8_t> uv_plane(static_cast<std::size_t>(2) * 2U * 2U, 0);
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
  std::vector<std::uint8_t> buf(static_cast<std::size_t>(4) * 4U * 4U);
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
