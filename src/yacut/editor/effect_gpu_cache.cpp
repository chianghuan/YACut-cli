// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/effect_gpu_cache.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <optional>
#include <system_error>
#include <utility>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace yacut::editor {
namespace {

constexpr std::uint32_t kMaxEffectAssetTextureDimension = 4096U;

std::size_t hash_combine(std::size_t seed, std::size_t value) noexcept {
  seed ^= value + 0x9e3779b97f4a7c15ULL + (seed << 6U) + (seed >> 2U);
  return seed;
}

std::string sanitize_extension(std::string_view rel_path) {
  const std::size_t slash = rel_path.find_last_of("/\\");
  const std::string_view filename =
      (slash == std::string_view::npos) ? rel_path : rel_path.substr(slash + 1U);
  const std::size_t dot = filename.find_last_of('.');
  if (dot == std::string_view::npos || dot + 1U >= filename.size()) {
    return ".img";
  }
  const std::string_view raw_ext = filename.substr(dot + 1U);
  if (raw_ext.empty() || raw_ext.size() > 8U) {
    return ".img";
  }
  std::string ext;
  ext.reserve(raw_ext.size() + 1U);
  ext.push_back('.');
  for (const char ch : raw_ext) {
    const auto uch = static_cast<unsigned char>(ch);
    if (!std::isalnum(uch)) {
      return ".img";
    }
    ext.push_back(static_cast<char>(std::tolower(uch)));
  }
  return ext;
}

class ScopedTempAssetFile {
 public:
  ScopedTempAssetFile() = default;
  ~ScopedTempAssetFile() { cleanup(); }

  ScopedTempAssetFile(const ScopedTempAssetFile&) = delete;
  ScopedTempAssetFile& operator=(const ScopedTempAssetFile&) = delete;

  bool write(std::span<const std::byte> bytes, std::string_view rel_path) {
    cleanup();
    std::error_code ec;
    const std::filesystem::path temp_dir = std::filesystem::temp_directory_path(ec);
    if (ec || temp_dir.empty()) {
      return false;
    }

    static std::atomic<std::uint64_t> counter{0U};
    const std::uint64_t seq = counter.fetch_add(1U, std::memory_order_relaxed);
    const auto ticks = static_cast<std::uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const std::string filename = "yacut_yafx_asset_" + std::to_string(ticks) + "_" +
                                 std::to_string(seq) + sanitize_extension(rel_path);
    path_ = temp_dir / filename;

    std::ofstream out(path_, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
      path_.clear();
      return false;
    }
    if (!bytes.empty()) {
      out.write(reinterpret_cast<const char*>(bytes.data()),
                static_cast<std::streamsize>(bytes.size()));
    }
    out.flush();
    if (!out.good()) {
      out.close();
      cleanup();
      return false;
    }
    return true;
  }

  std::string path_string() const { return path_.string(); }

 private:
  void cleanup() noexcept {
    if (!path_.empty()) {
      std::error_code ec;
      std::filesystem::remove(path_, ec);
      path_.clear();
    }
  }

  std::filesystem::path path_;
};

core::Expected<std::vector<std::uint8_t>> decoded_image_to_tight_rgba8(
    const hal::DecodedImage& decoded) {
  if (!decoded.frame.valid() || decoded.width == 0U || decoded.height == 0U ||
      decoded.frame.payload() == nullptr) {
    return core::ErrorCode::decode_failed;
  }
  if (decoded.format != hal::PixelFormat::bgra8 && decoded.format != hal::PixelFormat::rgba8) {
    return core::ErrorCode::unsupported_format;
  }

  const std::uint64_t pixel_count =
      static_cast<std::uint64_t>(decoded.width) * static_cast<std::uint64_t>(decoded.height);
  if (pixel_count == 0U || pixel_count > (std::numeric_limits<std::size_t>::max() / 4U)) {
    return core::ErrorCode::decode_failed;
  }
  const std::size_t row_bytes = static_cast<std::size_t>(decoded.width) * 4U;
  const std::size_t src_stride =
      (decoded.stride == 0U) ? row_bytes : static_cast<std::size_t>(decoded.stride);
  if (src_stride < row_bytes) {
    return core::ErrorCode::decode_failed;
  }
  const std::size_t required_src_bytes =
      (decoded.height > 1U ? static_cast<std::size_t>(decoded.height - 1U) * src_stride : 0U) +
      row_bytes;
  if (decoded.frame.size() > 0U && decoded.frame.size() < required_src_bytes) {
    return core::ErrorCode::decode_failed;
  }

  std::vector<std::uint8_t> rgba8(static_cast<std::size_t>(pixel_count) * 4U);
  const auto* src = static_cast<const std::uint8_t*>(decoded.frame.payload());
  const bool swap_rb = (decoded.format == hal::PixelFormat::bgra8);

  for (std::uint32_t y = 0; y < decoded.height; ++y) {
    const std::uint8_t* src_row = src + static_cast<std::size_t>(y) * src_stride;
    std::uint8_t* dst_row = rgba8.data() + static_cast<std::size_t>(y) * row_bytes;
    if (!swap_rb) {
      std::memcpy(dst_row, src_row, row_bytes);
    } else {
      for (std::uint32_t x = 0; x < decoded.width; ++x) {
        dst_row[x * 4U + 0U] = src_row[x * 4U + 2U];
        dst_row[x * 4U + 1U] = src_row[x * 4U + 1U];
        dst_row[x * 4U + 2U] = src_row[x * 4U + 0U];
        dst_row[x * 4U + 3U] = src_row[x * 4U + 3U];
      }
    }
  }
  return rgba8;
}

struct EffectGpuCacheRegistry {
  std::mutex mutex;
  std::vector<EffectGpuCache*> instances;
};

EffectGpuCacheRegistry& effect_gpu_cache_registry() noexcept {
  static EffectGpuCacheRegistry registry;
  return registry;
}

}  // namespace

std::size_t EffectGpuCache::AssetTextureKeyHash::operator()(
    const AssetTextureKey& k) const noexcept {
  std::size_t h = std::hash<std::string>{}(k.package_sha256);
  h = hash_combine(h, std::hash<std::string>{}(k.asset_rel_path));
  h = hash_combine(h, static_cast<std::size_t>(k.color_mode));
  h = hash_combine(h, static_cast<std::size_t>(k.working_transfer));
  return h;
}

// NOLINTNEXTLINE(bugprone-exception-escape) — MSVC std::unordered_map default ctor is not noexcept
EffectGpuCache::EffectGpuCache(
    hal::IRenderer& renderer,
    const std::vector<std::unique_ptr<hal::IImageDecoder>>& image_decoders) noexcept
    : renderer_(renderer), image_decoders_(image_decoders) {
  try {
    auto& reg = effect_gpu_cache_registry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    reg.instances.push_back(this);
  } catch (...) {
    return;
  }
}

EffectGpuCache::~EffectGpuCache() {
  {
    auto& reg = effect_gpu_cache_registry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    auto& vec = reg.instances;
    vec.erase(std::remove(vec.begin(), vec.end(), this), vec.end());
  }
  clear();
}

core::Expected<hal::ShaderProgramHandle> EffectGpuCache::get_or_load_program(
    const effect::EffectPackage& pkg, std::string_view shader_name,
    hal::PixelFormat output_format) {
  hal::ICustomShaderRenderer* custom = renderer_.custom_shader_renderer();
  if (custom == nullptr) {
    return core::ErrorCode::unsupported_format;
  }

  const effect::ShaderArtifact* artifact = nullptr;
  if (shader_name.empty()) {
    artifact = &pkg.entry_shader;
  } else {
    const auto it = pkg.shaders.find(std::string(shader_name));
    if (it == pkg.shaders.end()) {
      return core::ErrorCode::invalid_argument;
    }
    artifact = &it->second;
  }

  std::string cache_key;
  cache_key.reserve(pkg.sha256.size() + 1U + shader_name.size());
  cache_key.append(pkg.sha256);
  cache_key.push_back(':');
  cache_key.append(shader_name);

  const hal::ProgramCacheKey key{cache_key, output_format};

  std::lock_guard<std::mutex> lock(mutex_);
  if (const auto hit = program_cache_.find(key);
      hit != program_cache_.end() && hit->second != hal::kInvalidShaderProgram) {
    return hit->second;
  }

  hal::ShaderProgramDesc desc;
  desc.cache_key = cache_key;
  desc.vulkan_spv = artifact->vulkan_spv;
#if defined(__APPLE__)
#if defined(TARGET_OS_SIMULATOR) && TARGET_OS_SIMULATOR
  // iOS Simulator 不可加载真机 .metallib，留空回退 metal_msl + MTLBinaryArchive 缓存。
#elif defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE
  desc.metal_lib = artifact->metal_ios_lib;
#else
  desc.metal_lib = artifact->metal_macos_lib;
#endif
#endif
  desc.metal_msl = artifact->metal_msl;
  desc.entry_point = artifact->entry_point.empty() ? std::string_view("frag_main")
                                                   : std::string_view(artifact->entry_point);
  const effect::UniformBufferLayout& ubo = pkg.manifest.shader_uniform_buffer(shader_name);
  const auto& tex_slots = pkg.manifest.shader_textures(shader_name);
  desc.ubo_binding = ubo.binding;
  desc.ubo_size_bytes = ubo.size_bytes;
  desc.texture_bindings.reserve(tex_slots.size());
  for (const effect::EffectTextureSlot& slot : tex_slots) {
    desc.texture_bindings.push_back(slot.binding);
  }
  std::sort(desc.texture_bindings.begin(), desc.texture_bindings.end());
  desc.texture_bindings.erase(std::unique(desc.texture_bindings.begin(), desc.texture_bindings.end()),
                              desc.texture_bindings.end());
  desc.output_format = output_format;

  auto loaded = custom->load_program(desc);
  if (!loaded) {
    return loaded.error();
  }
  if (loaded.value() == hal::kInvalidShaderProgram) {
    return core::ErrorCode::render_failed;
  }
  program_cache_.emplace(key, loaded.value());
  return loaded.value();
}

core::Expected<core::FrameRef> EffectGpuCache::get_or_load_asset_texture(
    const effect::EffectPackage& pkg, std::string_view asset_rel_path,
    effect::TextureColorMode color_mode, const hal::ColorInfo& working_color) {
  hal::ICustomShaderRenderer* custom = renderer_.custom_shader_renderer();
  if (custom == nullptr) {
    return core::ErrorCode::unsupported_format;
  }
  if (asset_rel_path.empty()) {
    return core::ErrorCode::invalid_argument;
  }

  // data 模式纹理不依赖工作空间传递函数，归一化为固定 transfer 避免切换工作空间时重复上传。
  const hal::TransferFunction key_transfer =
      (color_mode == effect::TextureColorMode::data) ? hal::TransferFunction::linear
                                                     : working_color.transfer;
  const AssetTextureKey key{pkg.sha256, std::string(asset_rel_path), color_mode, key_transfer};

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (core::FrameRef* hit = texture_cache_.find(key); hit != nullptr) {
      return *hit;
    }
  }

  const auto asset_it = pkg.assets.find(key.asset_rel_path);
  if (asset_it == pkg.assets.end() || asset_it->second.empty()) {
    return core::ErrorCode::invalid_argument;
  }

  ScopedTempAssetFile temp_file;
  if (!temp_file.write(asset_it->second, asset_rel_path)) {
    return core::ErrorCode::decode_failed;
  }

  hal::ImageDecodeOptions opts;
  opts.max_width = kMaxEffectAssetTextureDimension;
  opts.max_height = kMaxEffectAssetTextureDimension;

  std::optional<hal::DecodedImage> decoded;
  const std::string temp_path = temp_file.path_string();
  for (const auto& dec : image_decoders_) {
    if (!dec) {
      continue;
    }
    auto res = dec->decode_file(temp_path, opts);
    if (res && res.value().frame.valid() && res.value().width > 0U && res.value().height > 0U) {
      decoded = std::move(res.value());
      break;
    }
  }
  if (!decoded.has_value()) {
    return core::ErrorCode::decode_failed;
  }

  auto rgba8 = decoded_image_to_tight_rgba8(*decoded);
  if (!rgba8) {
    return rgba8.error();
  }

  const std::size_t approx_bytes = rgba8.value().size();
  std::vector<core::FrameRef> evicted;
  core::FrameRef result;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (core::FrameRef* hit = texture_cache_.find(key); hit != nullptr) {
      return *hit;
    }

    hal::StaticTextureDesc tex_desc;
    tex_desc.rgba8_pixels = rgba8.value();
    tex_desc.width = decoded->width;
    tex_desc.height = decoded->height;
    tex_desc.color_mode = (color_mode == effect::TextureColorMode::working_color)
                              ? hal::StaticTextureColorMode::working_color
                              : hal::StaticTextureColorMode::data;
    tex_desc.target_working_color = working_color;

    auto uploaded = custom->upload_static_texture(tex_desc);
    if (!uploaded) {
      return uploaded.error();
    }
    if (!uploaded.value().valid()) {
      return core::ErrorCode::render_failed;
    }

    result = uploaded.value();
    texture_cache_.put(key, std::move(uploaded.value()), approx_bytes, evicted);
  }

  return result;
}

core::Expected<core::FrameRef> EffectGpuCache::get_builtin_texture(hal::BuiltinTextureKind kind) {
  hal::ICustomShaderRenderer* custom = renderer_.custom_shader_renderer();
  if (custom == nullptr) {
    return core::ErrorCode::unsupported_format;
  }
  return custom->builtin_texture(kind);
}

void EffectGpuCache::set_texture_cache_budget(std::size_t max_entries,
                                              std::size_t max_bytes) noexcept try {
  std::vector<core::FrameRef> evicted;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    texture_cache_.set_budget(max_entries, max_bytes, evicted);
  }
} catch (...) {
  return;
}

std::size_t EffectGpuCache::program_cache_size() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return program_cache_.size();
}

std::size_t EffectGpuCache::texture_cache_size() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return texture_cache_.size();
}

std::size_t EffectGpuCache::texture_cache_bytes() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return texture_cache_.bytes();
}

void EffectGpuCache::clear() noexcept try {
  std::vector<core::FrameRef> evicted_frames;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    // 在持有 mutex_ 期间完成 unload_program（锁序与 get_or_load_program 一致：mutex_ -> 后端锁），
    // 防止并发 get_or_load_program 拿到即将被卸载的旧句柄（ABA 污染缓存）。
    if (hal::ICustomShaderRenderer* custom = renderer_.custom_shader_renderer();
        custom != nullptr) {
      for (const auto& [k, handle] : program_cache_) {
        (void)k;
        if (handle != hal::kInvalidShaderProgram) {
          custom->unload_program(handle);
        }
      }
    }
    program_cache_.clear();
    texture_cache_.clear(evicted_frames);
  }
} catch (...) {
  return;
}

void EffectGpuCache::trim_textures() noexcept try {
  std::vector<core::FrameRef> evicted_frames;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    texture_cache_.clear(evicted_frames);
  }
} catch (...) {
  return;
}

void EffectGpuCache::trim_for_renderer(const hal::IRenderer* renderer) noexcept try {
  if (renderer == nullptr) {
    return;
  }
  std::vector<core::FrameRef> evicted_frames;
  {
    auto& reg = effect_gpu_cache_registry();
    std::lock_guard<std::mutex> reg_lock(reg.mutex);
    for (EffectGpuCache* cache : reg.instances) {
      if (cache != nullptr && &cache->renderer_ == renderer) {
        std::lock_guard<std::mutex> cache_lock(cache->mutex_);
        cache->texture_cache_.clear(evicted_frames);
      }
    }
  }
} catch (...) {
  return;
}

}  // namespace yacut::editor
