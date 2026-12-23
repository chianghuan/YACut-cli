// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <array>
#include <cstddef>
#include <cstdint>
#include <thread>

#include "yacut/core/error.hpp"
#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/core/runtime/frame_ref.hpp"
#include "yacut/core/runtime/video_token.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/platform/apple/metal_renderer.hpp"
#include "yacut/platform/common/cpu_renderer.hpp"
#include "yacut/platform/macos/cocoa_surface.hpp"
#include "yacut/platform/macos/cocoa_window.hpp"
#include "yacut/platform/macos/coreaudio_output.hpp"
#include "support/test_framework.hpp"

namespace {

using yacut::core::BufferHandle;
using yacut::core::ErrorCode;
using yacut::core::FrameRef;
using yacut::core::VideoToken;
using yacut::hal::AudioOutputConfig;
using yacut::hal::GpuTexture;
using yacut::hal::PixelFormat;
using yacut::hal::TextureDescriptor;
using yacut::hal::TextureKind;
using yacut::platform::common::DesktopGpuContext;
using yacut::platform::macos::DesktopAudioOutput;
using yacut::platform::macos::DesktopPresenter;
using yacut::platform::macos::DesktopSurfaceConfig;
using yacut::platform::macos::DesktopVideoSurface;
using yacut::platform::macos::DesktopWindow;
using yacut::platform::macos::DesktopWindowConfig;
using yacut::platform::macos::ProgressOverlay;
using yacut::platform::macos::ScrubPhase;

FrameRef make_frame(DesktopGpuContext& context, TextureKind kind,
                    const std::array<std::uint8_t, 4>& bgra) {
  BufferHandle handle =
      context.texture_pool(TextureDescriptor{kind, PixelFormat::bgra8, 1, 1}).acquire();
  if (!handle.valid()) {
    return {};
  }
  auto* texture = handle.as<GpuTexture>();
  auto* pixels = static_cast<std::uint8_t*>(const_cast<void*>(texture->native_texture));
  pixels[0] = bgra[0];
  pixels[1] = bgra[1];
  pixels[2] = bgra[2];
  pixels[3] = bgra[3];
  return FrameRef(std::move(handle));
}

void expect_snapshot_pixel(const DesktopPresenter::Snapshot& snapshot,
                           const std::array<std::uint8_t, 4>& bgra) {
  ASSERT_EQ(snapshot.width, std::uint32_t{1});
  ASSERT_EQ(snapshot.height, std::uint32_t{1});
  ASSERT_EQ(snapshot.bgra.size(), std::size_t{4});
  for (std::size_t index = 0; index < 4; ++index) {
    EXPECT_EQ(snapshot.bgra[index], bgra[index]);
  }
}

}  // namespace

TEST(MacosDesktopPresenter, TwoBufferSwapPublishesFramesInOrder) {
  DesktopWindow window(DesktopWindowConfig{64, 64, "YACut Presenter Test"});
  ASSERT_TRUE(window.create().ok());
  DesktopPresenter presenter(window);
  DesktopGpuContext context;
  VideoToken token;

  FrameRef first = make_frame(context, TextureKind::cpu_buffer, {1, 2, 3, 255});
  FrameRef second = make_frame(context, TextureKind::cpu_buffer, {11, 12, 13, 255});
  FrameRef third = make_frame(context, TextureKind::cpu_buffer, {21, 22, 23, 255});
  ASSERT_TRUE(first.valid());
  ASSERT_TRUE(second.valid());
  ASSERT_TRUE(third.valid());

  ASSERT_TRUE(presenter.present(token, first).ok());
  const DesktopPresenter::Snapshot first_snapshot = presenter.snapshot();
  EXPECT_EQ(first_snapshot.sequence, std::uint64_t{1});
  expect_snapshot_pixel(first_snapshot, {1, 2, 3, 255});

  ASSERT_TRUE(presenter.present(token, second).ok());
  const DesktopPresenter::Snapshot second_snapshot = presenter.snapshot();
  EXPECT_EQ(second_snapshot.sequence, std::uint64_t{2});
  expect_snapshot_pixel(second_snapshot, {11, 12, 13, 255});
  expect_snapshot_pixel(first_snapshot, {1, 2, 3, 255});

  window.close();
  EXPECT_EQ(window.run_message_loop(), 0);
  EXPECT_FALSE(window.is_open());
  EXPECT_EQ(presenter.present(token, third).error(), ErrorCode::shutting_down);
  EXPECT_EQ(presenter.snapshot().sequence, std::uint64_t{2});
}

TEST(MacosDesktopPresenter, NonCpuPayloadIsRejected) {
  DesktopWindow window(DesktopWindowConfig{64, 64, "YACut Presenter Reject Test"});
  DesktopPresenter presenter(window);
  DesktopGpuContext context;
  VideoToken token;
  FrameRef native = make_frame(context, TextureKind::native_texture, {1, 2, 3, 255});
  ASSERT_TRUE(native.valid());

  EXPECT_EQ(presenter.present(token, native).error(), ErrorCode::unsupported_format);
}

TEST(MacosDesktopAudioOutput, RejectsInvalidConfigAndNotReadyStart) {
  DesktopAudioOutput audio;
  EXPECT_EQ(audio.start(nullptr, nullptr).error(), ErrorCode::not_ready);

  AudioOutputConfig invalid_rate{0, 2};
  EXPECT_EQ(audio.open(invalid_rate).error(), ErrorCode::invalid_argument);

  AudioOutputConfig invalid_channels{48000, 0};
  EXPECT_EQ(audio.open(invalid_channels).error(), ErrorCode::invalid_argument);

  audio.stop();
  audio.close();
}

TEST(MacosDesktopWindow, ProgressProviderAndScrubCallbackRegisterSafely) {
  DesktopVideoSurface surface(
      DesktopSurfaceConfig{320, 180, "YACut Scrub Bar Test"});
  surface.set_progress_provider([] { return ProgressOverlay{0.25, "00:01.000 / 00:04.000"}; });
  surface.set_scrub_callback([](ScrubPhase, double) {});

  ASSERT_TRUE(surface.create().ok());
  EXPECT_TRUE(surface.is_open());

  surface.set_progress_provider([] { return ProgressOverlay{0.75, "00:03.000 / 00:04.000"}; });
  surface.set_scrub_callback([](ScrubPhase, double) {});

  surface.close();
  EXPECT_EQ(surface.run_message_loop(), 0);
  EXPECT_FALSE(surface.is_open());
}

TEST(MacosDesktopWindow, MetalHdrEdrPresentShaderAndFallbackPipelineWork) {
  auto renderer = std::make_shared<yacut::platform::apple::MetalRenderer>();
  if (!renderer->valid()) {
    return;
  }

  DesktopSurfaceConfig cfg{};
  cfg.width = 160;
  cfg.height = 90;
  cfg.title = "YACut Metal EDR Test";
  cfg.prefer_metal = true;
  cfg.enable_hdr_edr = true;
  DesktopVideoSurface surface(cfg);
  ASSERT_TRUE(surface.create().ok());
  ASSERT_TRUE(surface.attach_renderer(renderer));
  EXPECT_TRUE(surface.using_metal());
  EXPECT_TRUE(surface.display_edr_headroom() >= 1.0F);

  // 创建一张线性 BT.2020 RGBA16F 原生 Metal 纹理并经 CAMetalLayer 提交呈现：
  // - 在 EDR 屏（headroom > 1.01）自动切换 RGBA16Float + ExtendedLinearITUR_2020；
  // - 在无 EDR / SDR 屏自动保留 BGRA8Unorm + BT.2020→BT.709 + BT.2390 软滚降。
  BufferHandle handle =
      renderer->context()
          .texture_pool(TextureDescriptor{TextureKind::native_texture, PixelFormat::rgba16f, 64, 36})
          .acquire();
  ASSERT_TRUE(handle.valid());
  auto* tex = handle.as<GpuTexture>();
  ASSERT_TRUE(tex != nullptr);
  tex->color = yacut::hal::ColorInfo{yacut::hal::ColorPrimaries::bt2020,
                                     yacut::hal::TransferFunction::linear,
                                     yacut::hal::MatrixCoefficients::identity,
                                     yacut::hal::ColorRange::full, yacut::hal::BitDepth::bit10};
  FrameRef hdr_frame(std::move(handle));

  const yacut::core::Status st = surface.present(VideoToken{}, hdr_frame);
  EXPECT_TRUE(st.ok());
  if (surface.display_edr_headroom() > 1.01F) {
    EXPECT_TRUE(surface.hdr_edr_active());
  } else {
    EXPECT_FALSE(surface.hdr_edr_active());
  }

  surface.detach_renderer();
  surface.close();
  EXPECT_EQ(surface.run_message_loop(), 0);
}

TEST(MacosDesktopWindow, MetalDirectSubtitleOverlayAndReservedBottomBarWork) {
  auto renderer = std::make_shared<yacut::platform::apple::MetalRenderer>();
  if (!renderer->valid()) {
    return;
  }

  DesktopSurfaceConfig cfg{};
  cfg.width = 320;
  cfg.height = 180;
  cfg.title = "YACut Metal Subtitle Test";
  cfg.prefer_metal = true;
  cfg.initially_visible = false;
  DesktopVideoSurface surface(cfg);
  surface.set_progress_provider([] { return ProgressOverlay{0.0, "00:00.000 / 00:05.000"}; });
  ASSERT_TRUE(surface.create().ok());
  EXPECT_FALSE(surface.supports_direct_subtitle_overlay());

  ASSERT_TRUE(surface.attach_renderer(renderer));
  EXPECT_TRUE(surface.using_metal());
  EXPECT_TRUE(surface.supports_direct_subtitle_overlay());

  BufferHandle handle =
      renderer->context()
          .texture_pool(TextureDescriptor{TextureKind::native_texture, PixelFormat::bgra8, 320, 180})
          .acquire();
  ASSERT_TRUE(handle.valid());
  FrameRef frame(std::move(handle));

  const std::array<std::uint8_t, 16> sub_rgba = {
      255, 255, 0, 255, 255, 255, 0, 255, 255, 255, 0, 255, 255, 255, 0, 255,
  };
  yacut::hal::SubtitleOverlayDesc sub{};
  sub.cpu_pixels = sub_rgba.data();
  sub.src_width = 2;
  sub.src_height = 2;
  sub.src_stride = 8;
  sub.dst_x = 16;
  sub.dst_y = 140;
  sub.dst_width = 80;
  sub.dst_height = 20;
  sub.format = PixelFormat::rgba8;
  sub.generation = 1;

  EXPECT_TRUE(surface.present_with_subtitle(VideoToken{}, frame, &sub).ok());
  EXPECT_EQ(surface.presented(), std::uint64_t{1});
  // 注册 progress_provider 后底部预留 44pt 进度条高度，视频呈现区高度 <= 180 - 44 = 136。
  EXPECT_TRUE(surface.last_rect().y + surface.last_rect().height <= std::uint32_t{136});

  surface.show();
  surface.detach_renderer();
  EXPECT_FALSE(surface.supports_direct_subtitle_overlay());
  surface.close();
  EXPECT_EQ(surface.run_message_loop(), 0);
}

TEST(MacosDesktopWindow, MetalBackgroundThreadPresentAndEdrQueryRespectMainThread) {
  auto renderer = std::make_shared<yacut::platform::apple::MetalRenderer>();
  if (!renderer->valid()) {
    return;
  }

  DesktopSurfaceConfig cfg{};
  cfg.width = 160;
  cfg.height = 90;
  cfg.title = "YACut Metal BgThread Test";
  cfg.prefer_metal = true;
  cfg.enable_hdr_edr = true;
  cfg.initially_visible = false;
  DesktopVideoSurface surface(cfg);
  ASSERT_TRUE(surface.create().ok());
  ASSERT_TRUE(surface.attach_renderer(renderer));

  BufferHandle handle =
      renderer->context()
          .texture_pool(TextureDescriptor{TextureKind::native_texture, PixelFormat::rgba16f, 64, 36})
          .acquire();
  ASSERT_TRUE(handle.valid());
  auto* tex = handle.as<GpuTexture>();
  ASSERT_TRUE(tex != nullptr);
  tex->color = yacut::hal::ColorInfo{yacut::hal::ColorPrimaries::bt2020,
                                     yacut::hal::TransferFunction::linear,
                                     yacut::hal::MatrixCoefficients::identity,
                                     yacut::hal::ColorRange::full, yacut::hal::BitDepth::bit10};
  FrameRef hdr_frame(std::move(handle));

  yacut::core::Status bg_status{};
  float bg_headroom = 0.0F;
  std::thread worker([&] {
    bg_headroom = surface.display_edr_headroom();
    bg_status = surface.present(VideoToken{}, hdr_frame);
  });
  worker.join();

  EXPECT_TRUE(bg_headroom >= 1.0F);
  EXPECT_TRUE(bg_status.ok());

  surface.detach_renderer();
  surface.close();
  EXPECT_EQ(surface.run_message_loop(), 0);
}
