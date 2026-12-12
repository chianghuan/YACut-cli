// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/windows/wic_image_decoder.hpp"
#include "yacut/platform/windows/wic_image_encoder.hpp"
#include "yacut/platform/windows/windows_backends.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/error.hpp"
#include "support/test_framework.hpp"

namespace {

using yacut::core::BackendKind;
using yacut::core::BackendRegistry;
using yacut::core::ErrorCode;
using yacut::core::Expected;
using yacut::hal::DecodedImage;
using yacut::hal::ImageDecodeOptions;
using yacut::hal::PixelFormat;
using yacut::platform::windows::WicImageDecoder;
using yacut::platform::windows::kWicImageDecoderName;
using yacut::platform::windows::register_windows_backends;

std::filesystem::path sample_png_path() {
  return std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / "media-720p" /
         "badge-overlay.png";
}

}  // namespace

TEST(WicImageDecoder, RegistersViaBackendRegistryAndDecodesTransparentPng) {
  BackendRegistry registry;
  ASSERT_TRUE(register_windows_backends(registry).ok());
  EXPECT_TRUE(registry.supports(BackendKind::image_decoder, kWicImageDecoderName));

  auto created = registry.create(BackendKind::image_decoder, kWicImageDecoderName);
  ASSERT_TRUE(created.has_value());
  auto* decoder = dynamic_cast<yacut::hal::IImageDecoder*>(created.value().get());
  ASSERT_TRUE(decoder != nullptr);

  const std::filesystem::path png_path = sample_png_path();
  ASSERT_TRUE(std::filesystem::exists(png_path));

  const Expected<DecodedImage> decoded = decoder->decode_file(png_path.string());
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded.value().width, 360U);
  EXPECT_EQ(decoded.value().height, 110U);
  EXPECT_EQ(decoded.value().format, PixelFormat::bgra8);
  ASSERT_TRUE(decoded.value().frame.valid());

  const auto* px = decoded.value().frame.as<std::uint8_t>();
  // 圆角外左上角 (0, 0) 必须完全透明（alpha == 0）。
  EXPECT_EQ(px[3], 0U);
  // 中心半透明毛玻璃背景 (180, 90) 应保留半透明 alpha（非 0 且非 255）。
  const std::size_t mid = (90U * 360U + 180U) * 4U;
  EXPECT_TRUE(px[mid + 3] > 0U && px[mid + 3] < 255U);
}

TEST(WicImageDecoder, DownsamplesAndHandlesMissingFile) {
  WicImageDecoder decoder;
  ImageDecodeOptions opts;
  opts.max_width = 180;
  opts.max_height = 180;
  const Expected<DecodedImage> decoded = decoder.decode_file(sample_png_path().string(), opts);
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded.value().width, 180U);
  EXPECT_EQ(decoded.value().height, 55U);

  EXPECT_EQ(decoder.decode_file("").error(), ErrorCode::invalid_argument);
  EXPECT_EQ(decoder.decode_file("nonexistent_wic_file_99999.png").error(),
            ErrorCode::container_open_failed);
}

TEST(WicImageEncoder, RegistersAndEncodesPngJpegBmpWhileDelegatingYuvToFallback) {
  BackendRegistry registry;
  ASSERT_TRUE(register_windows_backends(registry).ok());
  EXPECT_TRUE(registry.supports(BackendKind::image_encoder,
                                yacut::platform::windows::kWicImageEncoderName));

  auto created = registry.create(BackendKind::image_encoder,
                                 yacut::platform::windows::kWicImageEncoderName);
  ASSERT_TRUE(created.has_value());
  auto* encoder = dynamic_cast<yacut::hal::IImageEncoder*>(created.value().get());
  ASSERT_TRUE(encoder != nullptr);

  std::vector<std::uint8_t> bgra(4U * 4U * 4U, 0);
  for (std::size_t i = 0; i < 16U; ++i) {
    bgra[i * 4 + 0] = 20;
    bgra[i * 4 + 1] = 140;
    bgra[i * 4 + 2] = 230;
    bgra[i * 4 + 3] = (i == 0) ? 96 : 255;
  }
  yacut::hal::ImageInput input{bgra.data(), 4, 4, 16, PixelFormat::bgra8};

  const std::filesystem::path tmp =
      std::filesystem::temp_directory_path() /
      ("yacut_wic_enc_" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(tmp);

  WicImageDecoder decoder;
  // PNG 往返保留 Alpha
  const std::filesystem::path png_path = tmp / "wic.png";
  yacut::hal::ImageEncodeOptions png_opts;
  png_opts.format = yacut::hal::ImageEncodeFormat::png;
  ASSERT_TRUE(encoder->encode_to_file(input, png_path.string(), png_opts).ok());
  const auto dec_png = decoder.decode_file(png_path.string());
  ASSERT_TRUE(dec_png.has_value());
  EXPECT_EQ(dec_png.value().width, 4U);
  EXPECT_EQ(dec_png.value().height, 4U);
  EXPECT_EQ(dec_png.value().frame.as<std::uint8_t>()[3], 96U);

  // JPEG / BMP
  const std::filesystem::path jpg_path = tmp / "wic.jpg";
  yacut::hal::ImageEncodeOptions jpg_opts;
  jpg_opts.format = yacut::hal::ImageEncodeFormat::jpeg;
  jpg_opts.jpeg_quality = 90;
  ASSERT_TRUE(encoder->encode_to_file(input, jpg_path.string(), jpg_opts).ok());
  EXPECT_TRUE(decoder.decode_file(jpg_path.string()).has_value());

  const std::filesystem::path bmp_path = tmp / "wic.bmp";
  yacut::hal::ImageEncodeOptions bmp_opts;
  bmp_opts.format = yacut::hal::ImageEncodeFormat::bmp;
  ASSERT_TRUE(encoder->encode_to_file(input, bmp_path.string(), bmp_opts).ok());
  EXPECT_TRUE(decoder.decode_file(bmp_path.string()).has_value());

  // YUV420P 返回 unsupported_format，交由上层回落 FFmpegSoftImageEncoder
  yacut::hal::ImageEncodeOptions yuv_opts;
  yuv_opts.format = yacut::hal::ImageEncodeFormat::yuv420p;
  EXPECT_EQ(encoder->encode_to_memory(input, yuv_opts).error(), ErrorCode::unsupported_format);

  std::error_code ec;
  std::filesystem::remove_all(tmp, ec);
}
