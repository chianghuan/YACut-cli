// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "support/test_framework.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/editor/editor_runtime.hpp"
#include "yacut/editor/effect_gpu_cache.hpp"
#include "yacut/editor/ops/ops.hpp"
#include "yacut/effect/effect_package.hpp"
#include "yacut/ffmpeg/soft_image_decoder.hpp"
#include "yacut/hal/mock/mock_renderer.hpp"
#include "yacut/hal/renderer.hpp"

#if defined(__APPLE__)
#include "yacut/platform/apple/metal_renderer.hpp"
#endif

namespace {

using yacut::core::BufferHandle;
using yacut::core::BufferTraits;
using yacut::core::ErrorCode;
using yacut::core::Expected;
using yacut::core::FrameBufferPool;
using yacut::core::FrameRef;
using yacut::core::Task;
using yacut::core::VideoToken;
using yacut::editor::EditorRuntime;
using yacut::editor::EffectGpuCache;
using yacut::editor::OpContext;
using yacut::editor::kWorkingColor;
using yacut::editor::kWorkingColorLinearF16;
using yacut::effect::EffectPackage;
using yacut::effect::EffectPackageRegistry;
using yacut::effect::TextureColorMode;
using yacut::hal::BuiltinTextureKind;
using yacut::hal::ColorInfo;
using yacut::hal::CustomShaderRequest;
using yacut::hal::DecodedImage;
using yacut::hal::GpuTexture;
using yacut::hal::ICompositorRenderer;
using yacut::hal::ICustomShaderRenderer;
using yacut::hal::IGpuContext;
using yacut::hal::IImageDecoder;
using yacut::hal::IRenderer;
using yacut::hal::ImageDecodeOptions;
using yacut::hal::MockRenderer;
using yacut::hal::PixelFormat;
using yacut::hal::RenderResult;
using yacut::hal::ShaderProgramDesc;
using yacut::hal::ShaderProgramHandle;
using yacut::hal::StaticTextureColorMode;
using yacut::hal::StaticTextureDesc;
using yacut::hal::TextureKind;
using yacut::hal::TransferFunction;

struct TrackedStaticTexture : GpuTexture {
  std::vector<std::uint8_t> rgba8_copy;
  std::atomic<int>* live_counter = nullptr;

  ~TrackedStaticTexture() {
    if (live_counter != nullptr) {
      live_counter->fetch_sub(1, std::memory_order_relaxed);
    }
  }
};

FrameRef make_tracked_texture_frame(std::uint32_t width, std::uint32_t height,
                                    std::span<const std::uint8_t> rgba8, const ColorInfo& color,
                                    std::atomic<int>* live_counter) {
  auto* storage = new TrackedStaticTexture{};
  storage->rgba8_copy.assign(rgba8.begin(), rgba8.end());
  storage->native_texture = storage->rgba8_copy.data();
  storage->width = width;
  storage->height = height;
  storage->format = PixelFormat::rgba8;
  storage->kind = TextureKind::native_texture;
  storage->color = color;
  storage->live_counter = live_counter;
  if (live_counter != nullptr) {
    live_counter->fetch_add(1, std::memory_order_relaxed);
  }

  // 0 保留槽池持有该纹理，最后一个 FrameRef 析构时立即触发 traits.destroy 释放。
  BufferTraits traits;
  traits.create = [storage]() -> void* { return yacut::hal::to_texture_payload(storage); };
  traits.destroy = [](void* ptr) {
    delete yacut::hal::texture_storage_cast<TrackedStaticTexture>(ptr);
  };
  FrameBufferPool pool(std::move(traits), 0U);
  BufferHandle handle = pool.acquire();
  return FrameRef(std::move(handle));
}

struct RecordedProgramLoad {
  std::string cache_key;
  std::size_t vulkan_spv_size = 0;
  std::size_t metal_lib_size = 0;
  std::size_t metal_msl_size = 0;
  std::string entry_point;
  std::uint32_t ubo_binding = 0;
  std::uint32_t ubo_size_bytes = 0;
  std::vector<std::uint32_t> texture_bindings;
  PixelFormat output_format = PixelFormat::rgba16f;
};

struct RecordedTextureUpload {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  StaticTextureColorMode color_mode = StaticTextureColorMode::data;
  TransferFunction working_transfer = TransferFunction::sdr;
  std::vector<std::uint8_t> first_pixel_rgba;
};

class MockCustomShaderRenderer final : public ICustomShaderRenderer {
 public:
  Expected<ShaderProgramHandle> load_program(const ShaderProgramDesc& desc) override {
    RecordedProgramLoad rec;
    rec.cache_key = desc.cache_key;
    rec.vulkan_spv_size = desc.vulkan_spv.size();
    rec.metal_lib_size = desc.metal_lib.size();
    rec.metal_msl_size = desc.metal_msl.size();
    rec.entry_point = std::string(desc.entry_point);
    rec.ubo_binding = desc.ubo_binding;
    rec.ubo_size_bytes = desc.ubo_size_bytes;
    rec.texture_bindings = desc.texture_bindings;
    rec.output_format = desc.output_format;
    recorded_loads.push_back(std::move(rec));

    const ShaderProgramHandle handle = next_handle_++;
    active_handles.insert(handle);
    return handle;
  }

  void unload_program(ShaderProgramHandle handle) noexcept override {
    ++unload_count;
    active_handles.erase(handle);
  }

  Expected<FrameRef> upload_static_texture(const StaticTextureDesc& desc) override {
    if (desc.width == 0U || desc.height == 0U ||
        desc.rgba8_pixels.size() != static_cast<std::size_t>(desc.width) * desc.height * 4U) {
      return ErrorCode::invalid_argument;
    }
    RecordedTextureUpload rec;
    rec.width = desc.width;
    rec.height = desc.height;
    rec.color_mode = desc.color_mode;
    rec.working_transfer = desc.target_working_color.transfer;
    if (desc.rgba8_pixels.size() >= 4U) {
      rec.first_pixel_rgba.assign(desc.rgba8_pixels.begin(), desc.rgba8_pixels.begin() + 4);
    }
    recorded_uploads.push_back(std::move(rec));

    return make_tracked_texture_frame(desc.width, desc.height, desc.rgba8_pixels,
                                      desc.target_working_color, &live_uploaded_textures);
  }

  Expected<FrameRef> builtin_texture(BuiltinTextureKind kind) override {
    ++builtin_requests;
    const auto idx = static_cast<std::size_t>(kind);
    if (idx >= builtins_.size()) {
      return ErrorCode::invalid_argument;
    }
    if (!builtins_[idx].valid()) {
      std::array<std::uint8_t, 4> px = {0, 0, 0, 255};
      if (kind == BuiltinTextureKind::white) {
        px = {255, 255, 255, 255};
      } else if (kind == BuiltinTextureKind::transparent) {
        px = {0, 0, 0, 0};
      }
      builtins_[idx] = make_tracked_texture_frame(1U, 1U, px, kWorkingColor, nullptr);
    }
    return builtins_[idx];
  }

  Task<Expected<RenderResult>> render(const CustomShaderRequest&, const VideoToken&) override {
    co_return ErrorCode::unsupported_format;
  }

  std::vector<RecordedProgramLoad> recorded_loads;
  std::vector<RecordedTextureUpload> recorded_uploads;
  std::unordered_set<ShaderProgramHandle> active_handles;
  std::size_t unload_count = 0;
  std::size_t builtin_requests = 0;
  std::atomic<int> live_uploaded_textures{0};

 private:
  ShaderProgramHandle next_handle_ = 1U;
  std::array<FrameRef, 3> builtins_;
};

class MockRendererWithCustomShader final : public IRenderer {
 public:
  IGpuContext& context() noexcept override { return base_.context(); }
  ICompositorRenderer* compositor_renderer() noexcept override {
    return base_.compositor_renderer();
  }
  ICustomShaderRenderer* custom_shader_renderer() noexcept override { return &custom_; }

  MockCustomShaderRenderer& custom() noexcept { return custom_; }

 private:
  MockRenderer base_;
  MockCustomShaderRenderer custom_;
};

// 固定返回 2x2 带 padding stride 的 BGRA8 像素，验证 BGRA8 -> 紧密 RGBA8 转换。
class SyntheticBgraImageDecoder final : public IImageDecoder {
 public:
  SyntheticBgraImageDecoder(std::uint8_t b, std::uint8_t g, std::uint8_t r, std::uint8_t a)
      : b_(b), g_(g), r_(r), a_(a) {}

  std::string_view name() const noexcept override { return "synthetic_bgra"; }

  Expected<DecodedImage> decode_file(std::string_view, const ImageDecodeOptions&) override {
    constexpr std::uint32_t kW = 2U;
    constexpr std::uint32_t kH = 2U;
    constexpr std::uint32_t kStride = 16U;  // 故意大于 kW * 4 = 8，验证 stride 紧缩
    FrameBufferPool pool(yacut::core::byte_buffer_traits(static_cast<std::size_t>(kStride) * kH),
                         0U);
    BufferHandle handle = pool.acquire();
    auto* dst = static_cast<std::uint8_t*>(handle.data());
    std::memset(dst, 0xCC, handle.size());
    for (std::uint32_t y = 0; y < kH; ++y) {
      std::uint8_t* row = dst + static_cast<std::size_t>(y) * kStride;
      for (std::uint32_t x = 0; x < kW; ++x) {
        row[x * 4U + 0U] = b_;
        row[x * 4U + 1U] = g_;
        row[x * 4U + 2U] = r_;
        row[x * 4U + 3U] = a_;
      }
    }
    DecodedImage img;
    img.frame = FrameRef(std::move(handle));
    img.width = kW;
    img.height = kH;
    img.stride = kStride;
    img.format = PixelFormat::bgra8;
    return img;
  }

 private:
  std::uint8_t b_;
  std::uint8_t g_;
  std::uint8_t r_;
  std::uint8_t a_;
};

std::filesystem::path burn_wipe_package_path() {
  return std::filesystem::path(YACUT_SOURCE_DIR) / "tests/data/packages/burn_wipe.yafx";
}

TEST(effect_gpu_cache, ProgramCachingDeduplicationAndMultiPassSelection) {
  EffectPackageRegistry registry;
  auto loaded = registry.load_from_path(burn_wipe_package_path());
  ASSERT_TRUE(loaded.has_value());
  const EffectPackage& pkg = *loaded.value();

  MockRendererWithCustomShader renderer;
  std::vector<std::unique_ptr<IImageDecoder>> decoders;
  EffectGpuCache cache(renderer, decoders);

  // 1. 同 (sha256, "", rgba16f) 命中去重缓存，只触发一次 load_program。
  auto h1 = cache.get_or_load_program(pkg, "", PixelFormat::rgba16f);
  ASSERT_TRUE(h1.has_value());
  EXPECT_NE(h1.value(), yacut::hal::kInvalidShaderProgram);

  auto h1_again = cache.get_or_load_program(pkg, "", PixelFormat::rgba16f);
  ASSERT_TRUE(h1_again.has_value());
  EXPECT_EQ(h1_again.value(), h1.value());
  EXPECT_EQ(renderer.custom().recorded_loads.size(), 1U);
  EXPECT_EQ(cache.program_cache_size(), 1U);

  const RecordedProgramLoad& rec0 = renderer.custom().recorded_loads[0];
  EXPECT_EQ(rec0.cache_key, pkg.sha256 + ":");
  EXPECT_EQ(rec0.entry_point, std::string("frag_main"));
  EXPECT_EQ(rec0.ubo_binding, pkg.manifest.uniform_buffer.binding);
  EXPECT_EQ(rec0.ubo_size_bytes, pkg.manifest.uniform_buffer.size_bytes);
  EXPECT_EQ(rec0.output_format, PixelFormat::rgba16f);
  EXPECT_TRUE(rec0.vulkan_spv_size > 0U);
  EXPECT_TRUE(rec0.metal_msl_size > 0U);
  ASSERT_EQ(rec0.texture_bindings.size(), 3U);
  EXPECT_EQ(rec0.texture_bindings[0], 1U);
  EXPECT_EQ(rec0.texture_bindings[1], 2U);
  EXPECT_EQ(rec0.texture_bindings[2], 3U);
#if defined(__APPLE__)
  EXPECT_EQ(rec0.metal_lib_size, pkg.entry_shader.metal_macos_lib.size());
#endif

  // 2. 不同 output_format 独立编译缓存。
  auto h2 = cache.get_or_load_program(pkg, "", PixelFormat::bgra8);
  ASSERT_TRUE(h2.has_value());
  EXPECT_NE(h2.value(), h1.value());
  EXPECT_EQ(renderer.custom().recorded_loads.size(), 2U);
  EXPECT_EQ(cache.program_cache_size(), 2U);

  // 3. Phase 5 多 Pass 命名着色器查找、私有 UBO/纹理绑定传递与不存在着色器报错。
  EffectPackage multi_pkg = pkg;
  multi_pkg.shaders.emplace("blur_h", pkg.entry_shader);
  {
    yacut::effect::EffectShaderEntry blur_manifest_entry = pkg.manifest.entry_shader;
    yacut::effect::UniformBufferLayout blur_ubo;
    blur_ubo.binding = 0U;
    blur_ubo.size_bytes = 32U;
    blur_manifest_entry.uniform_buffer = blur_ubo;
    blur_manifest_entry.textures = std::vector<yacut::effect::EffectTextureSlot>{
        yacut::effect::EffectTextureSlot{
            .binding = 1U, .name = "u_src", .source = yacut::effect::TextureSource::prev_pass, .path = {}},
    };
    multi_pkg.manifest.shaders.emplace("blur_h", std::move(blur_manifest_entry));
  }
  auto h3 = cache.get_or_load_program(multi_pkg, "blur_h", PixelFormat::rgba16f);
  ASSERT_TRUE(h3.has_value());
  EXPECT_NE(h3.value(), h1.value());
  EXPECT_EQ(renderer.custom().recorded_loads.size(), 3U);
  EXPECT_EQ(renderer.custom().recorded_loads[2].cache_key, pkg.sha256 + ":blur_h");
  EXPECT_EQ(renderer.custom().recorded_loads[2].ubo_size_bytes, 32U);
  ASSERT_EQ(renderer.custom().recorded_loads[2].texture_bindings.size(), 1U);
  EXPECT_EQ(renderer.custom().recorded_loads[2].texture_bindings[0], 1U);

  auto missing = cache.get_or_load_program(multi_pkg, "nonexistent_pass", PixelFormat::rgba16f);
  EXPECT_FALSE(missing.has_value());
  EXPECT_EQ(missing.error(), ErrorCode::invalid_argument);

  cache.clear();
  EXPECT_EQ(cache.program_cache_size(), 0U);
  EXPECT_TRUE(renderer.custom().active_handles.empty());
  EXPECT_EQ(renderer.custom().unload_count, 3U);
}

TEST(effect_gpu_cache, AssetTextureDecodingColorModeSeparationAndLruEviction) {
  EffectPackageRegistry registry;
  auto loaded = registry.load_from_path(burn_wipe_package_path());
  ASSERT_TRUE(loaded.has_value());
  const EffectPackage& pkg = *loaded.value();

  MockRendererWithCustomShader renderer;
  std::vector<std::unique_ptr<IImageDecoder>> decoders;
  decoders.push_back(std::make_unique<yacut::ffmpeg::FFmpegSoftImageDecoder>());
  EffectGpuCache cache(renderer, decoders);

  // 1. 解码真实包内 assets/noise_mask.png（data 模式）。
  auto tex_data = cache.get_or_load_asset_texture(pkg, "assets/noise_mask.png",
                                                  TextureColorMode::data, kWorkingColorLinearF16);
  ASSERT_TRUE(tex_data.has_value());
  ASSERT_TRUE(tex_data.value().valid());
  EXPECT_EQ(renderer.custom().recorded_uploads.size(), 1U);
  EXPECT_TRUE(renderer.custom().recorded_uploads[0].width > 0U);
  EXPECT_TRUE(renderer.custom().recorded_uploads[0].height > 0U);
  EXPECT_EQ(renderer.custom().recorded_uploads[0].color_mode, StaticTextureColorMode::data);

  // 命中缓存不再重复上传（data 模式跨 linear/sdr 工作空间也复用同一纹理）。
  auto tex_data_hit = cache.get_or_load_asset_texture(
      pkg, "assets/noise_mask.png", TextureColorMode::data, kWorkingColorLinearF16);
  ASSERT_TRUE(tex_data_hit.has_value());
  EXPECT_EQ(tex_data_hit.value().payload(), tex_data.value().payload());
  auto tex_data_sdr_hit = cache.get_or_load_asset_texture(
      pkg, "assets/noise_mask.png", TextureColorMode::data, kWorkingColor);
  ASSERT_TRUE(tex_data_sdr_hit.has_value());
  EXPECT_EQ(tex_data_sdr_hit.value().payload(), tex_data.value().payload());
  tex_data_sdr_hit.value().reset();
  EXPECT_EQ(renderer.custom().recorded_uploads.size(), 1U);

  // 2. data vs working_color 及 linear vs sdr 各自独立键缓存。
  auto tex_wc_lin = cache.get_or_load_asset_texture(
      pkg, "assets/noise_mask.png", TextureColorMode::working_color, kWorkingColorLinearF16);
  ASSERT_TRUE(tex_wc_lin.has_value());
  EXPECT_NE(tex_wc_lin.value().payload(), tex_data.value().payload());
  EXPECT_EQ(renderer.custom().recorded_uploads.size(), 2U);
  EXPECT_EQ(renderer.custom().recorded_uploads[1].color_mode,
            StaticTextureColorMode::working_color);
  EXPECT_EQ(renderer.custom().recorded_uploads[1].working_transfer, TransferFunction::linear);

  auto tex_wc_sdr = cache.get_or_load_asset_texture(
      pkg, "assets/noise_mask.png", TextureColorMode::working_color, kWorkingColor);
  ASSERT_TRUE(tex_wc_sdr.has_value());
  EXPECT_NE(tex_wc_sdr.value().payload(), tex_wc_lin.value().payload());
  EXPECT_EQ(renderer.custom().recorded_uploads.size(), 3U);
  EXPECT_EQ(renderer.custom().recorded_uploads[2].working_transfer, TransferFunction::sdr);
  EXPECT_EQ(cache.texture_cache_size(), 3U);

  // 3. 验证 LRU 淘汰与引用释放：刷新 tex_data 为最新，再把上限收到 2，应淘汰 tex_wc_lin。
  tex_data.value().reset();
  tex_data_hit.value().reset();
  tex_wc_lin.value().reset();
  tex_wc_sdr.value().reset();
  EXPECT_EQ(renderer.custom().live_uploaded_textures.load(), 3);

  {
    auto touch = cache.get_or_load_asset_texture(pkg, "assets/noise_mask.png",
                                                 TextureColorMode::data, kWorkingColorLinearF16);
    ASSERT_TRUE(touch.has_value());
  }
  cache.set_texture_cache_budget(2U, EffectGpuCache::kDefaultMaxTextureBytes);
  EXPECT_EQ(cache.texture_cache_size(), 2U);
  EXPECT_EQ(renderer.custom().live_uploaded_textures.load(), 2);

  // tex_data 和 tex_wc_sdr 仍在缓存，tex_wc_lin 已被淘汰。
  auto rehit_data = cache.get_or_load_asset_texture(
      pkg, "assets/noise_mask.png", TextureColorMode::data, kWorkingColorLinearF16);
  ASSERT_TRUE(rehit_data.has_value());
  EXPECT_EQ(renderer.custom().recorded_uploads.size(), 3U);

  auto reload_wc_lin = cache.get_or_load_asset_texture(
      pkg, "assets/noise_mask.png", TextureColorMode::working_color, kWorkingColorLinearF16);
  ASSERT_TRUE(reload_wc_lin.has_value());
  EXPECT_EQ(renderer.custom().recorded_uploads.size(), 4U);

  rehit_data.value().reset();
  reload_wc_lin.value().reset();
  cache.clear();
  EXPECT_EQ(cache.texture_cache_size(), 0U);
  EXPECT_EQ(cache.texture_cache_bytes(), 0U);
  EXPECT_EQ(renderer.custom().live_uploaded_textures.load(), 0);
}

TEST(effect_gpu_cache, Bgra8ToTightRgba8ConversionAndBuiltinForwarding) {
  MockRendererWithCustomShader renderer;
  std::vector<std::unique_ptr<IImageDecoder>> decoders;
  decoders.push_back(std::make_unique<SyntheticBgraImageDecoder>(10U, 20U, 30U, 240U));
  EffectGpuCache cache(renderer, decoders);

  EffectPackage synthetic;
  synthetic.sha256 = "0123456789abcdef";
  synthetic.assets.emplace("assets/test.png",
                           std::vector<std::byte>{std::byte{0x89}, std::byte{0x50}});

  auto uploaded = cache.get_or_load_asset_texture(synthetic, "assets/test.png",
                                                  TextureColorMode::data, kWorkingColor);
  ASSERT_TRUE(uploaded.has_value());
  ASSERT_EQ(renderer.custom().recorded_uploads.size(), 1U);
  const auto& up = renderer.custom().recorded_uploads[0];
  EXPECT_EQ(up.width, 2U);
  EXPECT_EQ(up.height, 2U);
  ASSERT_EQ(up.first_pixel_rgba.size(), 4U);
  EXPECT_EQ(up.first_pixel_rgba[0], 30U);   // R
  EXPECT_EQ(up.first_pixel_rgba[1], 20U);   // G
  EXPECT_EQ(up.first_pixel_rgba[2], 10U);   // B
  EXPECT_EQ(up.first_pixel_rgba[3], 240U);  // A

  auto b_black = cache.get_builtin_texture(BuiltinTextureKind::black);
  auto b_white = cache.get_builtin_texture(BuiltinTextureKind::white);
  auto b_trans = cache.get_builtin_texture(BuiltinTextureKind::transparent);
  ASSERT_TRUE(b_black.has_value() && b_black.value().valid());
  ASSERT_TRUE(b_white.has_value() && b_white.value().valid());
  ASSERT_TRUE(b_trans.has_value() && b_trans.value().valid());
  EXPECT_EQ(renderer.custom().builtin_requests, 3U);

  uploaded.value().reset();
  cache.clear();
  EXPECT_EQ(renderer.custom().live_uploaded_textures.load(), 0);
}

TEST(effect_gpu_cache, OpContextIntegrationShutdownAndUnsupportedFallback) {
  // 1. 集成进 OpContext：验证默认 effect_packages 非空、shutdown 清空所有句柄与纹理。
  {
    EditorRuntime runtime;
    MockRendererWithCustomShader renderer;
    OpContext ctx(runtime, renderer, {});
    ASSERT_TRUE(ctx.effect_packages != nullptr);

    auto loaded = ctx.effect_packages->load_from_path(burn_wipe_package_path());
    ASSERT_TRUE(loaded.has_value());
    const EffectPackage& pkg = *loaded.value();

    auto prog = ctx.effect_gpu_cache().get_or_load_program(pkg, "", PixelFormat::rgba16f);
    ASSERT_TRUE(prog.has_value());
    {
      auto tex = ctx.effect_gpu_cache().get_or_load_asset_texture(
          pkg, "assets/noise_mask.png", TextureColorMode::data, kWorkingColorLinearF16);
      ASSERT_TRUE(tex.has_value());
    }
    EXPECT_EQ(ctx.effect_gpu_cache().program_cache_size(), 1U);
    EXPECT_EQ(ctx.effect_gpu_cache().texture_cache_size(), 1U);
    EXPECT_EQ(renderer.custom().active_handles.size(), 1U);
    EXPECT_EQ(renderer.custom().live_uploaded_textures.load(), 1);

    ctx.shutdown();
    EXPECT_EQ(ctx.effect_gpu_cache().program_cache_size(), 0U);
    EXPECT_EQ(ctx.effect_gpu_cache().texture_cache_size(), 0U);
    EXPECT_EQ(ctx.effect_gpu_cache().texture_cache_bytes(), 0U);
    EXPECT_TRUE(renderer.custom().active_handles.empty());
    EXPECT_EQ(renderer.custom().unload_count, 1U);
    EXPECT_EQ(renderer.custom().live_uploaded_textures.load(), 0);
  }

  // 2. 不支持 custom_shader_renderer 的后端（CPU / MockRenderer）优雅返回 unsupported_format。
  {
    EditorRuntime runtime;
    MockRenderer plain_renderer;
    OpContext ctx(runtime, plain_renderer, {});
    auto loaded = ctx.effect_packages->load_from_path(burn_wipe_package_path());
    ASSERT_TRUE(loaded.has_value());
    const EffectPackage& pkg = *loaded.value();

    auto prog = ctx.effect_gpu_cache().get_or_load_program(pkg, "", PixelFormat::bgra8);
    EXPECT_FALSE(prog.has_value());
    EXPECT_EQ(prog.error(), ErrorCode::unsupported_format);

    auto tex = ctx.effect_gpu_cache().get_or_load_asset_texture(
        pkg, "assets/noise_mask.png", TextureColorMode::data, kWorkingColor);
    EXPECT_FALSE(tex.has_value());
    EXPECT_EQ(tex.error(), ErrorCode::unsupported_format);

    auto bi = ctx.effect_gpu_cache().get_builtin_texture(BuiltinTextureKind::black);
    EXPECT_FALSE(bi.has_value());
    EXPECT_EQ(bi.error(), ErrorCode::unsupported_format);
  }
}

#if defined(__APPLE__)
TEST(effect_gpu_cache, AppleMetalOptionalSmoke) {
  yacut::platform::apple::MetalRenderer metal;
  if (!metal.valid() || metal.custom_shader_renderer() == nullptr) {
    return;
  }

  EditorRuntime runtime;
  OpContext ctx(runtime, metal, {});
  auto loaded = ctx.effect_packages->load_from_path(burn_wipe_package_path());
  ASSERT_TRUE(loaded.has_value());
  const EffectPackage& pkg = *loaded.value();

  auto prog = ctx.effect_gpu_cache().get_or_load_program(pkg, "", PixelFormat::rgba16f);
  ASSERT_TRUE(prog.has_value());
  EXPECT_NE(prog.value(), yacut::hal::kInvalidShaderProgram);

  auto tex = ctx.effect_gpu_cache().get_or_load_asset_texture(
      pkg, "assets/noise_mask.png", TextureColorMode::data, kWorkingColorLinearF16);
  ASSERT_TRUE(tex.has_value());
  ASSERT_TRUE(tex.value().valid());

  auto bi = ctx.effect_gpu_cache().get_builtin_texture(BuiltinTextureKind::black);
  ASSERT_TRUE(bi.has_value());
  ASSERT_TRUE(bi.value().valid());

  tex.value().reset();
  bi.value().reset();
  ctx.shutdown();
  EXPECT_EQ(ctx.effect_gpu_cache().program_cache_size(), 0U);
  EXPECT_EQ(ctx.effect_gpu_cache().texture_cache_size(), 0U);
}
#endif

}  // namespace
