// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "support/test_framework.hpp"
#include "yacut/core/hdr_display_policy.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/editor/bgra_utils.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/grabber.hpp"
#include "yacut/ffmpeg/soft_image_decoder.hpp"
#include "yacut/ffmpeg/soft_image_encoder.hpp"
#include "yacut/hal/image_encoder.hpp"
#include "yacut/hal/media_info.hpp"
#include "yacut/hal/renderer.hpp"

#if defined(__APPLE__)
#include "yacut/platform/apple/apple_backends.hpp"
#include "yacut/platform/apple/imageio_image_encoder.hpp"
#endif

namespace {

using yacut::core::ErrorCode;
using yacut::core::Expected;
using yacut::core::HdrDisplayMode;
using yacut::core::VulkanSurfaceFormatCandidate;
using yacut::core::VulkanSwapchainFormatChoice;
using yacut::core::frame_prefers_hdr_passthrough;
using yacut::core::kVkColorSpaceExtendedSrgbLinearExt;
using yacut::core::kVkColorSpaceHdr10St2084Ext;
using yacut::core::kVkColorSpaceSrgbNonlinearKhr;
using yacut::core::kVkFormatA2B10G10R10UnormPack32;
using yacut::core::kVkFormatB8G8R8A8Unorm;
using yacut::core::kVkFormatR16G16B16A16Sfloat;
using yacut::core::kVkFormatR8G8B8A8Unorm;
using yacut::core::pack_vulkan_present_color_flags;
using yacut::core::select_vulkan_swapchain_format;
using yacut::editor::ContactSheetOptions;
using yacut::editor::EditorConfig;
using yacut::editor::GrabSaveOptions;
using yacut::editor::YACutEditor;
using yacut::ffmpeg::FFmpegSoftImageDecoder;
using yacut::ffmpeg::FFmpegSoftImageEncoder;
using yacut::hal::BitDepth;
using yacut::hal::ColorInfo;
using yacut::hal::ColorPrimaries;
using yacut::hal::ColorRange;
using yacut::hal::DecodedImage;
using yacut::hal::ImageEncodeFormat;
using yacut::hal::ImageEncodeOptions;
using yacut::hal::ImageInput;
using yacut::hal::MatrixCoefficients;
using yacut::hal::PixelFormat;
using yacut::hal::TransferFunction;

struct TempDir {
  std::filesystem::path path;
  explicit TempDir(const char* tag) {
    path = std::filesystem::temp_directory_path() /
           (std::string("yacut_hdr_webp_") + tag + "_" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

class LocalAssetOpener final : public yacut::draft::AssetOpener {
 public:
  Expected<yacut::core::SourceId> open(std::string_view /*asset_id*/,
                                       std::string_view resolved_path) override {
    if (!std::filesystem::exists(std::filesystem::path(resolved_path))) {
      return ErrorCode::container_open_failed;
    }
    return next_id_++;
  }

 private:
  yacut::core::SourceId next_id_ = 1;
};

std::string read_text_file(const std::filesystem::path& p) {
  std::ifstream in(p, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

bool has_webp_riff_header(const std::vector<std::uint8_t>& bytes) noexcept {
  return bytes.size() >= 16U && std::memcmp(bytes.data(), "RIFF", 4) == 0 &&
         std::memcmp(bytes.data() + 8, "WEBP", 4) == 0;
}

std::vector<std::uint8_t> read_file_bytes(const std::filesystem::path& p) {
  std::ifstream in(p, std::ios::binary);
  return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(in),
                                   std::istreambuf_iterator<char>());
}

std::vector<std::uint8_t> make_gradient_alpha_bgra(std::uint32_t w, std::uint32_t h) {
  std::vector<std::uint8_t> buf(static_cast<std::size_t>(w) * h * 4U);
  for (std::uint32_t y = 0; y < h; ++y) {
    for (std::uint32_t x = 0; x < w; ++x) {
      std::uint8_t* px = buf.data() + (static_cast<std::size_t>(y) * w + x) * 4U;
      px[0] = static_cast<std::uint8_t>((x * 255U) / std::max<std::uint32_t>(1U, w - 1U));  // B
      px[1] = static_cast<std::uint8_t>((y * 255U) / std::max<std::uint32_t>(1U, h - 1U));  // G
      px[2] = static_cast<std::uint8_t>(((x + y) * 127U) / std::max<std::uint32_t>(1U, w + h));  // R
      // 三段 Alpha：左透明、中半透明、右不透明
      if (x < w / 3U) {
        px[3] = 0U;
      } else if (x < (2U * w) / 3U) {
        px[3] = 140U;
      } else {
        px[3] = 255U;
      }
    }
  }
  return buf;
}

}  // namespace

// ─── 1. Vulkan HDR10 / scRGB / SDR SwapChain 协商策略测试 ───

TEST(HdrDisplayPolicy, PreferHdrSelectsHdr10PqFirst) {
  const std::array<VulkanSurfaceFormatCandidate, 4> formats = {{
      {kVkFormatB8G8R8A8Unorm, kVkColorSpaceSrgbNonlinearKhr},
      {kVkFormatR16G16B16A16Sfloat, kVkColorSpaceExtendedSrgbLinearExt},
      {kVkFormatA2B10G10R10UnormPack32, kVkColorSpaceHdr10St2084Ext},
      {kVkFormatR8G8B8A8Unorm, kVkColorSpaceSrgbNonlinearKhr},
  }};
  const VulkanSwapchainFormatChoice c =
      select_vulkan_swapchain_format(formats, /*prefer_hdr=*/true, /*colorspace_ok=*/true);
  ASSERT_TRUE(c.valid);
  EXPECT_EQ(c.format, kVkFormatA2B10G10R10UnormPack32);
  EXPECT_EQ(c.color_space, kVkColorSpaceHdr10St2084Ext);
  EXPECT_EQ(c.mode, HdrDisplayMode::hdr10_pq);
}

TEST(HdrDisplayPolicy, PreferHdrFallsBackToScRgbExtendedLinear) {
  const std::array<VulkanSurfaceFormatCandidate, 2> formats = {{
      {kVkFormatB8G8R8A8Unorm, kVkColorSpaceSrgbNonlinearKhr},
      {kVkFormatR16G16B16A16Sfloat, kVkColorSpaceExtendedSrgbLinearExt},
  }};
  const VulkanSwapchainFormatChoice c =
      select_vulkan_swapchain_format(formats, /*prefer_hdr=*/true, /*colorspace_ok=*/true);
  ASSERT_TRUE(c.valid);
  EXPECT_EQ(c.format, kVkFormatR16G16B16A16Sfloat);
  EXPECT_EQ(c.color_space, kVkColorSpaceExtendedSrgbLinearExt);
  EXPECT_EQ(c.mode, HdrDisplayMode::extended_linear);
}

TEST(HdrDisplayPolicy, FallsBackToSdrWhenColorspaceExtMissingOrPreferSdr) {
  const std::array<VulkanSurfaceFormatCandidate, 3> formats = {{
      {kVkFormatA2B10G10R10UnormPack32, kVkColorSpaceHdr10St2084Ext},
      {kVkFormatR8G8B8A8Unorm, kVkColorSpaceSrgbNonlinearKhr},
      {kVkFormatB8G8R8A8Unorm, kVkColorSpaceSrgbNonlinearKhr},
  }};

  const VulkanSwapchainFormatChoice no_ext =
      select_vulkan_swapchain_format(formats, /*prefer_hdr=*/true, /*colorspace_ok=*/false);
  ASSERT_TRUE(no_ext.valid);
  EXPECT_EQ(no_ext.format, kVkFormatB8G8R8A8Unorm);
  EXPECT_EQ(no_ext.color_space, kVkColorSpaceSrgbNonlinearKhr);
  EXPECT_EQ(no_ext.mode, HdrDisplayMode::sdr);

  const VulkanSwapchainFormatChoice sdr_only =
      select_vulkan_swapchain_format(formats, /*prefer_hdr=*/false, /*colorspace_ok=*/true);
  ASSERT_TRUE(sdr_only.valid);
  EXPECT_EQ(sdr_only.format, kVkFormatB8G8R8A8Unorm);
  EXPECT_EQ(sdr_only.mode, HdrDisplayMode::sdr);
}

TEST(HdrDisplayPolicy, FramePrefersHdrPassthroughAndColorFlagsPacking) {
  ColorInfo sdr_color{ColorPrimaries::bt709, TransferFunction::srgb, MatrixCoefficients::identity,
                      ColorRange::full, BitDepth::bit8};
  EXPECT_FALSE(frame_prefers_hdr_passthrough(PixelFormat::bgra8, sdr_color));
  EXPECT_FALSE(frame_prefers_hdr_passthrough(PixelFormat::rgba16f, sdr_color));

  ColorInfo hdr_bt2020{ColorPrimaries::bt2020, TransferFunction::linear,
                       MatrixCoefficients::identity, ColorRange::full, BitDepth::bit10};
  EXPECT_TRUE(frame_prefers_hdr_passthrough(PixelFormat::rgba16f, hdr_bt2020));
  EXPECT_FALSE(frame_prefers_hdr_passthrough(PixelFormat::bgra8, hdr_bt2020));

  ColorInfo p3_linear{ColorPrimaries::display_p3, TransferFunction::linear,
                      MatrixCoefficients::identity, ColorRange::full, BitDepth::bit8};
  EXPECT_TRUE(frame_prefers_hdr_passthrough(PixelFormat::rgba16f, p3_linear));

  ColorInfo pq_hdr = sdr_color;
  pq_hdr.transfer = TransferFunction::pq;
  EXPECT_TRUE(frame_prefers_hdr_passthrough(PixelFormat::rgba16f, pq_hdr));

  ColorInfo hlg_hdr = sdr_color;
  hlg_hdr.transfer = TransferFunction::hlg;
  EXPECT_TRUE(frame_prefers_hdr_passthrough(PixelFormat::rgb10a2, hlg_hdr));

  EXPECT_EQ(pack_vulkan_present_color_flags(false, HdrDisplayMode::sdr), 0U);
  EXPECT_EQ(pack_vulkan_present_color_flags(true, HdrDisplayMode::sdr), 1U);
  EXPECT_EQ(pack_vulkan_present_color_flags(true, HdrDisplayMode::hdr10_pq), 3U);
  EXPECT_EQ(pack_vulkan_present_color_flags(true, HdrDisplayMode::extended_linear), 5U);
}

// ─── 2. WebP 图片编码（libwebp 有损/无损含 Alpha + 内置 RFC 9649 VP8L 兜底）───

TEST(WebpImageEncoder, BuiltinVp8lFallbackIsBitExactWithAlphaAndOddDimensions) {
  constexpr std::uint32_t kW = 37;
  constexpr std::uint32_t kH = 29;
  const std::vector<std::uint8_t> src = make_gradient_alpha_bgra(kW, kH);

  ImageInput input{};
  input.data = src.data();
  input.width = kW;
  input.height = kH;
  input.stride = kW * 4U;
  input.format = PixelFormat::bgra8;

  Expected<std::vector<std::uint8_t>> encoded =
      FFmpegSoftImageEncoder::encode_webp_vp8l_builtin(input);
  ASSERT_TRUE(encoded.has_value());
  ASSERT_TRUE(has_webp_riff_header(encoded.value()));
  ASSERT_EQ(std::memcmp(encoded.value().data() + 12, "VP8L", 4), 0);

  TempDir tmp("vp8l_builtin");
  const auto out_path = tmp.path / "builtin.webp";
  {
    std::ofstream f(out_path, std::ios::binary);
    f.write(reinterpret_cast<const char*>(encoded.value().data()),
            static_cast<std::streamsize>(encoded.value().size()));
  }

  FFmpegSoftImageDecoder decoder;
  Expected<DecodedImage> decoded = decoder.decode_file(out_path.string());
  ASSERT_TRUE(decoded.has_value());
  ASSERT_EQ(decoded.value().width, kW);
  ASSERT_EQ(decoded.value().height, kH);
  EXPECT_EQ(decoded.value().color.transfer, TransferFunction::srgb);
  const auto* dec_px = decoded.value().frame.as<std::uint8_t>();
  ASSERT_TRUE(dec_px != nullptr);
  for (std::uint32_t y = 0; y < kH; ++y) {
    const std::uint8_t* dec_row = dec_px + static_cast<std::size_t>(y) * decoded.value().stride;
    const std::uint8_t* src_row = src.data() + static_cast<std::size_t>(y) * kW * 4U;
    ASSERT_EQ(std::memcmp(dec_row, src_row, static_cast<std::size_t>(kW) * 4U), 0);
  }
}

TEST(WebpImageEncoder, LossyAndLosslessEncodeRoundTripPreservesAlpha) {
  constexpr std::uint32_t kW = 64;
  constexpr std::uint32_t kH = 48;
  const std::vector<std::uint8_t> src = make_gradient_alpha_bgra(kW, kH);

  ImageInput input{};
  input.data = src.data();
  input.width = kW;
  input.height = kH;
  input.stride = kW * 4U;
  input.format = PixelFormat::bgra8;

  FFmpegSoftImageEncoder encoder;
  FFmpegSoftImageDecoder decoder;
  TempDir tmp("webp_rt");

  // 1) Lossless WebP
  {
    ImageEncodeOptions opts{};
    opts.format = ImageEncodeFormat::webp;
    opts.webp_lossless = true;
    opts.webp_quality = 90;
    const auto lossless_path = tmp.path / "lossless.webp";
    ASSERT_TRUE(encoder.encode_to_file(input, lossless_path.string(), opts).ok());

    const auto bytes = read_file_bytes(lossless_path);
    ASSERT_TRUE(has_webp_riff_header(bytes));

    Expected<DecodedImage> dec = decoder.decode_file(lossless_path.string());
    ASSERT_TRUE(dec.has_value());
    ASSERT_EQ(dec.value().width, kW);
    ASSERT_EQ(dec.value().height, kH);
    const auto* px = dec.value().frame.as<std::uint8_t>();
    ASSERT_TRUE(px != nullptr);
    // 无损模式对不透明与半透明像素均应保持精确 Alpha，且可见区域颜色严格一致。
    const std::uint8_t* mid_px =
        px + static_cast<std::size_t>(kH / 2U) * dec.value().stride + (kW / 2U) * 4U;
    EXPECT_EQ(mid_px[3U], 140U);
    const std::uint8_t* op_px =
        px + static_cast<std::size_t>(kH / 2U) * dec.value().stride + (kW - 4U) * 4U;
    const std::size_t opaque_idx = (static_cast<std::size_t>(kH / 2U) * kW + (kW - 4U)) * 4U;
    EXPECT_EQ(op_px[0U], src[opaque_idx + 0U]);
    EXPECT_EQ(op_px[1U], src[opaque_idx + 1U]);
    EXPECT_EQ(op_px[2U], src[opaque_idx + 2U]);
    EXPECT_EQ(op_px[3U], 255U);
  }

  // 2) Lossy WebP (with Alpha)
  {
    ImageEncodeOptions opts{};
    opts.format = ImageEncodeFormat::webp;
    opts.webp_lossless = false;
    opts.webp_quality = 85;
    const auto lossy_path = tmp.path / "lossy.webp";
    ASSERT_TRUE(encoder.encode_to_file(input, lossy_path.string(), opts).ok());

    const auto bytes = read_file_bytes(lossy_path);
    ASSERT_TRUE(has_webp_riff_header(bytes));

    Expected<DecodedImage> dec = decoder.decode_file(lossy_path.string());
    ASSERT_TRUE(dec.has_value());
    ASSERT_EQ(dec.value().width, kW);
    ASSERT_EQ(dec.value().height, kH);
    const auto* px = dec.value().frame.as<std::uint8_t>();
    ASSERT_TRUE(px != nullptr);
    const std::uint8_t* left_px =
        px + static_cast<std::size_t>(kH / 2U) * dec.value().stride + 4U * 4U;
    const std::uint8_t* mid_px =
        px + static_cast<std::size_t>(kH / 2U) * dec.value().stride + (kW / 2U) * 4U;
    const std::uint8_t* right_px =
        px + static_cast<std::size_t>(kH / 2U) * dec.value().stride + (kW - 4U) * 4U;
    EXPECT_TRUE(left_px[3U] <= 8U);
    EXPECT_NEAR(static_cast<double>(mid_px[3U]), 140.0, 12.0);
    EXPECT_TRUE(right_px[3U] >= 247U);
  }
}

TEST(WebpImageEncoder, LossyWebpIsSmallerThanPngOnTexturedImage) {
  constexpr std::uint32_t kW = 256;
  constexpr std::uint32_t kH = 192;
  std::vector<std::uint8_t> pixels(static_cast<std::size_t>(kW) * kH * 4U);
  for (std::uint32_t y = 0; y < kH; ++y) {
    for (std::uint32_t x = 0; x < kW; ++x) {
      std::uint8_t* px = pixels.data() + (static_cast<std::size_t>(y) * kW + x) * 4U;
      const double fx = static_cast<double>(x) * 0.08;
      const double fy = static_cast<double>(y) * 0.07;
      const std::uint32_t hash = (x * 2654435761U ^ y * 2246822519U) >> 24U;
      px[0] = static_cast<std::uint8_t>(std::clamp(128.0 + 70.0 * std::sin(fx + fy) + (hash & 15U),
                                                   0.0, 255.0));
      px[1] = static_cast<std::uint8_t>(std::clamp(128.0 + 70.0 * std::cos(fx * 1.3 - fy) + ((hash >> 2) & 15U),
                                                   0.0, 255.0));
      px[2] = static_cast<std::uint8_t>(std::clamp(128.0 + 70.0 * std::sin(fx * 0.7 - fy * 1.1) + ((hash >> 4) & 15U),
                                                   0.0, 255.0));
      px[3] = 255U;
    }
  }

  ImageInput input{};
  input.data = pixels.data();
  input.width = kW;
  input.height = kH;
  input.stride = kW * 4U;
  input.format = PixelFormat::bgra8;

  FFmpegSoftImageEncoder encoder;
  ImageEncodeOptions png_opts{};
  png_opts.format = ImageEncodeFormat::png;
  Expected<std::vector<std::uint8_t>> png = encoder.encode_to_memory(input, png_opts);
  ASSERT_TRUE(png.has_value());

  ImageEncodeOptions webp_opts{};
  webp_opts.format = ImageEncodeFormat::webp;
  webp_opts.webp_lossless = false;
  webp_opts.webp_quality = 80;
  Expected<std::vector<std::uint8_t>> webp = encoder.encode_to_memory(input, webp_opts);
  ASSERT_TRUE(webp.has_value());
  ASSERT_TRUE(has_webp_riff_header(webp.value()));
  // 若构建启用了 libwebp，有损 WebP 应显著小于 PNG。
  if (std::memcmp(webp.value().data() + 12, "VP8L", 4) != 0) {
    EXPECT_TRUE(webp.value().size() * 2U < png.value().size());
  }
}

TEST(WebpImageEncoder, GrabberSaveAndContactSheetSupportWebpWithPlatformFallback) {
  TempDir tmp("grabber_webp");

  const std::filesystem::path draft_file =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / "drafts" /
      "12-preview-image-overlay-720p.json";
  ASSERT_TRUE(std::filesystem::exists(draft_file));

  EditorConfig cfg{};
  cfg.resource_root = draft_file.parent_path().string();
  cfg.asset_opener = std::make_shared<LocalAssetOpener>();
  cfg.prefer_gpu = false;
  Expected<std::unique_ptr<YACutEditor>> created = YACutEditor::create(std::move(cfg));
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
#if defined(__APPLE__)
  // 注册 Apple ImageIO 后验证 ImageIO 返回 unsupported_format 时自动无缝回落至 FFmpeg WebP 编码器。
  static_cast<void>(yacut::platform::apple::register_apple_backends(editor.backends()));
  const std::vector<std::uint8_t> sample = make_gradient_alpha_bgra(16, 16);
  ImageInput sample_in{sample.data(), 16, 16, 16 * 4U, PixelFormat::bgra8};
  yacut::platform::apple::ImageIOImageEncoder imageio_enc;
  ImageEncodeOptions webp_check{};
  webp_check.format = ImageEncodeFormat::webp;
  EXPECT_EQ(imageio_enc.encode_to_memory(sample_in, webp_check).error(),
            ErrorCode::unsupported_format);
#endif

  ASSERT_TRUE(editor.load(read_text_file(draft_file)).ok());
  ASSERT_TRUE(editor.attach_grabber().ok());

  EXPECT_EQ(yacut::editor::detail::image_format_extension(ImageEncodeFormat::webp), ".webp");

  GrabSaveOptions save_opts{};
  save_opts.grab.width = 320;
  save_opts.grab.height = 0;
  save_opts.format = ImageEncodeFormat::webp;
  save_opts.webp_quality = 82;
  const auto single_out = tmp.path / "frame.webp";
  ASSERT_TRUE(editor.grabber().save(std::chrono::milliseconds(1000), single_out.string(), save_opts).ok());
  ASSERT_TRUE(has_webp_riff_header(read_file_bytes(single_out)));

  ContactSheetOptions sheet_opts{};
  sheet_opts.columns = 2;
  sheet_opts.rows = 1;
  sheet_opts.cell_width = 160;
  sheet_opts.format = ImageEncodeFormat::webp;
  sheet_opts.webp_quality = 80;
  const auto sheet_out = tmp.path / "sheet.webp";
  ASSERT_TRUE(editor.grabber().save_contact_sheet(sheet_out.string(), sheet_opts).ok());
  ASSERT_TRUE(has_webp_riff_header(read_file_bytes(sheet_out)));

  FFmpegSoftImageDecoder decoder;
  Expected<DecodedImage> sheet_dec = decoder.decode_file(sheet_out.string());
  ASSERT_TRUE(sheet_dec.has_value());
  EXPECT_TRUE(sheet_dec.value().width > 320U);
  EXPECT_TRUE(sheet_dec.value().height > 90U);
}
