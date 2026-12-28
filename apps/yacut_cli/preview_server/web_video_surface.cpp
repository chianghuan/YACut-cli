// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "preview_server/web_video_surface.hpp"

#include <algorithm>
#include <cstring>
#include <utility>

namespace yacut::preview_server {

namespace {

constexpr std::size_t kYcfrHeaderSize = 28;
constexpr std::uint8_t kCodecJpeg = 1;

inline void write_u16_le(std::uint8_t* p, std::uint16_t v) noexcept {
  p[0] = static_cast<std::uint8_t>(v & 0xFFU);
  p[1] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
}

inline void write_u32_le(std::uint8_t* p, std::uint32_t v) noexcept {
  p[0] = static_cast<std::uint8_t>(v & 0xFFU);
  p[1] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
  p[2] = static_cast<std::uint8_t>((v >> 16U) & 0xFFU);
  p[3] = static_cast<std::uint8_t>((v >> 24U) & 0xFFU);
}

inline void write_i64_le(std::uint8_t* p, std::int64_t v) noexcept {
  const auto u = static_cast<std::uint64_t>(v);
  for (int i = 0; i < 8; ++i) {
    p[i] = static_cast<std::uint8_t>((u >> (i * 8)) & 0xFFU);
  }
}

}  // namespace

WebStreamVideoSurface::WebStreamVideoSurface(std::unique_ptr<yacut::hal::IImageEncoder> encoder,
                                             int jpeg_quality, PacketCallback on_packet,
                                             StateProvider state_provider)
    : jpeg_quality_(std::clamp(jpeg_quality, 1, 100)),
      on_packet_(std::move(on_packet)),
      state_provider_(std::move(state_provider)),
      encoder_(std::move(encoder)) {
  worker_ = std::thread(&WebStreamVideoSurface::worker_loop, this);
}

WebStreamVideoSurface::~WebStreamVideoSurface() { stop(); }

void WebStreamVideoSurface::set_viewport_size(std::uint32_t width, std::uint32_t height) noexcept {
  if (width > 0) {
    viewport_width_.store(width, std::memory_order_relaxed);
  }
  if (height > 0) {
    viewport_height_.store(height, std::memory_order_relaxed);
  }
}

void WebStreamVideoSurface::set_encoder(std::unique_ptr<yacut::hal::IImageEncoder> encoder) {
  std::lock_guard<std::mutex> lock(encoder_mutex_);
  encoder_ = std::move(encoder);
}

void WebStreamVideoSurface::stop() {
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (stop_requested_) {
      return;
    }
    stop_requested_ = true;
  }
  queue_cv_.notify_all();
  if (worker_.joinable()) {
    worker_.join();
  }
}

std::vector<std::uint8_t> WebStreamVideoSurface::last_packet() const {
  std::lock_guard<std::mutex> lock(last_packet_mutex_);
  return last_packet_;
}

void WebStreamVideoSurface::clear_last_packet() {
  std::lock_guard<std::mutex> lock(last_packet_mutex_);
  last_packet_.clear();
}

yacut::hal::SurfaceInfo WebStreamVideoSurface::info() const {
  return yacut::hal::SurfaceInfo{viewport_width_.load(std::memory_order_relaxed),
                                 viewport_height_.load(std::memory_order_relaxed)};
}

yacut::core::Status WebStreamVideoSurface::present(const yacut::core::VideoToken& token,
                                                   const yacut::core::FrameRef& frame) {
  const auto* texture = frame.as<yacut::hal::GpuTexture>();
  if (texture == nullptr || texture->native_texture == nullptr || texture->width == 0 ||
      texture->height == 0) {
    return yacut::core::ErrorCode::invalid_argument;
  }
  if (texture->kind != yacut::hal::TextureKind::cpu_buffer ||
      (texture->format != yacut::hal::PixelFormat::bgra8 &&
       texture->format != yacut::hal::PixelFormat::rgba8)) {
    return yacut::core::ErrorCode::unsupported_format;
  }

  const std::size_t byte_size =
      static_cast<std::size_t>(texture->width) * static_cast<std::size_t>(texture->height) * 4U;
  const auto* src = static_cast<const std::uint8_t*>(texture->native_texture);

  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (stop_requested_) {
      return {};
    }
    pending_.pixels.resize(byte_size);
    std::memcpy(pending_.pixels.data(), src, byte_size);
    pending_.width = texture->width;
    pending_.height = texture->height;
    pending_.format = texture->format;
    pending_.pts_ns = token.timeline_ts.count();
    pending_.frame_index = frame_counter_.fetch_add(1, std::memory_order_relaxed) + 1U;
    pending_.valid = true;
  }
  queue_cv_.notify_one();
  return {};
}

void WebStreamVideoSurface::worker_loop() {
  PendingFrame local;
  std::vector<std::uint8_t> packet;

  while (true) {
    {
      std::unique_lock<std::mutex> lock(queue_mutex_);
      queue_cv_.wait(lock, [this] { return stop_requested_ || pending_.valid; });
      if (stop_requested_) {
        break;
      }
      local.pixels.swap(pending_.pixels);
      local.width = pending_.width;
      local.height = pending_.height;
      local.format = pending_.format;
      local.pts_ns = pending_.pts_ns;
      local.frame_index = pending_.frame_index;
      local.valid = true;
      pending_.valid = false;
    }

    yacut::hal::ImageInput img{};
    img.data = local.pixels.data();
    img.width = local.width;
    img.height = local.height;
    img.stride = local.width * 4U;
    img.format = local.format;

    yacut::hal::ImageEncodeOptions opts{};
    opts.format = yacut::hal::ImageEncodeFormat::jpeg;
    opts.jpeg_quality = jpeg_quality_;

    yacut::core::Expected<std::vector<std::uint8_t>> encoded =
        yacut::core::ErrorCode::not_ready;
    {
      std::lock_guard<std::mutex> enc_lock(encoder_mutex_);
      if (encoder_) {
        encoded = encoder_->encode_to_memory(img, opts);
      }
    }
    if (!encoded || encoded.value().empty()) {
      continue;
    }

    const std::vector<std::uint8_t>& jpeg = encoded.value();
    const std::uint8_t state_byte = state_provider_ ? state_provider_() : 0U;

    packet.resize(kYcfrHeaderSize + jpeg.size());
    packet[0] = 'Y';
    packet[1] = 'C';
    packet[2] = 'F';
    packet[3] = 'R';
    packet[4] = kCodecJpeg;
    packet[5] = state_byte;
    write_u16_le(packet.data() + 6, 0U);
    write_i64_le(packet.data() + 8, local.pts_ns);
    write_u32_le(packet.data() + 16, local.frame_index);
    write_u32_le(packet.data() + 20, local.width);
    write_u32_le(packet.data() + 24, local.height);
    std::memcpy(packet.data() + kYcfrHeaderSize, jpeg.data(), jpeg.size());

    {
      std::lock_guard<std::mutex> lock(last_packet_mutex_);
      last_packet_ = packet;
    }

    if (on_packet_) {
      on_packet_(packet.data(), packet.size());
    }
  }
}

}  // namespace yacut::preview_server
