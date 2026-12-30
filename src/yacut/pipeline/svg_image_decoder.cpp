// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/pipeline/svg_image_decoder.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>

#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/vector/svg_document.hpp"

namespace yacut::pipeline {
namespace {

constexpr std::uint32_t kMaxSvgRasterDimension = 8192U;

std::filesystem::path utf8_to_path(std::string_view utf8) {
  const std::u8string u8(utf8.begin(), utf8.end());
  return std::filesystem::path(u8);
}

std::pair<std::uint32_t, std::uint32_t> resolve_raster_size(
    float intrinsic_w, float intrinsic_h, const hal::ImageDecodeOptions& options) noexcept {
  const double w =
      (std::isfinite(intrinsic_w) && intrinsic_w > 0.0F) ? static_cast<double>(intrinsic_w) : 0.0;
  const double h =
      (std::isfinite(intrinsic_h) && intrinsic_h > 0.0F) ? static_cast<double>(intrinsic_h) : 0.0;
  if (w <= 0.0 || h <= 0.0) {
    return {0U, 0U};
  }

  const std::uint32_t cap_w = options.max_width > 0
                                  ? std::min(options.max_width, kMaxSvgRasterDimension)
                                  : kMaxSvgRasterDimension;
  const std::uint32_t cap_h = options.max_height > 0
                                  ? std::min(options.max_height, kMaxSvgRasterDimension)
                                  : kMaxSvgRasterDimension;

  double scale = 1.0;
  if (w > static_cast<double>(cap_w)) {
    scale = std::min(scale, static_cast<double>(cap_w) / w);
  }
  if (h > static_cast<double>(cap_h)) {
    scale = std::min(scale, static_cast<double>(cap_h) / h);
  }

  const auto out_w = static_cast<std::uint32_t>(
      std::clamp<std::int64_t>(std::llround(w * scale), 1, static_cast<std::int64_t>(cap_w)));
  const auto out_h = static_cast<std::uint32_t>(
      std::clamp<std::int64_t>(std::llround(h * scale), 1, static_cast<std::int64_t>(cap_h)));
  return {out_w, out_h};
}

core::BufferHandle allocate_bgra_buffer(std::size_t bytes) {
  auto pool = std::make_unique<core::FrameBufferPool>(core::byte_buffer_traits(bytes), 1);
  return pool->acquire();
}

}  // namespace

std::optional<SvgProbeInfo> probe_svg_file(std::string_view path) {
  if (path.empty()) {
    return std::nullopt;
  }
  std::error_code ec;
  const std::filesystem::path fs_path = utf8_to_path(path);
  const std::uint64_t fsize = std::filesystem::file_size(fs_path, ec);
  if (ec || fsize == 0) {
    return std::nullopt;
  }

  auto doc = vector::SvgDocument::load_file(path);
  if (!doc) {
    return std::nullopt;
  }
  const auto [w, h] = resolve_raster_size(doc.value().intrinsic_width(),
                                          doc.value().intrinsic_height(),
                                          hal::ImageDecodeOptions{});
  if (w == 0 || h == 0) {
    return std::nullopt;
  }
  SvgProbeInfo info;
  info.width = w;
  info.height = h;
  info.file_size_bytes = fsize;
  return info;
}

core::Expected<hal::DecodedImage> SvgImageDecoder::decode_file(
    std::string_view path, const hal::ImageDecodeOptions& options) {
  auto doc = vector::SvgDocument::load_file(path);
  if (!doc) {
    return doc.error();
  }

  const auto [target_w, target_h] =
      resolve_raster_size(doc.value().intrinsic_width(), doc.value().intrinsic_height(), options);
  if (target_w == 0 || target_h == 0) {
    return core::ErrorCode::decode_failed;
  }

  const std::size_t out_stride = static_cast<std::size_t>(target_w) * 4U;
  const std::size_t total_bytes = out_stride * target_h;
  core::BufferHandle handle = allocate_bgra_buffer(total_bytes);
  if (!handle.valid()) {
    return core::ErrorCode::decode_failed;
  }

  auto* pixels = static_cast<std::uint8_t*>(handle.data());
  if (!doc.value().rasterize_bgra8_straight(pixels, target_w, target_h, out_stride)) {
    return core::ErrorCode::decode_failed;
  }

  hal::DecodedImage out;
  out.frame = core::FrameRef(std::move(handle));
  out.width = target_w;
  out.height = target_h;
  out.stride = static_cast<std::uint32_t>(out_stride);
  out.format = hal::PixelFormat::bgra8;
  out.color = hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::srgb,
                             hal::MatrixCoefficients::identity, hal::ColorRange::full,
                             hal::BitDepth::bit8, hal::AlphaMode::straight};
  return out;
}

}  // namespace yacut::pipeline
