// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <chrono>
#include <cstdint>
#include <memory>
#include <vector>

#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/runtime/video_token.hpp"
#include "yacut/hal/renderer.hpp"
#include "support/test_framework.hpp"

// mock 工厂函数：定义在 mock_renderer.cpp 的 yacut::hal 命名空间里。
// extern 声明放全局，避免落在 anonymous namespace 内变成 static 内部链接。
namespace yacut::hal {
std::unique_ptr<IRenderer> yacut_hal_create_mock_renderer(
    std::chrono::nanoseconds fixed_latency);
}  // namespace yacut::hal

namespace {

using yacut::core::ErrorCode;
using yacut::core::Expected;
using yacut::core::VideoToken;
using yacut::hal::BitDepth;
using yacut::hal::ColorInfo;
using yacut::hal::ColorPrimaries;
using yacut::hal::ColorRange;
using yacut::hal::ExternalTexture;
using yacut::hal::GpuTexture;
using yacut::hal::IRenderer;
using yacut::hal::ImportedTexture;
using yacut::hal::MatrixCoefficients;
using yacut::hal::PixelFormat;
using yacut::hal::RenderLayer;
using yacut::hal::RenderRequest;
using yacut::hal::RenderResult;
using yacut::hal::TextureDescriptor;
using yacut::hal::TextureKind;
using yacut::hal::TransferFunction;

VideoToken make_token() {
  VideoToken token;
  token.context.id = 1;
  token.context.epoch = 7;
  token.timeline_ts = std::chrono::milliseconds(33);
  return token;
}

std::unique_ptr<IRenderer> make_renderer(
    std::chrono::nanoseconds fixed_latency = std::chrono::milliseconds(2)) {
  return yacut::hal::yacut_hal_create_mock_renderer(fixed_latency);
}

TextureDescriptor make_output(std::uint32_t width, std::uint32_t height,
                              PixelFormat format = PixelFormat::rgba8) {
  return TextureDescriptor{TextureKind::native_texture, format, width, height};
}

// HDR10 风格的色彩描述：BT.2020 + PQ + 10bit。
ColorInfo make_hdr_color() {
  ColorInfo color;
  color.primaries = ColorPrimaries::bt2020;
  color.transfer = TransferFunction::pq;
  color.matrix = MatrixCoefficients::bt2020_ncl;
  color.range = ColorRange::limited;
  color.bit_depth = BitDepth::bit10;
  return color;
}

bool contains_transfer(const yacut::hal::RendererCapabilities& caps, TransferFunction value) {
  for (const TransferFunction candidate : caps.supported_transfer_functions) {
    if (candidate == value) return true;
  }
  return false;
}

bool contains_format(const yacut::hal::RendererCapabilities& caps, PixelFormat value) {
  for (const PixelFormat candidate : caps.supported_output_formats) {
    if (candidate == value) return true;
  }
  return false;
}

}  // namespace

TEST(Renderer, CapabilitiesExposeFormatsAndLimits) {
  auto renderer = make_renderer();

  const auto caps = renderer->compositor_renderer()->query_capabilities();
  EXPECT_TRUE(caps.max_texture_width >= 1920);
  EXPECT_TRUE(caps.max_texture_height >= 1080);
  EXPECT_TRUE(caps.max_layer_count >= 2);
  EXPECT_TRUE(!caps.supported_output_formats.empty());
  EXPECT_TRUE(caps.supported_output_formats[0] == PixelFormat::rgba8);
}

TEST(Renderer, RenderRejectsZeroDimensionAndUnknownFormat) {
  auto renderer = make_renderer();
  std::vector<RenderLayer> layers(1);

  const auto render_with = [&](TextureDescriptor output) {
    RenderRequest request;
    request.layers = layers;
    request.output = output;
    return yacut::core::sync_wait(renderer->compositor_renderer()->render(request, make_token()));
  };

  EXPECT_EQ(render_with(make_output(0, 1080)).error(), ErrorCode::invalid_argument);
  EXPECT_EQ(render_with(make_output(1920, 0)).error(), ErrorCode::invalid_argument);
  EXPECT_EQ(render_with(make_output(1920, 1080, PixelFormat::unknown)).error(),
            ErrorCode::invalid_argument);
}

TEST(Renderer, MockProducesPlaceholderTextureWithMetadata) {
  auto renderer = make_renderer(std::chrono::milliseconds(5));

  // 两层输入：mock 不读取像素，只验证请求形状可被接受。
  std::vector<RenderLayer> layers(2);
  RenderRequest request;
  request.layers = layers;
  request.output = make_output(640, 360);
  request.pts = std::chrono::milliseconds(33);
  request.epoch = 7;

  Expected<RenderResult> result = yacut::core::sync_wait(renderer->compositor_renderer()->render(request, make_token()));
  ASSERT_TRUE(result.has_value());
  EXPECT_TRUE(result.value().frame.valid());
  EXPECT_EQ(result.value().completion_fence, static_cast<std::uint64_t>(0));
  EXPECT_EQ(result.value().render_latency, std::chrono::milliseconds(5));

  const auto* texture = result.value().frame.as<GpuTexture>();
  ASSERT_TRUE(texture != nullptr);
  EXPECT_EQ(texture->width, static_cast<std::uint32_t>(640));
  EXPECT_EQ(texture->height, static_cast<std::uint32_t>(360));
  EXPECT_TRUE(texture->format == PixelFormat::rgba8);
  EXPECT_TRUE(texture->kind == TextureKind::native_texture);
  EXPECT_TRUE(texture->completion_fence == 0);
}

TEST(Renderer, LayerCountBeyondCapabilityRejected) {
  auto renderer = make_renderer();

  std::vector<RenderLayer> layers(renderer->compositor_renderer()->query_capabilities().max_layer_count + 1);
  RenderRequest request;
  request.layers = layers;
  request.output = make_output(640, 360);

  Expected<RenderResult> result = yacut::core::sync_wait(renderer->compositor_renderer()->render(request, make_token()));
  EXPECT_FALSE(result.has_value());
  EXPECT_EQ(result.error(), ErrorCode::invalid_argument);
}

TEST(Renderer, TexturePoolsAreIsolatedByDescriptor) {
  auto renderer = make_renderer();
  auto& context = renderer->context();

  auto& small = context.texture_pool(
      TextureDescriptor{TextureKind::native_texture, PixelFormat::rgba8, 640, 360});
  auto& large = context.texture_pool(
      TextureDescriptor{TextureKind::native_texture, PixelFormat::rgba8, 1920, 1080});
  auto& small_again = context.texture_pool(
      TextureDescriptor{TextureKind::native_texture, PixelFormat::rgba8, 640, 360});

  // 不同池键不得混池；相同池键必须复用同一个池。
  EXPECT_TRUE(&small != &large);
  EXPECT_TRUE(&small == &small_again);
}

TEST(Renderer, ExternalTextureImportRejectsInvalidInput) {
  auto renderer = make_renderer();
  auto& context = renderer->context();

  ExternalTexture no_handle;
  no_handle.width = 64;
  no_handle.height = 64;
  EXPECT_EQ(context.import_texture(no_handle).error(), ErrorCode::invalid_argument);

  int dummy = 0;
  ExternalTexture zero_size;
  zero_size.native_handle = &dummy;
  zero_size.width = 0;
  zero_size.height = 64;
  EXPECT_EQ(context.import_texture(zero_size).error(), ErrorCode::invalid_argument);

  ExternalTexture cpu;
  cpu.native_handle = &dummy;
  cpu.kind = TextureKind::cpu_buffer;
  cpu.width = 64;
  cpu.height = 64;
  EXPECT_EQ(context.import_texture(cpu).error(), ErrorCode::unsupported_format);
}

TEST(Renderer, ExternalTextureImportWrapsHandleWithFence) {
  auto renderer = make_renderer();
  auto& context = renderer->context();

  int platform_handle = 0;
  ExternalTexture external;
  external.native_handle = &platform_handle;
  external.format = PixelFormat::nv12;
  external.width = 128;
  external.height = 72;

  Expected<ImportedTexture> imported = context.import_texture(external);
  ASSERT_TRUE(imported.has_value());
  EXPECT_TRUE(imported.value().frame.valid());
  EXPECT_EQ(imported.value().completion_fence, static_cast<std::uint64_t>(0));

  const auto* texture = imported.value().frame.as<GpuTexture>();
  ASSERT_TRUE(texture != nullptr);
  EXPECT_TRUE(texture->native_texture == &platform_handle);
  EXPECT_EQ(texture->width, static_cast<std::uint32_t>(128));
  EXPECT_EQ(texture->height, static_cast<std::uint32_t>(72));
  EXPECT_TRUE(texture->format == PixelFormat::nv12);
  EXPECT_TRUE(texture->kind == TextureKind::platform_buffer);
}

TEST(Renderer, CapabilitiesExposeHdrFormatsAndTransferFunctions) {
  auto renderer = make_renderer();
  const auto caps = renderer->compositor_renderer()->query_capabilities();

  // 10bit RGB 必须出现在能力里，否则调用方无法判定能否走 HDR 合成。
  EXPECT_TRUE(contains_format(caps, PixelFormat::rgb10a2));
  EXPECT_TRUE(contains_transfer(caps, TransferFunction::sdr));
  EXPECT_TRUE(contains_transfer(caps, TransferFunction::pq));
  EXPECT_TRUE(contains_transfer(caps, TransferFunction::hlg));
}

TEST(Renderer, HdrOutputTextureCarriesColorInfo) {
  auto renderer = make_renderer();

  std::vector<RenderLayer> layers(1);
  RenderRequest request;
  request.layers = layers;
  request.output = make_output(3840, 2160, PixelFormat::rgb10a2);
  request.output_color = make_hdr_color();
  request.pts = std::chrono::milliseconds(33);
  request.epoch = 7;

  Expected<RenderResult> result = yacut::core::sync_wait(renderer->compositor_renderer()->render(request, make_token()));
  ASSERT_TRUE(result.has_value());

  const auto* texture = result.value().frame.as<GpuTexture>();
  ASSERT_TRUE(texture != nullptr);
  EXPECT_TRUE(texture->format == PixelFormat::rgb10a2);
  EXPECT_TRUE(texture->color == request.output_color);
  EXPECT_TRUE(texture->color.hdr());
  EXPECT_EQ(texture->color.bit_depth, BitDepth::bit10);
}

TEST(Renderer, UnsupportedFormatAndTransferFunctionRejected) {
  auto renderer = make_renderer();
  std::vector<RenderLayer> layers(1);

  const auto render_with = [&](TextureDescriptor output, ColorInfo color) {
    RenderRequest request;
    request.layers = layers;
    request.output = output;
    request.output_color = color;
    return yacut::core::sync_wait(renderer->compositor_renderer()->render(request, make_token()));
  };

  // 已知格式但 mock 不产出：显式报错，调用方据此降级，而不是静默产出错误表面。
  EXPECT_EQ(render_with(make_output(1920, 1080, PixelFormat::rgba16f), ColorInfo{}).error(),
            ErrorCode::unsupported_format);
  EXPECT_EQ(render_with(make_output(1920, 1080, PixelFormat::p010), ColorInfo{}).error(),
            ErrorCode::unsupported_format);

  ColorInfo srgb_color;
  srgb_color.transfer = TransferFunction::srgb;
  EXPECT_EQ(render_with(make_output(1920, 1080), srgb_color).error(),
            ErrorCode::unsupported_format);
}

TEST(Renderer, ImportedTextureKeepsSourceColorInfo) {
  auto renderer = make_renderer();
  auto& context = renderer->context();

  int platform_handle = 0;
  ExternalTexture external;
  external.native_handle = &platform_handle;
  external.format = PixelFormat::p010;
  external.width = 1920;
  external.height = 1080;
  external.color = make_hdr_color();

  Expected<ImportedTexture> imported = context.import_texture(external);
  ASSERT_TRUE(imported.has_value());

  const auto* texture = imported.value().frame.as<GpuTexture>();
  ASSERT_TRUE(texture != nullptr);
  EXPECT_TRUE(texture->color == external.color);
  EXPECT_TRUE(texture->color.hdr());
}
