// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "yacut/hal/image_encoder.hpp"
#include "yacut/hal/surface.hpp"

namespace yacut::preview_server {

// VideoSurface for WebSocket streaming:
// - attach_renderer() returns false so YACut performs GPU offscreen render + readback to cpu_buffer.
// - present() copies the BGRA/RGBA frame into a drop-oldest single-slot queue so slow clients
//   never stall playback.
// - A background worker encodes frames to JPEG via hal::IImageEncoder, prepends the 28-byte
//   little-endian "YCFR" header, caches the latest packet, and invokes `on_packet`.
class WebStreamVideoSurface final : public yacut::hal::VideoSurface {
 public:
  using PacketCallback = std::function<void(const std::uint8_t* data, std::size_t size)>;
  using StateProvider = std::function<std::uint8_t()>;

  WebStreamVideoSurface(std::unique_ptr<yacut::hal::IImageEncoder> encoder, int jpeg_quality,
                        PacketCallback on_packet, StateProvider state_provider);
  ~WebStreamVideoSurface() override;

  WebStreamVideoSurface(const WebStreamVideoSurface&) = delete;
  WebStreamVideoSurface& operator=(const WebStreamVideoSurface&) = delete;

  void set_viewport_size(std::uint32_t width, std::uint32_t height) noexcept;
  void set_encoder(std::unique_ptr<yacut::hal::IImageEncoder> encoder);
  void stop();

  // Returns a copy of the most recently encoded YCFR packet (empty if none yet).
  std::vector<std::uint8_t> last_packet() const;
  void clear_last_packet();

  // hal::VideoSurface overrides
  yacut::hal::SurfaceInfo info() const override;
  bool attach_renderer(std::shared_ptr<yacut::hal::IRenderer> renderer) override {
    (void)renderer;
    return false;
  }
  yacut::core::Status present(const yacut::core::VideoToken& token,
                              const yacut::core::FrameRef& frame) override;

 private:
  struct PendingFrame {
    std::vector<std::uint8_t> pixels;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    yacut::hal::PixelFormat format = yacut::hal::PixelFormat::bgra8;
    std::int64_t pts_ns = 0;
    std::uint32_t frame_index = 0;
    bool valid = false;
  };

  void worker_loop();

  int jpeg_quality_ = 80;
  PacketCallback on_packet_;
  StateProvider state_provider_;

  std::atomic<std::uint32_t> viewport_width_{1280};
  std::atomic<std::uint32_t> viewport_height_{720};
  std::atomic<std::uint32_t> frame_counter_{0};

  mutable std::mutex encoder_mutex_;
  std::unique_ptr<yacut::hal::IImageEncoder> encoder_;

  std::mutex queue_mutex_;
  std::condition_variable queue_cv_;
  PendingFrame pending_;
  bool stop_requested_ = false;
  std::thread worker_;

  mutable std::mutex last_packet_mutex_;
  std::vector<std::uint8_t> last_packet_;
};

}  // namespace yacut::preview_server
