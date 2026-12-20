// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/pipeline/svg_image_decoder.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <thorvg.h>

#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/pipeline/thorvg_init.hpp"

namespace yacut::pipeline {
namespace {

constexpr std::uint64_t kMaxSvgFileBytes = 32ULL * 1024ULL * 1024ULL;
constexpr std::uint32_t kMaxSvgRasterDimension = 8192U;

struct PictureDeleter {
  void operator()(tvg::Picture* pic) const noexcept {
    if (pic != nullptr) {
      tvg::Paint::rel(pic);
    }
  }
};
using PicturePtr = std::unique_ptr<tvg::Picture, PictureDeleter>;

struct SwCanvasDeleter {
  void operator()(tvg::SwCanvas* canvas) const noexcept {
    if (canvas != nullptr) {
      static_cast<void>(canvas->sync());
      delete canvas;
    }
  }
};
using SwCanvasPtr = std::unique_ptr<tvg::SwCanvas, SwCanvasDeleter>;

std::filesystem::path utf8_to_path(std::string_view utf8) {
  const std::u8string u8(utf8.begin(), utf8.end());
  return std::filesystem::path(u8);
}

bool has_svg_extension(const std::filesystem::path& p) {
  std::string ext = p.extension().string();
  for (char& ch : ext) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return ext == ".svg";
}

bool looks_like_svg_header(std::string_view data) noexcept {
  // 跳过 UTF-8 BOM 与前导空白
  std::size_t pos = 0;
  if (data.size() >= 3 && static_cast<unsigned char>(data[0]) == 0xEF &&
      static_cast<unsigned char>(data[1]) == 0xBB &&
      static_cast<unsigned char>(data[2]) == 0xBF) {
    pos = 3;
  }
  while (pos < data.size() && std::isspace(static_cast<unsigned char>(data[pos]))) {
    ++pos;
  }
  if (pos >= data.size() || data[pos] != '<') {
    return false;
  }
  // 在前 4KB 内查找 "<svg" 标记（允许前置 <?xml ...?> / <!-- ... --> / <!DOCTYPE ...>）
  const std::string_view head = data.substr(pos, std::min<std::size_t>(data.size() - pos, 4096U));
  for (std::size_t i = 0; i + 4 <= head.size(); ++i) {
    if (head[i] == '<' && (head[i + 1] == 's' || head[i + 1] == 'S') &&
        (head[i + 2] == 'v' || head[i + 2] == 'V') &&
        (head[i + 3] == 'g' || head[i + 3] == 'G')) {
      if (i + 4 == head.size() || std::isspace(static_cast<unsigned char>(head[i + 4])) ||
          head[i + 4] == '>' || head[i + 4] == '/') {
        return true;
      }
    }
  }
  return false;
}

bool read_svg_bytes(std::string_view path_utf8, std::string& out_bytes,
                    std::uint64_t& out_size) {
  if (path_utf8.empty()) {
    return false;
  }
  const std::filesystem::path fs_path = utf8_to_path(path_utf8);
  std::error_code ec;
  if (!std::filesystem::is_regular_file(fs_path, ec) || ec) {
    return false;
  }
  const std::uint64_t fsize = std::filesystem::file_size(fs_path, ec);
  if (ec || fsize == 0 || fsize > kMaxSvgFileBytes) {
    return false;
  }

  std::ifstream in(fs_path, std::ios::binary);
  if (!in.is_open()) {
    return false;
  }

  // 非 .svg 扩展名先嗅探前 4KB，避免把大视频/PNG/JPEG 全部读入内存。
  if (!has_svg_extension(fs_path)) {
    char probe_buf[4096];
    in.read(probe_buf, static_cast<std::streamsize>(std::min<std::uint64_t>(fsize, sizeof(probe_buf))));
    const std::streamsize got = in.gcount();
    if (got <= 0 || !looks_like_svg_header(std::string_view(probe_buf, static_cast<std::size_t>(got)))) {
      return false;
    }
    in.clear();
    in.seekg(0, std::ios::beg);
  }

  out_bytes.resize(static_cast<std::size_t>(fsize));
  in.read(out_bytes.data(), static_cast<std::streamsize>(fsize));
  if (in.gcount() != static_cast<std::streamsize>(fsize)) {
    out_bytes.clear();
    return false;
  }
  if (!looks_like_svg_header(out_bytes)) {
    out_bytes.clear();
    return false;
  }
  out_size = fsize;
  return true;
}

std::pair<std::uint32_t, std::uint32_t> resolve_raster_size(
    float intrinsic_w, float intrinsic_h, const hal::ImageDecodeOptions& options) noexcept {
  double w = (std::isfinite(intrinsic_w) && intrinsic_w > 0.0F) ? static_cast<double>(intrinsic_w) : 0.0;
  double h = (std::isfinite(intrinsic_h) && intrinsic_h > 0.0F) ? static_cast<double>(intrinsic_h) : 0.0;
  if (w <= 0.0 || h <= 0.0) {
    return {0U, 0U};
  }

  const std::uint32_t cap_w =
      options.max_width > 0 ? std::min(options.max_width, kMaxSvgRasterDimension) : kMaxSvgRasterDimension;
  const std::uint32_t cap_h =
      options.max_height > 0 ? std::min(options.max_height, kMaxSvgRasterDimension) : kMaxSvgRasterDimension;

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
  std::string svg_bytes;
  std::uint64_t fsize = 0;
  if (!read_svg_bytes(path, svg_bytes, fsize)) {
    return std::nullopt;
  }
  ensure_thorvg_initialized();

  PicturePtr pic(tvg::Picture::gen());
  if (!pic) {
    return std::nullopt;
  }
  const std::string rpath = utf8_to_path(path).parent_path().string();
  const tvg::Result loaded = pic->load(
      svg_bytes.data(), static_cast<std::uint32_t>(svg_bytes.size()), "svg",
      rpath.empty() ? nullptr : rpath.c_str(), /*copy=*/true);
  if (loaded != tvg::Result::Success) {
    return std::nullopt;
  }

  float raw_w = 0.0F;
  float raw_h = 0.0F;
  static_cast<void>(pic->size(&raw_w, &raw_h));
  const auto [w, h] = resolve_raster_size(raw_w, raw_h, hal::ImageDecodeOptions{});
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
  std::string svg_bytes;
  std::uint64_t fsize = 0;
  if (!read_svg_bytes(path, svg_bytes, fsize)) {
    return core::ErrorCode::unsupported_format;
  }
  ensure_thorvg_initialized();

  PicturePtr pic(tvg::Picture::gen());
  if (!pic) {
    return core::ErrorCode::decode_failed;
  }
  const std::string rpath = utf8_to_path(path).parent_path().string();
  const tvg::Result loaded = pic->load(
      svg_bytes.data(), static_cast<std::uint32_t>(svg_bytes.size()), "svg",
      rpath.empty() ? nullptr : rpath.c_str(), /*copy=*/true);
  if (loaded != tvg::Result::Success) {
    return core::ErrorCode::decode_failed;
  }

  float raw_w = 0.0F;
  float raw_h = 0.0F;
  static_cast<void>(pic->size(&raw_w, &raw_h));
  const auto [target_w, target_h] = resolve_raster_size(raw_w, raw_h, options);
  if (target_w == 0 || target_h == 0) {
    return core::ErrorCode::decode_failed;
  }
  static_cast<void>(pic->size(static_cast<float>(target_w), static_cast<float>(target_h)));

  const std::size_t out_stride = static_cast<std::size_t>(target_w) * 4U;
  const std::size_t total_bytes = out_stride * target_h;
  core::BufferHandle handle = allocate_bgra_buffer(total_bytes);
  if (!handle.valid()) {
    return core::ErrorCode::decode_failed;
  }

  SwCanvasPtr canvas(tvg::SwCanvas::gen());
  if (!canvas) {
    return core::ErrorCode::decode_failed;
  }
  auto* pixels = static_cast<std::uint32_t*>(handle.data());
  // 小端 ARGB8888S 内存字节序为 [B, G, R, A] + Straight Alpha，零反预乘直出 BGRA8。
  if (canvas->target(pixels, target_w, target_w, target_h, tvg::ColorSpace::ARGB8888S) !=
      tvg::Result::Success) {
    return core::ErrorCode::decode_failed;
  }
  if (canvas->add(pic.get()) != tvg::Result::Success) {
    return core::ErrorCode::decode_failed;
  }
  // SwCanvas::add 成功后由 canvas 接管 Picture 生命周期。
  [[maybe_unused]] tvg::Picture* transferred_pic = pic.release();

  const tvg::Result upd = canvas->update();
  if (upd != tvg::Result::Success && upd != tvg::Result::InsufficientCondition) {
    return core::ErrorCode::decode_failed;
  }
  if (canvas->draw(/*clear=*/true) != tvg::Result::Success ||
      canvas->sync() != tvg::Result::Success) {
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
