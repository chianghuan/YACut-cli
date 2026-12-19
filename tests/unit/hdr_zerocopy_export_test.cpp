// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "support/test_framework.hpp"
#include "yacut/core/color_math.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#if defined(_WIN32) && defined(YACUT_HAS_VULKAN) && YACUT_HAS_VULKAN && defined(YACUT_HAS_FFMPEG)
#include "yacut/ffmpeg/hw_video_encoder.hpp"
#include "yacut/platform/vulkan/vulkan_renderer.hpp"
#include "yacut/platform/windows/windows_backends.hpp"
#endif
#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/core/runtime/video_token.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/ffmpeg/file_probe.hpp"
#include "yacut/ffmpeg/muxer.hpp"
#include "yacut/ffmpeg/soft_video_encoder.hpp"
#include "yacut/hal/external_platform_buffer.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/hal/video_encoder.hpp"

#if defined(__APPLE__)
#include "yacut/platform/apple/apple_backends.hpp"
#include "yacut/platform/apple/metal_renderer.hpp"
#include "yacut/platform/apple/videotoolbox_encoder.hpp"
#endif

namespace {

using namespace yacut;

struct TempDirGuard {
  std::filesystem::path dir;
  explicit TempDirGuard(std::string_view tag) {
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    dir = std::filesystem::temp_directory_path() /
          ("yacut_hdr_zc_" + std::string(tag) + "_" + std::to_string(now));
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
  }
  ~TempDirGuard() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

struct CpuP010Texture : hal::GpuTexture {
  std::vector<std::uint8_t> pixels;
};

core::FrameRef make_solid_p010_frame(std::uint32_t w, std::uint32_t h, std::uint16_t y10,
                                     std::uint16_t u10, std::uint16_t v10,
                                     const hal::ColorInfo& color) {
  auto* tex = new CpuP010Texture{};
  const std::size_t y_samples = static_cast<std::size_t>(w) * h;
  const std::size_t cw = (w + 1U) / 2U;
  const std::size_t ch = (h + 1U) / 2U;
  const std::size_t uv_samples = cw * 2U * ch;
  tex->pixels.resize((y_samples + uv_samples) * 2U, 0);
  auto* dst16 = reinterpret_cast<std::uint16_t*>(tex->pixels.data());
  const std::uint16_t y_msb = static_cast<std::uint16_t>(y10 << 6U);
  const std::uint16_t u_msb = static_cast<std::uint16_t>(u10 << 6U);
  const std::uint16_t v_msb = static_cast<std::uint16_t>(v10 << 6U);
  std::fill_n(dst16, y_samples, y_msb);
  for (std::size_t i = 0; i < cw * ch; ++i) {
    dst16[y_samples + i * 2U + 0] = u_msb;
    dst16[y_samples + i * 2U + 1] = v_msb;
  }
  tex->native_texture = tex->pixels.data();
  tex->width = w;
  tex->height = h;
  tex->format = hal::PixelFormat::p010;
  tex->kind = hal::TextureKind::cpu_buffer;
  tex->color = color;

  core::BufferTraits traits;
  traits.create = [tex]() -> void* { return hal::to_texture_payload(tex); };
  traits.destroy = [](void* p) { delete hal::texture_storage_cast<CpuP010Texture>(p); };
  traits.payload_size = 0;
  // 静态单槽持有，仅用于测试内短暂同步编码。
  auto pool = std::make_shared<core::FrameBufferPool>(traits, 1);
  // 用带 shared_ptr 保活池的方式不方便直接嵌入 FrameRef，所以调用方改用外部池。
  (void)pool;
  delete tex;
  return {};
}

core::BufferTraits p010_test_traits(std::uint32_t w, std::uint32_t h, const hal::ColorInfo& color) {
  core::BufferTraits traits;
  traits.create = [w, h, color]() -> void* {
    auto* tex = new CpuP010Texture{};
    const std::size_t y_bytes = static_cast<std::size_t>(w) * h * 2U;
    const std::size_t uv_bytes =
        static_cast<std::size_t>((w + 1U) / 2U) * 4U * ((h + 1U) / 2U);
    tex->pixels.resize(y_bytes + uv_bytes, 0);
    tex->native_texture = tex->pixels.data();
    tex->width = w;
    tex->height = h;
    tex->format = hal::PixelFormat::p010;
    tex->kind = hal::TextureKind::cpu_buffer;
    tex->color = color;
    return hal::to_texture_payload(tex);
  };
  traits.destroy = [](void* p) { delete hal::texture_storage_cast<CpuP010Texture>(p); };
  traits.payload_size = 0;
  return traits;
}

void fill_p010_solid(CpuP010Texture& tex, std::uint16_t y10, std::uint16_t u10,
                     std::uint16_t v10) noexcept {
  const std::size_t y_samples = static_cast<std::size_t>(tex.width) * tex.height;
  const std::size_t cw = (tex.width + 1U) / 2U;
  const std::size_t ch = (tex.height + 1U) / 2U;
  auto* dst16 = reinterpret_cast<std::uint16_t*>(tex.pixels.data());
  std::fill_n(dst16, y_samples, static_cast<std::uint16_t>(y10 << 6U));
  for (std::size_t i = 0; i < cw * ch; ++i) {
    dst16[y_samples + i * 2U + 0] = static_cast<std::uint16_t>(u10 << 6U);
    dst16[y_samples + i * 2U + 1] = static_cast<std::uint16_t>(v10 << 6U);
  }
}

class MemoryPathOpener final : public draft::AssetOpener {
 public:
  core::Status open(std::string_view /*asset_id*/, std::string_view /*path*/) override {
    return {};
  }
};

}  // namespace

TEST(HdrZeroCopy, ColorMathHlgRoundTripAndBt2020FixedQ8) {
  (void)&make_solid_p010_frame;
  // 1. HLG 逆 OOTF + OETF 与正向 hlg_rgb_to_nits 互逆性检验。
  for (const float target_nits : {0.0F, 50.0F, 203.0F, 500.0F, 1000.0F}) {
    const auto hlg = core::color_math::nits_to_hlg_rgb(target_nits, target_nits, target_nits);
    const auto back = core::color_math::hlg_rgb_to_nits(hlg[0], hlg[1], hlg[2]);
    EXPECT_NEAR(back[0], target_nits, 1.5F);
    EXPECT_NEAR(back[1], target_nits, 1.5F);
    EXPECT_NEAR(back[2], target_nits, 1.5F);
  }

  // 2. HDR 直通线性光：1000 nits PQ 不做 BT.2390 压缩（≈ 1000 / 203 = 4.926）。
  const float pq_1000 = core::color_math::nits_to_pq(1000.0F);
  const auto hdr_lin = core::color_math::hdr_to_hdr_linear_rgb(
      pq_1000, pq_1000, pq_1000, core::color_math::kTransferPq);
  EXPECT_NEAR(hdr_lin[0], 1000.0F / 203.0F, 0.02F);

  // 线性 HDR -> PQ 编码往返准确；线性 HDR -> SDR 自动 BT.2390 软滚降至 <= 1.0。
  const auto back_pq = core::color_math::linear_to_encoded_rgb(
      hdr_lin[0], hdr_lin[1], hdr_lin[2], core::color_math::kTransferPq);
  EXPECT_NEAR(back_pq[0], pq_1000, 0.002F);

  const auto mapped_sdr = core::color_math::linear_to_encoded_rgb(
      hdr_lin[0], hdr_lin[1], hdr_lin[2], core::color_math::kTransferBt709);
  EXPECT_TRUE(mapped_sdr[0] > 0.85F && mapped_sdr[0] <= 1.001F);

  // 3. BT.2020 NCL Q8 系数验证：中性灰严格 U=128/V=128，白点命中 235 (Limited) / 255 (Full)。
  for (const auto range : {hal::ColorRange::limited, hal::ColorRange::full}) {
    const auto q = core::color_math::rgb_to_yuv_fixed_q8(hal::MatrixCoefficients::bt2020_ncl, range);
    EXPECT_EQ(q.ur + q.ug + q.ub, 0);
    EXPECT_EQ(q.vr + q.vg + q.vb, 0);
    const int white_y = ((q.yr * 255 + q.yg * 255 + q.yb * 255 + 128) >> 8) + q.y_offset;
    EXPECT_EQ(white_y, range == hal::ColorRange::full ? 255 : 235);
    // 与 BT.709 明显区分（BT.2020 Kr=0.2627 > BT.709 Kr=0.2126）
    const auto q709 = core::color_math::rgb_to_yuv_fixed_q8(hal::MatrixCoefficients::bt709, range);
    EXPECT_TRUE(q.yr > q709.yr);
    EXPECT_TRUE(q.yg < q709.yg);
  }
}

TEST(HdrZeroCopy, MuxerWritesAndProbesMdcvAndClli) {
  TempDirGuard tmp("mdcv_clli");
  const std::filesystem::path out_mp4 = tmp.dir / "hdr10_meta.mp4";

  const hal::ColorInfo hdr_color{hal::ColorPrimaries::bt2020, hal::TransferFunction::pq,
                                 hal::MatrixCoefficients::bt2020_ncl, hal::ColorRange::limited,
                                 hal::BitDepth::bit10};
  const hal::HdrStaticMetadata hdr_meta{
      .max_content_light_level = 1000.0F,
      .max_frame_average_light_level = 400.0F,
      .mastering_max_luminance = 1000.0F,
      .mastering_min_luminance = 0.005F,
  };

  std::unique_ptr<hal::IVideoEncoder> encoder;
  hal::VideoEncoderConfig cfg;
  cfg.codec = hal::VideoCodec::hevc;
  cfg.profile = hal::VideoProfile::hevc_main10;
  cfg.width = 64;
  cfg.height = 64;
  cfg.fps_numerator = 30;
  cfg.fps_denominator = 1;
  cfg.input_color = hdr_color;
  cfg.hdr_metadata = hdr_meta;
  cfg.max_b_frames = 0;

#if defined(__APPLE__)
  {
    auto vt = std::make_unique<platform::apple::VideoToolboxVideoEncoder>();
    cfg.selected_capabilities = vt->query_capabilities();
    if (vt->configure(cfg).ok()) {
      encoder = std::move(vt);
    }
  }
#endif
  if (!encoder) {
    auto sw = std::make_unique<ffmpeg::FFmpegSoftVideoEncoder>();
    cfg.selected_capabilities = sw->query_capabilities();
    if (!sw->configure(cfg).ok()) {
      // 无 10-bit HEVC 编码器环境直接跳过。
      return;
    }
    encoder = std::move(sw);
  }

  hal::StreamParams sp;
  sp.kind = hal::StreamKind::video;
  sp.video = encoder->stream_params();
  ASSERT_TRUE(sp.video.hdr_metadata.has_value());

  ffmpeg::Muxer muxer;
  hal::MuxOptions mopts;
  mopts.fast_start = true;
  ASSERT_TRUE(muxer.open(out_mp4.string(), "mp4", std::span<const hal::StreamParams>(&sp, 1), mopts).ok());
  ASSERT_TRUE(muxer.write_header().ok());

  core::FrameBufferPool pool(p010_test_traits(64, 64, hdr_color), 2);
  const auto tb = hal::compute_export_video_time_base(30, 1);
  for (int i = 0; i < 6; ++i) {
    core::BufferHandle h = pool.acquire();
    ASSERT_TRUE(h.valid());
    auto* tex = hal::texture_storage_cast<CpuP010Texture>(h.data());
    fill_p010_solid(*tex, 720, 512, 512);
    core::FrameRef ref(std::move(h));
    ASSERT_TRUE(encoder->submit_frame_ticks(ref, i * tb.ticks_per_frame, 1U, tb.timescale).ok());
    for (;;) {
      auto pkt = core::sync_wait(encoder->retrieve_packet());
      if (!pkt) {
        ASSERT_EQ(pkt.error(), core::ErrorCode::not_ready);
        break;
      }
      pkt.value().stream_index = 0;
      ASSERT_TRUE(muxer.submit_packet(pkt.value()).ok());
    }
  }
  ASSERT_TRUE(encoder->flush().ok());
  for (;;) {
    auto pkt = core::sync_wait(encoder->retrieve_packet());
    if (!pkt) {
      break;
    }
    pkt.value().stream_index = 0;
    ASSERT_TRUE(muxer.submit_packet(pkt.value()).ok());
  }
  ASSERT_TRUE(muxer.write_trailer().ok());
  muxer.close();

  auto probed = ffmpeg::probe_file(out_mp4.string());
  ASSERT_TRUE(probed.has_value());
  ASSERT_TRUE(probed.value().video.has_value());
  const auto& v = *probed.value().video;
  EXPECT_EQ(v.color.primaries, hal::ColorPrimaries::bt2020);
  EXPECT_EQ(v.color.transfer, hal::TransferFunction::pq);
  EXPECT_EQ(v.color.matrix, hal::MatrixCoefficients::bt2020_ncl);
  EXPECT_EQ(v.color.bit_depth, hal::BitDepth::bit10);
  ASSERT_TRUE(v.hdr_metadata.has_value());
  EXPECT_NEAR(v.hdr_metadata->max_content_light_level, 1000.0F, 1.0F);
  EXPECT_NEAR(v.hdr_metadata->max_frame_average_light_level, 400.0F, 1.0F);
  EXPECT_NEAR(v.hdr_metadata->mastering_max_luminance, 1000.0F, 1.0F);
  EXPECT_NEAR(v.hdr_metadata->mastering_min_luminance, 0.005F, 0.001F);
}

#if defined(__APPLE__)

TEST(HdrZeroCopy, MetalHdrLinearPassthroughAndP010Readback) {
  platform::apple::MetalRenderer renderer;
  if (!renderer.valid()) {
    return;
  }

  // 构造左半边 203 nits (PQ ≈ 0.5807) 与右半边 1000 nits (PQ ≈ 0.7518) 的 P010 BT.2020 PQ 帧。
  constexpr std::uint32_t w = 16;
  constexpr std::uint32_t h = 8;
  const float pq_203 = core::color_math::nits_to_pq(203.0F);
  const float pq_1000 = core::color_math::nits_to_pq(1000.0F);
  const auto y10_203 = static_cast<std::uint16_t>(std::lround(64.0F + 876.0F * pq_203));
  const auto y10_1000 = static_cast<std::uint16_t>(std::lround(64.0F + 876.0F * pq_1000));

  const std::size_t y_samples = static_cast<std::size_t>(w) * h;
  const std::size_t uv_samples = static_cast<std::size_t>(w / 2U) * 2U * (h / 2U);
  std::vector<std::uint16_t> p010_in(y_samples + uv_samples, static_cast<std::uint16_t>(512U << 6U));
  for (std::uint32_t y = 0; y < h; ++y) {
    for (std::uint32_t x = 0; x < w; ++x) {
      const std::uint16_t y10 = (x < w / 2U) ? y10_203 : y10_1000;
      p010_in[y * w + x] = static_cast<std::uint16_t>(y10 << 6U);
    }
  }

  const hal::ColorInfo bt2020_pq{hal::ColorPrimaries::bt2020, hal::TransferFunction::pq,
                                 hal::MatrixCoefficients::bt2020_ncl, hal::ColorRange::limited,
                                 hal::BitDepth::bit10};
  const hal::ColorInfo linear_bt2020{hal::ColorPrimaries::bt2020, hal::TransferFunction::linear,
                                     hal::MatrixCoefficients::identity, hal::ColorRange::full,
                                     hal::BitDepth::float16, hal::AlphaMode::premultiplied};

  hal::ExternalTexture ext;
  ext.native_handle = p010_in.data();
  ext.kind = hal::TextureKind::cpu_buffer;
  ext.format = hal::PixelFormat::p010;
  ext.width = w;
  ext.height = h;
  ext.color = bt2020_pq;
  auto imported = renderer.context().import_texture(ext);
  ASSERT_TRUE(imported.has_value());

  hal::ColorConvertRequest creq;
  creq.input = imported.value().frame;
  creq.output_width = w;
  creq.output_height = h;
  creq.output_format = hal::PixelFormat::rgba16f;
  creq.output_color = linear_bt2020;
  creq.preserve_hdr_linear = true;
  auto converted = core::sync_wait(renderer.render(creq, core::VideoToken{}));
  ASSERT_TRUE(converted.has_value());

  // 经 Metal GPU Compute 直接回读为 10-bit P010 BT.2020 PQ，验证 1000 nits 高光无损保留。
  std::vector<std::uint16_t> y_out(y_samples, 0);
  std::vector<std::uint16_t> uv_out(uv_samples, 0);
  hal::ReadbackTarget rb;
  rb.data = reinterpret_cast<std::uint8_t*>(y_out.data());
  rb.stride = static_cast<std::size_t>(w) * 2U;
  rb.width = w;
  rb.height = h;
  rb.format = hal::PixelFormat::p010;
  rb.uv_data = reinterpret_cast<std::uint8_t*>(uv_out.data());
  rb.uv_stride = static_cast<std::size_t>(w / 2U) * 4U;
  rb.output_color = bt2020_pq;
  ASSERT_TRUE(renderer.context().readback(converted.value().frame, rb).ok());

  const int got_203 = static_cast<int>(y_out[2 * w + 2] >> 6U);
  const int got_1000 = static_cast<int>(y_out[2 * w + 12] >> 6U);
  EXPECT_NEAR(got_203, static_cast<int>(y10_203), 6);
  EXPECT_NEAR(got_1000, static_cast<int>(y10_1000), 6);
  // 若被强制 BT.2390 压缩到 SDR 白，got_1000 会被压至 ~y10_203；此处必须显著高于 y10_203 + 100。
  EXPECT_TRUE(got_1000 > static_cast<int>(y10_203) + 100);
}

TEST(HdrZeroCopy, MetalToVideoToolboxZeroCopyPlatformBufferExport) {
  platform::apple::MetalRenderer renderer;
  if (!renderer.valid()) {
    return;
  }

  constexpr std::uint32_t w = 64;
  constexpr std::uint32_t h = 64;
  const hal::ColorInfo bt2020_pq{hal::ColorPrimaries::bt2020, hal::TransferFunction::pq,
                                 hal::MatrixCoefficients::bt2020_ncl, hal::ColorRange::limited,
                                 hal::BitDepth::bit10};
  const hal::ColorInfo linear_bt2020{hal::ColorPrimaries::bt2020, hal::TransferFunction::linear,
                                     hal::MatrixCoefficients::identity, hal::ColorRange::full,
                                     hal::BitDepth::float16, hal::AlphaMode::premultiplied};

  // 上传一张 10-bit P010 源帧转入 RGBA16F 线性 BT.2020 工作空间。
  std::vector<std::uint16_t> p010_src(w * h + (w / 2U) * 2U * (h / 2U),
                                      static_cast<std::uint16_t>(512U << 6U));
  std::fill_n(p010_src.begin(), w * h, static_cast<std::uint16_t>(720U << 6U));

  hal::ExternalTexture ext;
  ext.native_handle = p010_src.data();
  ext.kind = hal::TextureKind::cpu_buffer;
  ext.format = hal::PixelFormat::p010;
  ext.width = w;
  ext.height = h;
  ext.color = bt2020_pq;
  auto imported = renderer.context().import_texture(ext);
  ASSERT_TRUE(imported.has_value());

  hal::ColorConvertRequest creq;
  creq.input = imported.value().frame;
  creq.output_width = w;
  creq.output_height = h;
  creq.output_format = hal::PixelFormat::rgba16f;
  creq.output_color = linear_bt2020;
  creq.preserve_hdr_linear = true;
  auto converted = core::sync_wait(renderer.render(creq, core::VideoToken{}));
  ASSERT_TRUE(converted.has_value());

  // 经 Metal Compute 直接写入 IOSurface-backed CVPixelBuffer（零 CPU 回读）。
  auto exported_pb =
      renderer.context().export_platform_buffer(converted.value().frame, hal::PixelFormat::p010,
                                                bt2020_pq);
  ASSERT_TRUE(exported_pb.has_value());
  const auto* pb_tex = exported_pb.value().as<hal::GpuTexture>();
  ASSERT_TRUE(pb_tex != nullptr);
  EXPECT_EQ(pb_tex->kind, hal::TextureKind::platform_buffer);
  EXPECT_EQ(pb_tex->format, hal::PixelFormat::p010);

  platform::apple::VideoToolboxVideoEncoder vt;
  EXPECT_TRUE(vt.accepts_platform_buffer());
  hal::VideoEncoderConfig cfg;
  cfg.selected_capabilities = vt.query_capabilities();
  cfg.codec = hal::VideoCodec::hevc;
  cfg.profile = hal::VideoProfile::hevc_main10;
  cfg.width = w;
  cfg.height = h;
  cfg.fps_numerator = 30;
  cfg.fps_denominator = 1;
  cfg.input_color = bt2020_pq;
  cfg.max_b_frames = 0;
  ASSERT_TRUE(vt.configure(cfg).ok());

  const auto tb = hal::compute_export_video_time_base(30, 1);
  int encoded_packets = 0;
  for (int i = 0; i < 6; ++i) {
    ASSERT_TRUE(vt.submit_frame_ticks(exported_pb.value(), i * tb.ticks_per_frame, 1U, tb.timescale).ok());
    for (;;) {
      auto pkt = core::sync_wait(vt.retrieve_packet());
      if (!pkt) {
        ASSERT_EQ(pkt.error(), core::ErrorCode::not_ready);
        break;
      }
      ++encoded_packets;
    }
  }
  ASSERT_TRUE(vt.flush().ok());
  for (;;) {
    auto pkt = core::sync_wait(vt.retrieve_packet());
    if (!pkt) {
      break;
    }
    ++encoded_packets;
  }
  EXPECT_EQ(encoded_packets, 6);
}

TEST(HdrZeroCopy, EditorBt2020HdrWorkingSpaceExportLoop) {
  TempDirGuard tmp("editor_hdr_loop");
  const std::filesystem::path src_mp4 = tmp.dir / "src_hdr10.mp4";
  const std::filesystem::path dst_mp4 = tmp.dir / "exported_hdr10.mp4";

  const hal::ColorInfo bt2020_pq{hal::ColorPrimaries::bt2020, hal::TransferFunction::pq,
                                 hal::MatrixCoefficients::bt2020_ncl, hal::ColorRange::limited,
                                 hal::BitDepth::bit10};
  const hal::HdrStaticMetadata hdr_meta{1000.0F, 350.0F, 1000.0F, 0.001F};

  // 先生成一段 64x64 10-bit HEVC Main10 BT.2020 PQ 源素材（10 帧 @ 30fps）。
  {
    platform::apple::VideoToolboxVideoEncoder vt;
    hal::VideoEncoderConfig cfg;
    cfg.selected_capabilities = vt.query_capabilities();
    cfg.codec = hal::VideoCodec::hevc;
    cfg.profile = hal::VideoProfile::hevc_main10;
    cfg.width = 64;
    cfg.height = 64;
    cfg.fps_numerator = 30;
    cfg.fps_denominator = 1;
    cfg.input_color = bt2020_pq;
    cfg.hdr_metadata = hdr_meta;
    cfg.max_b_frames = 0;
    ASSERT_TRUE(vt.configure(cfg).ok());

    hal::StreamParams sp;
    sp.kind = hal::StreamKind::video;
    sp.video = vt.stream_params();
    ffmpeg::Muxer muxer;
    ASSERT_TRUE(
        muxer.open(src_mp4.string(), "mp4", std::span<const hal::StreamParams>(&sp, 1), {}).ok());
    ASSERT_TRUE(muxer.write_header().ok());

    core::FrameBufferPool pool(p010_test_traits(64, 64, bt2020_pq), 2);
    const auto tb = hal::compute_export_video_time_base(30, 1);
    for (int i = 0; i < 10; ++i) {
      core::BufferHandle h = pool.acquire();
      auto* tex = hal::texture_storage_cast<CpuP010Texture>(h.data());
      fill_p010_solid(*tex, 720, 512, 512);
      core::FrameRef ref(std::move(h));
      ASSERT_TRUE(vt.submit_frame_ticks(ref, i * tb.ticks_per_frame, 1U, tb.timescale).ok());
      for (;;) {
        auto pkt = core::sync_wait(vt.retrieve_packet());
        if (!pkt) break;
        pkt.value().stream_index = 0;
        ASSERT_TRUE(muxer.submit_packet(pkt.value()).ok());
      }
    }
    ASSERT_TRUE(vt.flush().ok());
    for (;;) {
      auto pkt = core::sync_wait(vt.retrieve_packet());
      if (!pkt) break;
      pkt.value().stream_index = 0;
      ASSERT_TRUE(muxer.submit_packet(pkt.value()).ok());
    }
    ASSERT_TRUE(muxer.write_trailer().ok());
    muxer.close();
  }

  // 创建启用 WorkingColorSpace::bt2020_hdr 的 YACutEditor，注册 Apple 平台后端，全链路零回读导出 HDR10。
  editor::EditorConfig ecfg;
  ecfg.resource_root = tmp.dir.string();
  ecfg.asset_opener = std::make_shared<MemoryPathOpener>();
  ecfg.fps = core::RationalFps{30, 1};
  ecfg.prefer_gpu = true;
  ecfg.working_precision = editor::WorkingPrecision::float16;
  ecfg.working_color_space = editor::WorkingColorSpace::bt2020_hdr;
  auto ed_res = editor::YACutEditor::create(std::move(ecfg));
  ASSERT_TRUE(ed_res.has_value());
  auto& ed = *ed_res.value();
  platform::apple::register_apple_backends(ed.backends());

  const std::string draft_json = R"({
    "version": 2,
    "canvas": {"width": 64, "height": 64},
    "assets": {
      "hdr_clip": "src_hdr10.mp4"
    },
    "tracks": [
      {
        "id": "v1",
        "kind": "video",
        "clips": [
          {"id": "c1", "type": "video", "asset": "hdr_clip", "layer": 0,
           "timeline": {"start": 0, "end": 200},
           "source": {"in": 0, "out": 200}}
        ]
      }
    ]
  })";
  ASSERT_TRUE(ed.load(draft_json).ok());

  editor::ExportConfig exp_cfg;
  exp_cfg.output_path = dst_mp4.string();
  exp_cfg.container.format = "mp4";
  exp_cfg.video.codec = hal::VideoCodec::hevc;
  exp_cfg.video.profile = hal::VideoProfile::hevc_main10;
  exp_cfg.video.color = bt2020_pq;
  exp_cfg.video.hdr_metadata = hdr_meta;
  exp_cfg.video.max_b_frames = 0;
  exp_cfg.audio.enabled = false;

  ASSERT_TRUE(ed.attach_exporter(exp_cfg).ok());
  ASSERT_TRUE(ed.exporter().start().ok());
  ASSERT_TRUE(ed.exporter().wait().ok());
  const auto snap = ed.exporter().snapshot();
  EXPECT_EQ(snap.state, editor::ExportState::completed);
  EXPECT_EQ(snap.active_video_backend, std::string("apple-videotoolbox-hevc"));
  EXPECT_TRUE(snap.committed_frames >= 5U);

  auto probed = ffmpeg::probe_file(dst_mp4.string());
  ASSERT_TRUE(probed.has_value());
  ASSERT_TRUE(probed.value().video.has_value());
  const auto& v = *probed.value().video;
  EXPECT_EQ(v.color.primaries, hal::ColorPrimaries::bt2020);
  EXPECT_EQ(v.color.transfer, hal::TransferFunction::pq);
  EXPECT_EQ(v.color.bit_depth, hal::BitDepth::bit10);
  ASSERT_TRUE(v.hdr_metadata.has_value());
  EXPECT_NEAR(v.hdr_metadata->max_content_light_level, 1000.0F, 1.0F);
  EXPECT_NEAR(v.hdr_metadata->max_frame_average_light_level, 350.0F, 1.0F);
}

#endif  // defined(__APPLE__)

#if defined(_WIN32) && defined(YACUT_HAS_VULKAN) && YACUT_HAS_VULKAN && defined(YACUT_HAS_FFMPEG)
TEST(HdrZeroCopy, VulkanToD3D11HwEncoderZeroCopyPlatformBufferExport) {
  platform::vulkan::VulkanContextOptions vk_opts;
  vk_opts.external_export_allocator = platform::windows::make_d3d11_export_surface_allocator();
  platform::vulkan::VulkanRenderer renderer(std::move(vk_opts));
  if (!renderer.valid()) {
    return;
  }

  constexpr std::uint32_t w = 256;
  constexpr std::uint32_t h = 144;
  const hal::ColorInfo bt709_sdr{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                                 hal::MatrixCoefficients::bt709, hal::ColorRange::limited,
                                 hal::BitDepth::bit8};
  const hal::ColorInfo linear_bt709{hal::ColorPrimaries::bt709, hal::TransferFunction::linear,
                                    hal::MatrixCoefficients::identity, hal::ColorRange::full,
                                    hal::BitDepth::float16, hal::AlphaMode::premultiplied};

  std::vector<std::uint8_t> src_bgra(w * h * 4U);
  for (std::size_t i = 0; i < w * h; ++i) {
    src_bgra[i * 4U + 0U] = 80U;
    src_bgra[i * 4U + 1U] = 160U;
    src_bgra[i * 4U + 2U] = 220U;
    src_bgra[i * 4U + 3U] = 255U;
  }
  hal::ExternalTexture ext;
  ext.native_handle = src_bgra.data();
  ext.kind = hal::TextureKind::cpu_buffer;
  ext.format = hal::PixelFormat::bgra8;
  ext.width = w;
  ext.height = h;
  ext.color = bt709_sdr;
  auto imported = renderer.context().import_texture(ext);
  ASSERT_TRUE(imported.has_value());

  hal::ColorConvertRequest creq;
  creq.input = imported.value().frame;
  creq.output_width = w;
  creq.output_height = h;
  creq.output_format = hal::PixelFormat::rgba16f;
  creq.output_color = linear_bt709;
  auto converted = core::sync_wait(
      renderer.color_convert_renderer()->render(creq, core::VideoToken{}));
  ASSERT_TRUE(converted.has_value());

  // 1) Vulkan Compute 直接写入共享 D3D11 NV12 纹理，零 CPU 回读。
  auto exported_pb = renderer.context().export_platform_buffer(
      converted.value().frame, hal::PixelFormat::nv12, bt709_sdr);
  ASSERT_TRUE(exported_pb.has_value());
  const auto* pb_tex = exported_pb.value().as<hal::GpuTexture>();
  ASSERT_TRUE(pb_tex != nullptr);
  EXPECT_EQ(pb_tex->kind, hal::TextureKind::platform_buffer);
  EXPECT_EQ(pb_tex->format, hal::PixelFormat::nv12);

  // 1b) 携带 ODT 3D LUT（如 ACES 2.0 / .cube）同样保持零拷贝 platform_buffer 直通，不回落 readback()。
  auto odt_lut = std::make_shared<core::BakedColorLut3D>();
  odt_lut->edge_size = 2U;
  odt_lut->shaper = core::ColorShaperMode::none;
  odt_lut->hash = 0x59414355544F4454ULL;
  odt_lut->rgba = {
      0.0F, 0.0F, 0.0F, 1.0F,  1.0F, 0.0F, 0.0F, 1.0F,
      0.0F, 1.0F, 0.0F, 1.0F,  1.0F, 1.0F, 0.0F, 1.0F,
      0.0F, 0.0F, 1.0F, 1.0F,  1.0F, 0.0F, 1.0F, 1.0F,
      0.0F, 1.0F, 1.0F, 1.0F,  1.0F, 1.0F, 1.0F, 1.0F,
  };
  auto exported_pb_lut = renderer.context().export_platform_buffer(
      converted.value().frame, hal::PixelFormat::nv12, bt709_sdr, odt_lut);
  ASSERT_TRUE(exported_pb_lut.has_value());
  const auto* pb_lut_tex = exported_pb_lut.value().as<hal::GpuTexture>();
  ASSERT_TRUE(pb_lut_tex != nullptr);
  EXPECT_EQ(pb_lut_tex->kind, hal::TextureKind::platform_buffer);
  EXPECT_EQ(pb_lut_tex->format, hal::PixelFormat::nv12);

  // 2) FFmpegHwVideoEncoder 以 AV_PIX_FMT_D3D11 打开，零拷贝直吞 platform_buffer 并产出有效码流。
  ffmpeg::FFmpegHwVideoEncoder enc;
  hal::VideoEncoderConfig cfg;
  cfg.selected_capabilities = enc.query_capabilities();
  cfg.codec = hal::VideoCodec::h264;
  cfg.width = w;
  cfg.height = h;
  cfg.fps_numerator = 30;
  cfg.fps_denominator = 1;
  cfg.input_color = bt709_sdr;
  cfg.max_b_frames = 0;
  if (!enc.configure(cfg).ok()) {
    return;  // 无硬件编码器环境跳过
  }
  if (!enc.accepts_platform_buffer()) {
    return;  // 当前硬件编码器未开启 D3D11 硬件输入时跳过
  }

  const auto tb = hal::compute_export_video_time_base(30, 1);
  int encoded_packets = 0;
  for (int i = 0; i < 6; ++i) {
    auto pb = renderer.context().export_platform_buffer(
        converted.value().frame, hal::PixelFormat::nv12, bt709_sdr);
    ASSERT_TRUE(pb.has_value());
    ASSERT_TRUE(enc.submit_frame_ticks(pb.value(), static_cast<std::int64_t>(i) * tb.ticks_per_frame,
                                       1U, tb.timescale)
                    .ok());
    while (true) {
      auto pkt = core::sync_wait(enc.retrieve_packet());
      if (!pkt.has_value()) {
        ASSERT_EQ(pkt.error(), core::ErrorCode::not_ready);
        break;
      }
      EXPECT_TRUE(!pkt.value().data.empty());
      ++encoded_packets;
    }
  }
  ASSERT_TRUE(enc.flush().ok());
  while (true) {
    auto pkt = core::sync_wait(enc.retrieve_packet());
    if (!pkt.has_value()) {
      break;
    }
    EXPECT_TRUE(!pkt.value().data.empty());
    ++encoded_packets;
  }
  EXPECT_EQ(encoded_packets, 6);
}
#endif
