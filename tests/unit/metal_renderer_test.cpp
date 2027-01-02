// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "yacut/core/coroutine/callback_awaiter.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/executor/executor.hpp"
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

TEST(MetalRenderer, ConsecutiveGpuOpsBatchIntoSingleSubmitAndMatchPixels) {
  MetalRenderer renderer;
  if (!renderer.valid() || !renderer.metal_context().timeline_available()) {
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

    // Pass 3: CLAHE with strength=0 (verifies Render -> Compute -> Render inside one command buffer)
    yacut::hal::ClaheRequest clahe_req;
    clahe_req.input = r2.value().frame;
    clahe_req.output = TextureDescriptor{TextureKind::native_texture, PixelFormat::bgra8, kW, kH};
    clahe_req.output_color = working_color();
    clahe_req.strength = 0.0F;
    auto r3 = co_await renderer.clahe_renderer()->render(clahe_req, VideoToken{});
    if (!r3.has_value()) {
      co_return r3.error();
    }

    // Pass 4: Compositor (1 layer, native_texture)
    RenderLayer layer;
    layer.texture = r3.value().frame;
    std::array<RenderLayer, 1> layers{layer};
    RenderRequest comp_req;
    comp_req.layers = layers;
    comp_req.output = TextureDescriptor{TextureKind::native_texture, PixelFormat::bgra8, kW, kH};
    comp_req.output_color = working_color();
    auto r4 = co_await renderer.compositor_renderer()->render(comp_req, VideoToken{});
    if (!r4.has_value()) {
      co_return r4.error();
    }
    co_return r4.value().frame;
  };

  auto final_frame = yacut::core::sync_wait(chain_task());
  ASSERT_TRUE(final_frame.has_value());
  ASSERT_TRUE(final_frame.value().valid());

  const auto stats = renderer.batch_stats();
  EXPECT_EQ(stats.batched_ops_count, 4U);
  EXPECT_EQ(stats.submit_count, 1U);
  EXPECT_EQ(stats.idle_flush_count, 1U);

  const auto px = readback_texture(renderer, final_frame.value(), kW, kH);
  ASSERT_EQ(px.size(), static_cast<std::size_t>(kW) * kH * 4U);
  EXPECT_NEAR(px[0], 40, 3);
  EXPECT_NEAR(px[1], 120, 3);
  EXPECT_NEAR(px[2], 200, 3);
  EXPECT_EQ(px[3], 255);
}

TEST(MetalRenderer, IdleDrainFlushesImmediatelyWithoutStallingBehindSlowNonGpuOp) {
  MetalRenderer renderer;
  if (!renderer.valid() || !renderer.metal_context().timeline_available()) {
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

    layer.texture = r2.value().frame;
    auto r3 = co_await renderer.compositor_renderer()->render(comp_req, VideoToken{});
    if (!r3.has_value()) {
      co_return r3.error();
    }
    co_return r3.value().frame;
  };

  yacut::core::Expected<FrameRef> task_result = yacut::core::ErrorCode::not_ready;
  std::thread runner([&]() { task_result = yacut::core::sync_wait(gated_task()); });

  {
    std::unique_lock<std::mutex> lock(gate_mu);
    ASSERT_TRUE(gate_cv.wait_for(lock, std::chrono::seconds(5),
                                 [&slow_op_entered]() { return slow_op_entered; }));
  }

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  yacut::platform::apple::MetalBatchStats mid_stats{};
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

TEST(MetalRenderer, ReadbackWaitCpuCpuBufferErrorAndTeardownFlushCleanly) {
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
    MetalRenderer renderer;
    if (!renderer.valid() || !renderer.metal_context().timeline_available()) {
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

    struct BoundaryOutcome {
      bool ok = false;
      yacut::platform::apple::MetalBatchStats before_rb{};
      yacut::platform::apple::MetalBatchStats after_rb{};
      yacut::platform::apple::MetalBatchStats before_wait{};
      yacut::platform::apple::MetalBatchStats after_wait{};
      yacut::platform::apple::MetalBatchStats cpu_stats{};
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
      out.before_rb = renderer.batch_stats();

      std::vector<std::uint8_t> rb_px(static_cast<std::size_t>(kW) * kH * 4U, 0);
      ReadbackTarget target{rb_px.data(), 0, kW, kH, PixelFormat::bgra8};
      if (!renderer.context().readback(r1.value().frame, target).ok()) {
        co_return out;
      }
      out.rb_pixel = {rb_px[0], rb_px[1], rb_px[2], rb_px[3]};
      out.after_rb = renderer.batch_stats();

      auto r2 = co_await renderer.compositor_renderer()->render(req, VideoToken{});
      if (!r2.has_value()) {
        co_return out;
      }
      out.before_wait = renderer.batch_stats();
      out.wait_ok = renderer.context().wait_cpu(r2.value().frame.sync());
      out.after_wait = renderer.batch_stats();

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
  }
}
