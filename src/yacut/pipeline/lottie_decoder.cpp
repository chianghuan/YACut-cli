// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/pipeline/lottie_decoder.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <utility>

#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/vector/lottie_animation.hpp"

namespace yacut::pipeline {
namespace {

constexpr std::uint32_t kDefaultMaxDimension = 4096U;
constexpr std::size_t kLottieFramePoolSize = 8U;

void compute_target_size(float raw_w, float raw_h, std::uint32_t max_w, std::uint32_t max_h,
                         std::uint32_t& out_w, std::uint32_t& out_h) noexcept {
  const double w = (raw_w > 0.0F) ? static_cast<double>(raw_w) : 512.0;
  const double h = (raw_h > 0.0F) ? static_cast<double>(raw_h) : 512.0;
  double scale = 1.0;
  if (max_w > 0U && w > static_cast<double>(max_w)) {
    scale = std::min(scale, static_cast<double>(max_w) / w);
  }
  if (max_h > 0U && h > static_cast<double>(max_h)) {
    scale = std::min(scale, static_cast<double>(max_h) / h);
  }
  out_w = static_cast<std::uint32_t>(std::max<long long>(1, std::llround(w * scale)));
  out_h = static_cast<std::uint32_t>(std::max<long long>(1, std::llround(h * scale)));
}

}  // namespace

std::optional<LottieProbeInfo> probe_lottie_file(std::string_view path) {
  if (path.empty()) {
    return std::nullopt;
  }
  std::error_code ec;
  const std::u8string u8(path.begin(), path.end());
  const std::uintmax_t fsize = std::filesystem::file_size(std::filesystem::path(u8), ec);
  if (ec || fsize == 0) {
    return std::nullopt;
  }

  auto anim = vector::LottieAnimation::load_file(path);
  if (!anim) {
    return std::nullopt;
  }

  LottieProbeInfo info;
  compute_target_size(anim.value().width(), anim.value().height(), kDefaultMaxDimension,
                      kDefaultMaxDimension, info.width, info.height);
  info.total_frames = anim.value().total_frames();
  info.duration = std::chrono::nanoseconds(std::max<std::int64_t>(
      1, static_cast<std::int64_t>(std::llround(anim.value().duration_sec() * 1e9))));
  info.fps = anim.value().fps();
  info.file_size_bytes = static_cast<std::uint64_t>(fsize);
  return info;
}

struct LottieAnimationDecoder::Impl {
  std::mutex mutex;
  bool opened = false;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  double fps = 30.0;
  float total_frames = 0.0F;
  std::chrono::nanoseconds duration{0};
  vector::LottieAnimation animation;
  std::unique_ptr<core::FrameBufferPool> pool;

  ~Impl() { close_locked(); }

  void close_locked() noexcept {
    animation = vector::LottieAnimation{};
    pool.reset();
    opened = false;
    width = 0;
    height = 0;
    fps = 30.0;
    total_frames = 0.0F;
    duration = std::chrono::nanoseconds::zero();
  }
};

LottieAnimationDecoder::LottieAnimationDecoder() : impl_(std::make_unique<Impl>()) {}
LottieAnimationDecoder::~LottieAnimationDecoder() = default;

core::Status LottieAnimationDecoder::open(std::string_view path, std::uint32_t max_dimension) {
  auto loaded = vector::LottieAnimation::load_file(path);
  if (!loaded) {
    return loaded.error();
  }

  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->close_locked();

  std::uint32_t dst_w = 0;
  std::uint32_t dst_h = 0;
  const std::uint32_t limit = max_dimension > 0U ? max_dimension : kDefaultMaxDimension;
  compute_target_size(loaded.value().width(), loaded.value().height(), limit, limit, dst_w, dst_h);

  const std::size_t frame_bytes = static_cast<std::size_t>(dst_w) * dst_h * 4U;
  impl_->width = dst_w;
  impl_->height = dst_h;
  impl_->total_frames = loaded.value().total_frames();
  impl_->duration = std::chrono::nanoseconds(std::max<std::int64_t>(
      1, static_cast<std::int64_t>(std::llround(loaded.value().duration_sec() * 1e9))));
  impl_->fps = loaded.value().fps();
  impl_->animation = std::move(loaded.value());
  impl_->pool = std::make_unique<core::FrameBufferPool>(core::byte_buffer_traits(frame_bytes),
                                                        kLottieFramePoolSize);
  impl_->opened = true;
  return {};
}

void LottieAnimationDecoder::close() noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->close_locked();
}

bool LottieAnimationDecoder::opened() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->opened;
}

std::uint32_t LottieAnimationDecoder::width() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->width;
}

std::uint32_t LottieAnimationDecoder::height() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->height;
}

double LottieAnimationDecoder::fps() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->fps;
}

float LottieAnimationDecoder::total_frames() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->total_frames;
}

std::chrono::nanoseconds LottieAnimationDecoder::duration() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->duration;
}

core::Expected<core::FrameRef> LottieAnimationDecoder::render_at(
    std::chrono::nanoseconds source_ts) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  if (!impl_->opened || !impl_->animation.valid() || !impl_->pool) {
    return core::ErrorCode::not_ready;
  }

  const double sec = std::max(0.0, static_cast<double>(source_ts.count()) * 1e-9);
  const double max_frame = std::max(0.0, static_cast<double>(impl_->total_frames) - 1e-3);
  const double frame_no = std::clamp(sec * impl_->fps, 0.0, max_frame);

  core::BufferHandle handle = impl_->pool->acquire();
  if (!handle.valid()) {
    return core::ErrorCode::decode_failed;
  }
  auto* pixels = static_cast<std::uint8_t*>(handle.data());
  const std::size_t stride = static_cast<std::size_t>(impl_->width) * 4U;
  if (!impl_->animation.render_frame_bgra8_straight(frame_no, pixels, impl_->width, impl_->height,
                                                    stride)) {
    return core::ErrorCode::decode_failed;
  }
  return core::FrameRef(std::move(handle));
}

core::Expected<hal::DecodedImage> LottieImageDecoder::decode_file(
    std::string_view path, const hal::ImageDecodeOptions& options) {
  const std::uint32_t max_dim =
      (options.max_width > 0U && options.max_height > 0U)
          ? std::max(options.max_width, options.max_height)
          : (options.max_width > 0U ? options.max_width
                                    : (options.max_height > 0U ? options.max_height
                                                               : kDefaultMaxDimension));
  LottieAnimationDecoder dec;
  if (const core::Status st = dec.open(path, max_dim); !st.ok()) {
    return st.error();
  }
  auto frame = dec.render_at(std::chrono::nanoseconds::zero());
  if (!frame) {
    return frame.error();
  }
  hal::DecodedImage out;
  out.frame = std::move(frame.value());
  out.width = dec.width();
  out.height = dec.height();
  out.stride = dec.width() * 4U;
  out.format = hal::PixelFormat::bgra8;
  out.color = hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::srgb,
                             hal::MatrixCoefficients::identity, hal::ColorRange::full,
                             hal::BitDepth::bit8, hal::AlphaMode::straight};
  return out;
}

}  // namespace yacut::pipeline
