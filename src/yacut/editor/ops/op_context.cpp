// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/layer_geometry.hpp"
#include "yacut/editor/ops/ops.hpp"

#include <algorithm>
#include <array>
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
      if (dynamic_cast<hal::IImageDecoder*>(created.value().get()) != nullptr) {
        decoders.emplace_back(static_cast<hal::IImageDecoder*>(created.value().release()));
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
      glyph_bitmap_cache_(core::memory_profile() == core::MemoryProfile::desktop
                              ? (48ULL * 1024ULL * 1024ULL)
                              : (12ULL * 1024ULL * 1024ULL)),
      text_raster_cache_(core::memory_profile() == core::MemoryProfile::desktop
                             ? (96ULL * 1024ULL * 1024ULL)
                             : (24ULL * 1024ULL * 1024ULL)),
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

void OpContext::set_asset_idts(AssetIdtTable idts) {
  std::lock_guard<std::mutex> lock(mutex);
  asset_idts_ = std::move(idts);
  idt_lut_cache_.clear();
  failed_idt_luts_.clear();
}

std::shared_ptr<const core::BakedColorLut3D> OpContext::resolve_asset_idt_lut(
    core::AssetId asset_id, core::ColorPrimaries working_primaries) {
  if (asset_id == 0) {
    return nullptr;
  }
  const std::uint64_t cache_key =
      (static_cast<std::uint64_t>(asset_id) << 8U) | static_cast<std::uint64_t>(working_primaries);

  AssetIdtEntry entry;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (failed_idt_luts_.count(asset_id) > 0U) {
      return nullptr;
    }
    if (const auto hit = idt_lut_cache_.find(cache_key); hit != idt_lut_cache_.end()) {
      return hit->second;
    }
    const auto it = asset_idts_.find(asset_id);
    if (it == asset_idts_.end() || it->second.lut_path.empty()) {
      return nullptr;
    }
    entry = it->second;
  }

  auto loaded = core::load_cube_lut_file(entry.lut_path);
  if (!loaded || !loaded.value().valid()) {
    std::lock_guard<std::mutex> lock(mutex);
    failed_idt_luts_.insert(asset_id);
    return nullptr;
  }
  auto baked = std::make_shared<core::BakedColorLut3D>(
      core::bake_idt_cube_lut(loaded.value(), entry.output_transfer, entry.output_primaries,
                              working_primaries));
  {
    std::lock_guard<std::mutex> lock(mutex);
    const auto it = asset_idts_.find(asset_id);
    if (it != asset_idts_.end() && it->second.lut_path == entry.lut_path &&
        failed_idt_luts_.count(asset_id) == 0U) {
      idt_lut_cache_.insert_or_assign(cache_key, baked);
    }
  }
  return baked;
}

hal::ColorInfo OpContext::resolve_asset_source_color(
    core::AssetId asset_id, const hal::ColorInfo& decoded_color) const noexcept try {
  if (asset_id == 0) {
    return decoded_color;
  }
  std::lock_guard<std::mutex> lock(mutex);
  const auto it = asset_idts_.find(asset_id);
  if (it == asset_idts_.end()) {
    return decoded_color;
  }
  const std::optional<hal::ColorInfo>& color_override = it->second.color_override;
  if (!color_override.has_value()) {
    return decoded_color;
  }
  hal::ColorInfo out = decoded_color;
  const hal::ColorInfo& ov = *color_override;
  if (ov.primaries != hal::ColorPrimaries::unspecified) out.primaries = ov.primaries;
  if (ov.transfer != hal::TransferFunction::unspecified) out.transfer = ov.transfer;
  if (ov.matrix != hal::MatrixCoefficients::unspecified) out.matrix = ov.matrix;
  if (ov.range != hal::ColorRange::unspecified) out.range = ov.range;
  return out;
} catch (...) {
  return decoded_color;
}

std::shared_ptr<const core::BakedColorLut3D> OpContext::resolve_look_lut(
    core::AssetId lut_asset_id, core::LookLutSpace lut_space,
    core::ColorPrimaries working_primaries) {
  if (lut_asset_id == 0) {
    return nullptr;
  }
  const std::optional<std::string> path_opt = asset_path(lut_asset_id);
  if (!path_opt.has_value() || path_opt->empty()) {
    return nullptr;
  }
  const std::string& lut_path = *path_opt;
  const std::string cache_key =
      lut_path + "|" + std::to_string(static_cast<unsigned>(lut_space)) + "|" +
      std::to_string(static_cast<unsigned>(working_primaries));
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (failed_look_lut_paths_.count(lut_path) > 0U) {
      return nullptr;
    }
    if (const auto hit = look_lut_cache_.find(cache_key); hit != look_lut_cache_.end()) {
      return hit->second;
    }
  }

  auto loaded = core::load_cube_lut_file(lut_path);
  if (!loaded || !loaded.value().valid()) {
    std::lock_guard<std::mutex> lock(mutex);
    failed_look_lut_paths_.insert(lut_path);
    return nullptr;
  }
  auto baked = std::make_shared<core::BakedColorLut3D>(
      core::bake_look_cube_lut(loaded.value(), lut_space, working_primaries));
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (look_lut_cache_.size() >= 32U) {
      look_lut_cache_.clear();
    }
    look_lut_cache_.insert_or_assign(cache_key, baked);
  }
  return baked;
}

std::optional<core::FrameRef> OpContext::find_cached_image(core::AssetId asset_id) {
  std::lock_guard<std::mutex> lock(mutex);
  core::FrameRef* hit = image_cache_.find(asset_id);
  return hit != nullptr ? std::optional<core::FrameRef>(*hit) : std::nullopt;
}

void OpContext::put_cached_image(core::AssetId asset_id, core::FrameRef frame,
                                 std::size_t approx_bytes) {
  std::vector<core::FrameRef> evicted;
  {
    std::lock_guard<std::mutex> lock(mutex);
    image_cache_.put(asset_id, std::move(frame), approx_bytes, evicted);
  }
}

void OpContext::clear_image_cache() noexcept try {
  std::vector<core::FrameRef> evicted;
  {
    std::lock_guard<std::mutex> lock(mutex);
    image_cache_.clear(evicted);
  }
} catch (...) {
  return;
}

void OpContext::set_image_cache_budget(std::size_t max_entries, std::size_t max_bytes) noexcept try {
  std::vector<core::FrameRef> evicted;
  {
    std::lock_guard<std::mutex> lock(mutex);
    image_cache_.set_budget(max_entries, max_bytes, evicted);
  }
} catch (...) {
  return;
}

std::size_t OpContext::image_cache_size() const noexcept try {
  std::lock_guard<std::mutex> lock(mutex);
  return image_cache_.size();
} catch (...) {
  return 0;
}

std::size_t OpContext::image_cache_bytes() const noexcept try {
  std::lock_guard<std::mutex> lock(mutex);
  return image_cache_.bytes();
} catch (...) {
  return 0;
}

text::FontRegistrySnapshot OpContext::font_snapshot() const {
  if (const auto tsnap = runtime.text_snapshot.acquire(); tsnap && tsnap->fonts.valid()) {
    return tsnap->fonts;
  }
  return runtime.font_registry ? runtime.font_registry->clone_snapshot()
                               : text::FontRegistrySnapshot{};
}

void OpContext::set_text_content_rect(core::ClipId clip_id, const core::LayerCrop& content_rect) {
  std::lock_guard<std::mutex> lock(mutex);
  text_content_rects_.insert_or_assign(clip_id, content_rect);
}

std::optional<core::LayerCrop> OpContext::find_text_content_rect(core::ClipId clip_id) const {
  std::lock_guard<std::mutex> lock(mutex);
  const auto it = text_content_rects_.find(clip_id);
  return it != text_content_rects_.end() ? std::optional<core::LayerCrop>(it->second)
                                         : std::nullopt;
}

void OpContext::clear_text_content_rect(core::ClipId clip_id) {
  std::lock_guard<std::mutex> lock(mutex);
  text_content_rects_.erase(clip_id);
}

void OpContext::set_clip_tex_scale_factor(core::ClipId clip_id, double factor) {
  std::lock_guard<std::mutex> lock(mutex);
  if (!std::isfinite(factor) || factor <= 1e-6 || std::abs(factor - 1.0) <= 1e-6) {
    clip_tex_scale_factors_.erase(clip_id);
  } else {
    clip_tex_scale_factors_.insert_or_assign(clip_id, factor);
  }
}

double OpContext::find_clip_tex_scale_factor(core::ClipId clip_id) const noexcept try {
  std::lock_guard<std::mutex> lock(mutex);
  const auto it = clip_tex_scale_factors_.find(clip_id);
  return it != clip_tex_scale_factors_.end() ? it->second : 1.0;
} catch (...) {
  return 1.0;
}

std::optional<core::FrameRef> OpContext::find_cached_vector_texture(const std::string& key) {
  std::lock_guard<std::mutex> lock(mutex);
  core::FrameRef* hit = vector_texture_cache_.find(key);
  return hit != nullptr ? std::optional<core::FrameRef>(*hit) : std::nullopt;
}

void OpContext::put_cached_vector_texture(std::string key, core::FrameRef frame,
                                          std::size_t approx_bytes) {
  std::vector<core::FrameRef> evicted;
  {
    std::lock_guard<std::mutex> lock(mutex);
    vector_texture_cache_.put(std::move(key), std::move(frame), approx_bytes, evicted);
  }
}

void OpContext::clear_vector_texture_cache() noexcept try {
  std::vector<core::FrameRef> evicted;
  {
    std::lock_guard<std::mutex> lock(mutex);
    vector_texture_cache_.clear(evicted);
  }
} catch (...) {
  return;
}

std::size_t OpContext::vector_texture_cache_size() const noexcept try {
  std::lock_guard<std::mutex> lock(mutex);
  return vector_texture_cache_.size();
} catch (...) {
  return 0;
}

void OpContext::sync_evaluator_fonts() {
  auto* lua_eval = dynamic_cast<effect::LuaEffectParamEvaluator*>(effect_evaluator.get());
  if (lua_eval == nullptr) {
    return;
  }
  const auto tsnap = runtime.text_snapshot.acquire();
  const std::uint64_t gen = tsnap ? tsnap->generation : 0U;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (synced_initial_fonts_ && gen == synced_font_generation_) {
      return;
    }
    synced_font_generation_ = gen;
    synced_initial_fonts_ = true;
  }
  text::FontRegistrySnapshot fonts = font_snapshot();
  if (fonts.valid()) {
    lua_eval->set_font_snapshot(std::move(fonts));
  }
}

core::FrameRef OpContext::make_transparent_fallback_frame() {
  if (renderer.custom_shader_renderer() != nullptr) {
    if (auto builtin = effect_gpu_cache_.get_builtin_texture(hal::BuiltinTextureKind::transparent);
        builtin && builtin.value().valid()) {
      return std::move(builtin.value());
    }
  }
  core::FrameBufferPool& pool = cpu_bgra_pool(1U, 1U);
  core::BufferHandle handle = pool.acquire();
  if (auto* storage = hal::texture_storage_cast<CpuTextureStorage>(handle.data())) {
    std::fill(storage->pixels.begin(), storage->pixels.end(), std::uint8_t{0});
  }
  return core::FrameRef(std::move(handle));
}

void OpContext::shutdown() noexcept try {
  if (session_manager_ != nullptr) {
    session_manager_->clear_idle();
  }
  effect_gpu_cache_.clear();
  clear_image_cache();
  clear_vector_texture_cache();
  text_layout_cache_.clear();
  glyph_bitmap_cache_.clear();
  text_raster_cache_.clear();
  {
    std::lock_guard<std::mutex> lock(mutex);
    cpu_pools_.clear();
    look_lut_cache_.clear();
    failed_look_lut_paths_.clear();
    text_content_rects_.clear();
    clip_tex_scale_factors_.clear();
  }
  if (probe_cache_ != nullptr) {
    probe_cache_->clear();
  }
} catch (...) {
  return;
}

}  // namespace yacut::editor
