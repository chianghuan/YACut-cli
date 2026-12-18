// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/layer_geometry.hpp"
#include "yacut/editor/ops/ops.hpp"

#include <algorithm>
#include <utility>

#include "yacut/editor/clip_decode_session.hpp"
#include "yacut/effect/lua_effect_evaluator.hpp"
#include "yacut/ffmpeg/soft_image_decoder.hpp"
#include "yacut/hal/video_decoder.hpp"
#include "yacut/pipeline/lottie_decoder.hpp"
#include "yacut/pipeline/svg_image_decoder.hpp"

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
  decoders.push_back(std::make_unique<pipeline::SvgImageDecoder>());
  decoders.push_back(std::make_unique<pipeline::LottieImageDecoder>());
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

std::array<float, 16> transform_matrix(const core::LayerTransform& transform) noexcept {
  return core::transform_matrix(transform);
}

std::array<float, 16> fit_transform_matrix(const core::LayerTransform& transform,
                                           std::uint32_t src_width, std::uint32_t src_height,
                                           std::uint32_t canvas_width,
                                           std::uint32_t canvas_height) noexcept {
  return core::fit_transform_matrix(transform, src_width, src_height, canvas_width, canvas_height);
}

std::chrono::nanoseconds nominal_frame_step(const core::RationalFps& fps) noexcept {
  const std::int64_t num = static_cast<std::int64_t>(std::max<std::uint32_t>(fps.num, 1U));
  const std::int64_t den = static_cast<std::int64_t>(std::max<std::uint32_t>(fps.den, 1U));
  return std::chrono::nanoseconds(std::max<std::int64_t>(1, (1'000'000'000LL * den) / num));
}

std::chrono::nanoseconds wrap_euclidean_ns(std::chrono::nanoseconds ts,
                                           std::chrono::nanoseconds period) noexcept {
  const std::int64_t dur = period.count();
  if (dur <= 0) {
    return std::chrono::nanoseconds::zero();
  }
  std::int64_t rem = ts.count() % dur;
  if (rem < 0) {
    rem += dur;
  }
  return std::chrono::nanoseconds{rem};
}

std::chrono::nanoseconds normalize_overflow_source_ts(
    std::chrono::nanoseconds source_ts, core::EdgeOverflowPolicy policy,
    std::chrono::nanoseconds media_dur, const core::RationalFps& fps) noexcept {
  if (policy == core::EdgeOverflowPolicy::transparent) {
    return source_ts;
  }
  if (policy == core::EdgeOverflowPolicy::freeze_edge) {
    if (source_ts < std::chrono::nanoseconds::zero()) {
      return std::chrono::nanoseconds::zero();
    }
    if (media_dur > std::chrono::nanoseconds::zero() && source_ts >= media_dur) {
      const std::chrono::nanoseconds frame_step = nominal_frame_step(fps);
      return (media_dur > frame_step) ? (media_dur - frame_step)
                                      : std::chrono::nanoseconds::zero();
    }
    return source_ts;
  }
  if (policy == core::EdgeOverflowPolicy::loop) {
    if (media_dur > std::chrono::nanoseconds::zero()) {
      return wrap_euclidean_ns(source_ts, media_dur);
    }
    return std::max(std::chrono::nanoseconds::zero(), source_ts);
  }
  return source_ts;
}

OpContext::OpContext(EditorRuntime& rt, hal::IRenderer& rend,
                     const pipeline::ClipSessionManagerConfig& session_config)
    : runtime(rt),
      renderer(rend),
      packet_pool(dynamic_packet_traits(), 32),
      image_decoders(create_image_decoders(rt.backends)),
      effect_packages(rt.effect_packages ? rt.effect_packages
                                         : std::make_shared<effect::EffectPackageRegistry>()),
      effect_evaluator(std::make_shared<effect::LuaEffectParamEvaluator>()),
      effect_gpu_cache_(renderer, image_decoders),
      probe_cache_(std::make_unique<SourceProbeCache>()) {
  session_manager_ = std::make_unique<pipeline::ClipSessionManager>(
      session_config,
      [this](core::ClipId clip_id, core::AssetId asset_id)
          -> std::unique_ptr<pipeline::IClipDecodeSession> {
        const std::optional<std::string> path = asset_path(asset_id);
        if (!path.has_value()) {
          return nullptr;
        }
        const bool prefer_hw_zero_copy =
            (renderer.color_convert_renderer() != nullptr) &&
            renderer.context().supports_platform_buffer_import();
        return std::make_unique<RealClipDecodeSession>(
            *path, runtime.backends, clip_io_exec(clip_id), clip_decode_exec(clip_id),
            runtime.fps.num, prefer_hw_zero_copy, probe_cache_.get());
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

std::optional<std::string> OpContext::asset_path(core::AssetId asset_id) {
  std::lock_guard<std::mutex> lock(mutex);
  const auto it = assets.find(asset_id);
  if (it == assets.end()) {
    return std::nullopt;
  }
  return it->second.path;
}

void OpContext::bind_effect_package(core::AssetId asset_id, std::string package_ref,
                                    bool is_logical_id) {
  std::lock_guard<std::mutex> lock(mutex);
  failed_effect_packages_.erase(asset_id);
  effect_package_bindings_.insert_or_assign(
      asset_id, EffectPackageAssetBinding{std::move(package_ref), is_logical_id});
}

void OpContext::set_effect_package_bindings(EffectPackageBindingTable bindings) {
  std::lock_guard<std::mutex> lock(mutex);
  failed_effect_packages_.clear();
  effect_package_bindings_ = std::move(bindings);
}

void OpContext::unbind_effect_package(core::AssetId asset_id) {
  std::lock_guard<std::mutex> lock(mutex);
  failed_effect_packages_.erase(asset_id);
  effect_package_bindings_.erase(asset_id);
}

void OpContext::clear_effect_package_bindings() {
  std::lock_guard<std::mutex> lock(mutex);
  failed_effect_packages_.clear();
  effect_package_bindings_.clear();
}

std::shared_ptr<const effect::EffectPackage> OpContext::resolve_effect_package(
    core::AssetId asset_id) {
  if (asset_id == 0 || effect_packages == nullptr) {
    return nullptr;
  }
  std::optional<EffectPackageAssetBinding> binding;
  std::optional<std::string> fallback_path;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (failed_effect_packages_.count(asset_id) > 0U) {
      return nullptr;
    }
    if (const auto it = effect_package_bindings_.find(asset_id);
        it != effect_package_bindings_.end()) {
      binding = it->second;
    } else if (const auto asset_it = assets.find(asset_id); asset_it != assets.end()) {
      fallback_path = asset_it->second.path;
    }
  }

  if (binding.has_value()) {
    if (binding->ref.empty()) {
      return nullptr;
    }
    if (binding->is_logical_id) {
      // 逻辑 ID 支持运行期动态热注册/注销，不写入 failed_effect_packages_。
      return effect_packages->find_by_id(binding->ref);
    }
    if (auto by_id = effect_packages->find_by_id(binding->ref)) {
      return by_id;
    }
    auto loaded = effect_packages->load_from_path(binding->ref);
    if (loaded) {
      return std::move(loaded.value());
    }
    std::lock_guard<std::mutex> lock(mutex);
    failed_effect_packages_.insert(asset_id);
    return nullptr;
  }

  if (fallback_path.has_value() && !fallback_path->empty()) {
    if (auto by_id = effect_packages->find_by_id(*fallback_path)) {
      return by_id;
    }
    auto loaded = effect_packages->load_from_path(*fallback_path);
    if (loaded) {
      return std::move(loaded.value());
    }
    std::lock_guard<std::mutex> lock(mutex);
    failed_effect_packages_.insert(asset_id);
  }
  return nullptr;
}

std::optional<core::FrameRef> OpContext::find_cached_image(core::AssetId asset_id) {
  std::lock_guard<std::mutex> lock(mutex);
  const auto it = image_cache_index_.find(asset_id);
  if (it == image_cache_index_.end()) {
    return std::nullopt;
  }
  image_cache_lru_.splice(image_cache_lru_.begin(), image_cache_lru_, it->second);
  return it->second->frame;
}

void OpContext::put_cached_image(core::AssetId asset_id, core::FrameRef frame,
                                 std::size_t approx_bytes) {
  std::vector<core::FrameRef> evicted;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (const auto it = image_cache_index_.find(asset_id); it != image_cache_index_.end()) {
      image_cache_bytes_ -= it->second->approx_bytes;
      evicted.push_back(std::move(it->second->frame));
      it->second->frame = std::move(frame);
      it->second->approx_bytes = approx_bytes;
      image_cache_bytes_ += approx_bytes;
      image_cache_lru_.splice(image_cache_lru_.begin(), image_cache_lru_, it->second);
    } else {
      image_cache_lru_.push_front(ImageCacheEntry{asset_id, std::move(frame), approx_bytes});
      image_cache_index_.emplace(asset_id, image_cache_lru_.begin());
      image_cache_bytes_ += approx_bytes;
    }

    const std::size_t max_entries = std::max<std::size_t>(1U, image_cache_max_entries_);
    while (image_cache_lru_.size() > max_entries ||
           (image_cache_bytes_ > image_cache_max_bytes_ && image_cache_lru_.size() > 1U)) {
      ImageCacheEntry& tail = image_cache_lru_.back();
      image_cache_bytes_ -= tail.approx_bytes;
      evicted.push_back(std::move(tail.frame));
      image_cache_index_.erase(tail.asset_id);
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
      image_cache_index_.erase(tail.asset_id);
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
  effect_gpu_cache_.clear();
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
