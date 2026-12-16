// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/ops/ops.hpp"

#include <algorithm>
#include <utility>

#include "yacut/editor/clip_decode_session.hpp"
#include "yacut/editor/lottie_decoder.hpp"
#include "yacut/editor/svg_image_decoder.hpp"
#include "yacut/ffmpeg/soft_image_decoder.hpp"
#include "yacut/hal/video_decoder.hpp"

namespace yacut::editor {
namespace {

std::vector<std::unique_ptr<hal::IImageDecoder>> create_image_decoders(
    const core::BackendRegistry& backends) {
  std::vector<std::unique_ptr<hal::IImageDecoder>> decoders;
  for (const core::BackendInfo& info : backends.available(core::BackendKind::image_decoder)) {
    auto created = backends.create(core::BackendKind::image_decoder, info.name);
    if (created && created.value() != nullptr) {
      if (auto* raw = dynamic_cast<hal::IImageDecoder*>(created.value().get()); raw != nullptr) {
        created.value().release();
        decoders.emplace_back(raw);
      }
    }
  }
  // 内置跨平台 SVG / Lottie 矢量解码器（非对应扩展名/文件头微秒级短路，不影响位图解码路径）。
  decoders.push_back(std::make_unique<SvgImageDecoder>());
  decoders.push_back(std::make_unique<LottieImageDecoder>());
  decoders.push_back(std::make_unique<ffmpeg::FFmpegSoftImageDecoder>());
  return decoders;
}

}  // namespace

core::BufferTraits dynamic_packet_traits() {
  core::BufferTraits traits;
  traits.create = []() -> void* { return new DynamicDecodedPacket{}; };
  traits.destroy = [](void* ptr) { delete static_cast<DynamicDecodedPacket*>(ptr); };
  traits.reset = [](void* ptr) {
    auto* pkt = static_cast<DynamicDecodedPacket*>(ptr);
    pkt->raw_frame.reset();
    pkt->hdr_metadata.reset();
  };
  return traits;
}

core::BufferTraits cpu_texture_traits(std::uint32_t width, std::uint32_t height) {
  core::BufferTraits traits;
  traits.create = [width, height]() -> void* {
    auto* storage = new CpuTextureStorage{};
    storage->pixels.resize(static_cast<std::size_t>(width) * height * 4U, 0);
    storage->native_texture = storage->pixels.data();
    storage->width = width;
    storage->height = height;
    storage->format = hal::PixelFormat::bgra8;
    storage->kind = hal::TextureKind::cpu_buffer;
    storage->color = kWorkingColor;
    return hal::to_texture_payload(storage);
  };
  traits.destroy = [](void* ptr) { delete hal::texture_storage_cast<CpuTextureStorage>(ptr); };
  return traits;
}

std::optional<hal::PixelFormat> hal_pixel_format_from_layout(
    pipeline::PixelLayout layout) noexcept {
  switch (layout) {
    case pipeline::PixelLayout::nv12:
      return hal::PixelFormat::nv12;
    case pipeline::PixelLayout::p010:
      return hal::PixelFormat::p010;
    case pipeline::PixelLayout::yuv420p:
      return hal::PixelFormat::yuv420p;
    case pipeline::PixelLayout::yuv420p10le:
      return hal::PixelFormat::yuv420p10le;
    case pipeline::PixelLayout::yuv422p:
      return hal::PixelFormat::yuv422p;
    case pipeline::PixelLayout::yuv422p10le:
      return hal::PixelFormat::yuv422p10le;
    case pipeline::PixelLayout::yuv444p:
      return hal::PixelFormat::yuv444p;
    case pipeline::PixelLayout::yuv444p10le:
      return hal::PixelFormat::yuv444p10le;
    case pipeline::PixelLayout::yuva420p:
      return hal::PixelFormat::yuva420p;
    case pipeline::PixelLayout::yuva420p10le:
      return hal::PixelFormat::yuva420p10le;
    case pipeline::PixelLayout::yuva422p:
      return hal::PixelFormat::yuva422p;
    case pipeline::PixelLayout::yuva422p10le:
      return hal::PixelFormat::yuva422p10le;
    case pipeline::PixelLayout::yuva444p:
      return hal::PixelFormat::yuva444p;
    case pipeline::PixelLayout::yuva444p10le:
      return hal::PixelFormat::yuva444p10le;
    case pipeline::PixelLayout::bgra8:
      return hal::PixelFormat::bgra8;
    case pipeline::PixelLayout::rgba8:
      return hal::PixelFormat::rgba8;
  }
  return std::nullopt;
}

pipeline::PixelLayout pixel_layout_from_hal(hal::PixelFormat fmt) noexcept {
  switch (fmt) {
    case hal::PixelFormat::nv12:
      return pipeline::PixelLayout::nv12;
    case hal::PixelFormat::p010:
      return pipeline::PixelLayout::p010;
    case hal::PixelFormat::yuv420p:
      return pipeline::PixelLayout::yuv420p;
    case hal::PixelFormat::yuv420p10le:
      return pipeline::PixelLayout::yuv420p10le;
    case hal::PixelFormat::yuv422p:
      return pipeline::PixelLayout::yuv422p;
    case hal::PixelFormat::yuv422p10le:
      return pipeline::PixelLayout::yuv422p10le;
    case hal::PixelFormat::yuv444p:
      return pipeline::PixelLayout::yuv444p;
    case hal::PixelFormat::yuv444p10le:
      return pipeline::PixelLayout::yuv444p10le;
    case hal::PixelFormat::yuva420p:
      return pipeline::PixelLayout::yuva420p;
    case hal::PixelFormat::yuva420p10le:
      return pipeline::PixelLayout::yuva420p10le;
    case hal::PixelFormat::yuva422p:
      return pipeline::PixelLayout::yuva422p;
    case hal::PixelFormat::yuva422p10le:
      return pipeline::PixelLayout::yuva422p10le;
    case hal::PixelFormat::yuva444p:
      return pipeline::PixelLayout::yuva444p;
    case hal::PixelFormat::yuva444p10le:
      return pipeline::PixelLayout::yuva444p10le;
    case hal::PixelFormat::rgba8:
      return pipeline::PixelLayout::rgba8;
    case hal::PixelFormat::bgra8:
    default:
      return pipeline::PixelLayout::bgra8;
  }
}

std::array<float, 16> transform_matrix(const core::LayerTransform& transform) noexcept {
  return {static_cast<float>(transform.scale_x), 0.0F, 0.0F, 0.0F,
          0.0F, static_cast<float>(transform.scale_y), 0.0F, 0.0F,
          0.0F, 0.0F, 1.0F, 0.0F,
          static_cast<float>(transform.translate_x),
          static_cast<float>(transform.translate_y), 0.0F, 1.0F};
}

std::array<float, 16> fit_transform_matrix(const core::LayerTransform& transform,
                                           std::uint32_t src_width, std::uint32_t src_height,
                                           std::uint32_t canvas_width,
                                           std::uint32_t canvas_height) noexcept {
  if (src_width == 0 || src_height == 0 || canvas_width == 0 || canvas_height == 0 ||
      (src_width == canvas_width && src_height == canvas_height)) {
    return transform_matrix(transform);
  }
  const double sx = static_cast<double>(canvas_width) / static_cast<double>(src_width);
  const double sy = static_cast<double>(canvas_height) / static_cast<double>(src_height);
  const double fit = std::min(sx, sy);
  const double fit_x =
      (static_cast<double>(canvas_width) - static_cast<double>(src_width) * fit) * 0.5;
  const double fit_y =
      (static_cast<double>(canvas_height) - static_cast<double>(src_height) * fit) * 0.5;
  core::LayerTransform combined;
  combined.scale_x = fit * transform.scale_x;
  combined.scale_y = fit * transform.scale_y;
  combined.translate_x = fit_x * transform.scale_x + transform.translate_x;
  combined.translate_y = fit_y * transform.scale_y + transform.translate_y;
  return transform_matrix(combined);
}

OpContext::OpContext(EditorRuntime& rt, hal::IRenderer& rend,
                     const pipeline::ClipSessionManagerConfig& session_config)
    : runtime(rt),
      renderer(rend),
      packet_pool(dynamic_packet_traits(), 32),
      image_decoders(create_image_decoders(rt.backends)),
      probe_cache_(std::make_unique<SourceProbeCache>()) {
  session_manager_ = std::make_unique<pipeline::ClipSessionManager>(
      session_config,
      [this](core::ClipId clip_id, core::SourceId source_id)
          -> std::unique_ptr<pipeline::IClipDecodeSession> {
        const std::optional<std::string> path = source_path(source_id);
        if (!path.has_value()) {
          return nullptr;
        }
        const bool prefer_hw_zero_copy =
            (renderer.color_convert_renderer() != nullptr) &&
            renderer.context().supports_platform_buffer_import();
        return std::make_unique<RealClipDecodeSession>(
            *path, runtime.backends, clip_io_exec(clip_id), clip_decode_exec(clip_id),
            runtime.clock.fps_numerator(), prefer_hw_zero_copy, probe_cache_.get());
      });
}

OpContext::~OpContext() { shutdown(); }

core::SerialExecutor& OpContext::clip_decode_exec(core::ClipId clip_id) {
  std::lock_guard<std::mutex> lock(mutex);
  auto it = clip_decode_execs_.find(clip_id);
  if (it == clip_decode_execs_.end()) {
    it = clip_decode_execs_
             .emplace(clip_id, std::make_unique<core::SerialExecutor>(runtime.pool))
             .first;
  }
  return *it->second;
}

core::SerialExecutor& OpContext::clip_io_exec(core::ClipId clip_id) {
  std::lock_guard<std::mutex> lock(mutex);
  auto it = clip_io_execs_.find(clip_id);
  if (it == clip_io_execs_.end()) {
    it = clip_io_execs_.emplace(clip_id, std::make_unique<core::SerialExecutor>(runtime.pool)).first;
  }
  return *it->second;
}

core::Executor& OpContext::gpu_or_render_exec() noexcept {
  if (renderer.color_convert_renderer() != nullptr) {
    return renderer.context().executor();
  }
  return runtime.render;
}

core::FrameBufferPool& OpContext::cpu_bgra_pool(std::uint32_t width, std::uint32_t height) {
  const std::uint64_t key = (static_cast<std::uint64_t>(width) << 32U) | height;
  std::lock_guard<std::mutex> lock(mutex);
  auto it = cpu_pools_.find(key);
  if (it == cpu_pools_.end()) {
    it = cpu_pools_
             .emplace(key, std::make_unique<core::FrameBufferPool>(cpu_texture_traits(width, height),
                                                                  8))
             .first;
  }
  return *it->second;
}

hal::PixelFormat OpContext::working_format() const noexcept {
  if (renderer.color_convert_renderer() != nullptr && runtime.prefer_float16_working_space) {
    const hal::RendererCapabilities caps = renderer.compositor_renderer()->query_capabilities();
    for (const hal::PixelFormat fmt : caps.supported_output_formats) {
      if (fmt == hal::PixelFormat::rgba16f) {
        return hal::PixelFormat::rgba16f;
      }
    }
  }
  return hal::PixelFormat::bgra8;
}

hal::ColorInfo OpContext::working_color() const noexcept {
  if (working_format() == hal::PixelFormat::rgba16f) {
    hal::ColorInfo c = kWorkingColorLinearF16;
    c.primaries = runtime.working_primaries;
    return c;
  }
  return kWorkingColor;
}

hal::TextureDescriptor OpContext::output_descriptor(std::uint32_t width,
                                                    std::uint32_t height) noexcept {
  // 有 GPU 渲染器时图内恒定输出 native_texture（零常驻 staging 浪费），
  // 末端非直通 Surface / 软编 Exporter / Grabber 统一通过 IGpuContext::readback() 回读。
  const hal::TextureKind out_kind =
      (renderer.color_convert_renderer() != nullptr) ? hal::TextureKind::native_texture
                                                     : hal::TextureKind::cpu_buffer;
  return hal::TextureDescriptor{out_kind, working_format(), width, height};
}

std::optional<std::string> OpContext::source_path(core::SourceId source_id) {
  std::lock_guard<std::mutex> lock(mutex);
  const auto it = sources.find(source_id);
  if (it == sources.end()) {
    return std::nullopt;
  }
  return it->second.path;
}

std::optional<core::FrameRef> OpContext::find_cached_image(core::SourceId source_id) {
  std::lock_guard<std::mutex> lock(mutex);
  const auto it = image_cache_index_.find(source_id);
  if (it == image_cache_index_.end()) {
    return std::nullopt;
  }
  image_cache_lru_.splice(image_cache_lru_.begin(), image_cache_lru_, it->second);
  return it->second->frame;
}

void OpContext::put_cached_image(core::SourceId source_id, core::FrameRef frame,
                                 std::size_t approx_bytes) {
  std::vector<core::FrameRef> evicted;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (const auto it = image_cache_index_.find(source_id); it != image_cache_index_.end()) {
      image_cache_bytes_ -= it->second->approx_bytes;
      evicted.push_back(std::move(it->second->frame));
      it->second->frame = std::move(frame);
      it->second->approx_bytes = approx_bytes;
      image_cache_bytes_ += approx_bytes;
      image_cache_lru_.splice(image_cache_lru_.begin(), image_cache_lru_, it->second);
    } else {
      image_cache_lru_.push_front(ImageCacheEntry{source_id, std::move(frame), approx_bytes});
      image_cache_index_.emplace(source_id, image_cache_lru_.begin());
      image_cache_bytes_ += approx_bytes;
    }

    const std::size_t max_entries = std::max<std::size_t>(1U, image_cache_max_entries_);
    while (image_cache_lru_.size() > max_entries ||
           (image_cache_bytes_ > image_cache_max_bytes_ && image_cache_lru_.size() > 1U)) {
      ImageCacheEntry& tail = image_cache_lru_.back();
      image_cache_bytes_ -= tail.approx_bytes;
      evicted.push_back(std::move(tail.frame));
      image_cache_index_.erase(tail.source_id);
      image_cache_lru_.pop_back();
    }
  }
}

void OpContext::clear_image_cache() noexcept {
  std::vector<core::FrameRef> evicted;
  {
    std::lock_guard<std::mutex> lock(mutex);
    evicted.reserve(image_cache_lru_.size());
    for (auto& entry : image_cache_lru_) {
      evicted.push_back(std::move(entry.frame));
    }
    image_cache_index_.clear();
    image_cache_lru_.clear();
    image_cache_bytes_ = 0;
  }
}

void OpContext::set_image_cache_budget(std::size_t max_entries, std::size_t max_bytes) noexcept {
  std::vector<core::FrameRef> evicted;
  {
    std::lock_guard<std::mutex> lock(mutex);
    image_cache_max_entries_ = std::max<std::size_t>(1U, max_entries);
    image_cache_max_bytes_ = max_bytes;
    while (image_cache_lru_.size() > image_cache_max_entries_ ||
           (image_cache_bytes_ > image_cache_max_bytes_ && image_cache_lru_.size() > 1U)) {
      ImageCacheEntry& tail = image_cache_lru_.back();
      image_cache_bytes_ -= tail.approx_bytes;
      evicted.push_back(std::move(tail.frame));
      image_cache_index_.erase(tail.source_id);
      image_cache_lru_.pop_back();
    }
  }
}

std::size_t OpContext::image_cache_size() const noexcept {
  std::lock_guard<std::mutex> lock(mutex);
  return image_cache_lru_.size();
}

std::size_t OpContext::image_cache_bytes() const noexcept {
  std::lock_guard<std::mutex> lock(mutex);
  return image_cache_bytes_;
}

void OpContext::shutdown() noexcept {
  if (session_manager_ != nullptr) {
    session_manager_->clear_idle();
  }
  clear_image_cache();
  {
    std::lock_guard<std::mutex> lock(mutex);
    cpu_pools_.clear();
  }
  if (probe_cache_ != nullptr) {
    probe_cache_->clear();
  }
}

}  // namespace yacut::editor
