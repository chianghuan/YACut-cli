// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// Apple Metal 自定义片段着色器渲染器（hal::ICustomShaderRenderer）：
// - 内置全屏三角形顶点着色器（3 顶点无顶点缓冲，输出 [[user(locn0)]] float2 v_uv，
//   左上角 (0, 0) -> 右下角 (1, 1)，与 Metal 合成器 UV 约定严格一致）；
// - load_program：按 (cache_key, output_format) 去重；优先加载预编译 .metallib，
//   失败或为空时回退编译离线转译的 metal_msl 并启用可选 MTLBinaryArchive 磁盘缓存；
// - upload_static_texture：严格区分 data（RGBA8Unorm）与 working_color（线性工作空间走
//   RGBA8Unorm_sRGB 硬件解码，其余走 RGBA8Unorm），包装为 MetalTextureStorage；
// - builtin_texture：懒创建并缓存 1x1 black / white / transparent 只读纹理；
// - render：强制绑定 context.executor() 亲和，按 --msl-decoration-binding 1:1 绑定
//   texture(k) 与 sampler(k)，推进 timeline fence 并异步返回。

#include "yacut/platform/apple/metal_renderer_internal.hpp"

#include <dispatch/dispatch.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yacut/core/coroutine/callback_awaiter.hpp"
#include "yacut/core/executor/executor.hpp"
#include "yacut/core/runtime/buffer_pool.hpp"

namespace yacut::platform::apple {
namespace {

inline constexpr const char* kMetalCustomShaderVertexSource = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct CustomShaderVertexOut {
  float4 position [[position]];
  float2 v_uv [[user(locn0)]];
};

vertex CustomShaderVertexOut mf_custom_shader_vertex(uint vid [[vertex_id]]) {
  const float2 pos[3] = {
      float2(-1.0,  1.0),
      float2( 3.0,  1.0),
      float2(-1.0, -3.0),
  };
  const float2 uv[3] = {
      float2(0.0, 0.0),
      float2(2.0, 0.0),
      float2(0.0, 2.0),
  };
  CustomShaderVertexOut out;
  out.position = float4(pos[vid], 0.0, 1.0);
  out.v_uv = uv[vid];
  return out;
}
)MSL";

inline constexpr std::size_t kMaxInlineFragmentBytes = 4096U;
inline constexpr std::uint32_t kMaxCustomUboBytes = 16384U;
inline constexpr std::uint32_t kMaxFragmentBufferIndex = 31U;
inline constexpr std::uint32_t kMaxFragmentSamplerIndex = 16U;

MTLPixelFormat custom_output_mtl_format(hal::PixelFormat fmt) noexcept {
  switch (fmt) {
    case hal::PixelFormat::rgba16f:
      return MTLPixelFormatRGBA16Float;
    case hal::PixelFormat::bgra8:
      return MTLPixelFormatBGRA8Unorm;
    case hal::PixelFormat::rgba8:
      return MTLPixelFormatRGBA8Unorm;
    default:
      return MTLPixelFormatInvalid;
  }
}

MTLSamplerMinMagFilter to_mtl_filter(hal::SamplerFilter filter) noexcept {
  return filter == hal::SamplerFilter::nearest ? MTLSamplerMinMagFilterNearest
                                               : MTLSamplerMinMagFilterLinear;
}

MTLSamplerAddressMode to_mtl_address(hal::SamplerAddress address) noexcept {
  switch (address) {
    case hal::SamplerAddress::repeat:
      return MTLSamplerAddressModeRepeat;
    case hal::SamplerAddress::mirrored_repeat:
      return MTLSamplerAddressModeMirrorRepeat;
    case hal::SamplerAddress::clamp_to_edge:
    default:
      return MTLSamplerAddressModeClampToEdge;
  }
}

std::size_t filter_index(hal::SamplerFilter filter) noexcept {
  return filter == hal::SamplerFilter::nearest ? 1U : 0U;
}

std::size_t address_index(hal::SamplerAddress address) noexcept {
  switch (address) {
    case hal::SamplerAddress::repeat:
      return 1U;
    case hal::SamplerAddress::mirrored_repeat:
      return 2U;
    case hal::SamplerAddress::clamp_to_edge:
    default:
      return 0U;
  }
}

std::uint64_t fnv1a_64(std::string_view text, std::uint64_t seed = 14695981039346656037ULL) noexcept {
  std::uint64_t h = seed;
  for (unsigned char c : text) {
    h ^= static_cast<std::uint64_t>(c);
    h *= 1099511628211ULL;
  }
  return h;
}

std::string binary_archive_filename(std::string_view cache_key, std::string_view entry_point,
                                    hal::PixelFormat fmt, std::string_view device_name) {
  std::uint64_t h = fnv1a_64(cache_key);
  h = fnv1a_64(":", h);
  h = fnv1a_64(entry_point, h);
  h = fnv1a_64(":", h);
  h = fnv1a_64(device_name, h);
  h ^= static_cast<std::uint64_t>(fmt) * 0x9e3779b97f4a7c15ULL;
  char buf[40];
  std::snprintf(buf, sizeof(buf), "pso_%016llx.metallib_archive",
                static_cast<unsigned long long>(h));
  return std::string(buf);
}

core::BufferTraits standalone_texture_traits() {
  core::BufferTraits traits;
  traits.create = []() -> void* { return hal::to_texture_payload(new MetalTextureStorage{}); };
  traits.destroy = [](void* payload) {
    @autoreleasepool {
      delete hal::texture_storage_cast<MetalTextureStorage>(payload);
    }
  };
  traits.payload_size = 0;
  return traits;
}

struct ProgramCacheKey {
  std::string cache_key;
  hal::PixelFormat output_format = hal::PixelFormat::rgba16f;

  bool operator==(const ProgramCacheKey& other) const noexcept = default;
};

struct ProgramCacheKeyHash {
  std::size_t operator()(const ProgramCacheKey& k) const noexcept {
    const std::size_t h1 = std::hash<std::string>{}(k.cache_key);
    const std::size_t h2 = static_cast<std::size_t>(k.output_format);
    return h1 ^ (h2 * 0x9e3779b97f4a7c15ULL + 0x9e3779b9U + (h1 << 6U) + (h1 >> 2U));
  }
};

struct ProgramEntry {
  id<MTLRenderPipelineState> pso = nil;
  hal::PixelFormat output_format = hal::PixelFormat::rgba16f;
  std::uint32_t ubo_binding = 0;
  std::uint32_t ubo_size_bytes = 0;
  std::uint32_t expected_texture_mask = 0;
  std::size_t texture_binding_count = 0;
  std::string cache_key;
};

class MetalCustomShaderRenderer final : public hal::ICustomShaderRenderer {
 public:
  MetalCustomShaderRenderer(MetalGpuContext& context, id<MTLDevice> device)
      : context_(context), device_(device), static_tex_pool_(standalone_texture_traits(), 0) {
    @autoreleasepool {
      if (device_ == nil) {
        return;
      }
      NSError* err = nil;
      MTLCompileOptions* opts = [[MTLCompileOptions alloc] init];
      NSString* src = [NSString stringWithUTF8String:kMetalCustomShaderVertexSource];
      vertex_library_ = [device_ newLibraryWithSource:src options:opts error:&err];
      if (vertex_library_ == nil) {
        return;
      }
      vertex_fn_ = [vertex_library_ newFunctionWithName:@"mf_custom_shader_vertex"];
      if (vertex_fn_ == nil) {
        return;
      }

      const std::array<hal::SamplerFilter, 2> filters{
          hal::SamplerFilter::linear, hal::SamplerFilter::nearest};
      const std::array<hal::SamplerAddress, 3> addresses{
          hal::SamplerAddress::clamp_to_edge, hal::SamplerAddress::repeat,
          hal::SamplerAddress::mirrored_repeat};
      bool samplers_ok = true;
      for (std::size_t f = 0; f < filters.size(); ++f) {
        for (std::size_t a = 0; a < addresses.size(); ++a) {
          MTLSamplerDescriptor* sdesc = [[MTLSamplerDescriptor alloc] init];
          sdesc.minFilter = to_mtl_filter(filters[f]);
          sdesc.magFilter = to_mtl_filter(filters[f]);
          sdesc.sAddressMode = to_mtl_address(addresses[a]);
          sdesc.tAddressMode = to_mtl_address(addresses[a]);
          sdesc.rAddressMode = to_mtl_address(addresses[a]);
          samplers_[f][a] = [device_ newSamplerStateWithDescriptor:sdesc];
          if (samplers_[f][a] == nil) {
            samplers_ok = false;
          }
        }
      }
      ready_ = samplers_ok;
    }
  }

  ~MetalCustomShaderRenderer() override {
    @autoreleasepool {
      {
        std::lock_guard<std::mutex> lock(programs_mutex_);
        programs_.clear();
        key_to_handle_.clear();
      }
      {
        std::lock_guard<std::mutex> lock(builtin_mutex_);
        for (core::FrameRef& tex : builtin_textures_) {
          tex.reset();
        }
      }
      for (std::size_t f = 0; f < 2U; ++f) {
        for (std::size_t a = 0; a < 3U; ++a) {
          samplers_[f][a] = nil;
        }
      }
      vertex_fn_ = nil;
      vertex_library_ = nil;
      device_ = nil;
      ready_ = false;
    }
  }

  bool ready() const noexcept { return ready_; }

  core::Expected<hal::ShaderProgramHandle> load_program(
      const hal::ShaderProgramDesc& desc) override {
    if (!ready_ || device_ == nil || vertex_fn_ == nil) {
      return core::ErrorCode::not_ready;
    }
    const MTLPixelFormat mtl_fmt = custom_output_mtl_format(desc.output_format);
    if (mtl_fmt == MTLPixelFormatInvalid) {
      return core::ErrorCode::unsupported_format;
    }
    if (desc.metal_lib.empty() && desc.metal_msl.empty()) {
      return core::ErrorCode::invalid_argument;
    }
    if (desc.ubo_size_bytes > kMaxCustomUboBytes) {
      return core::ErrorCode::invalid_argument;
    }
    if (desc.ubo_size_bytes > 0U && desc.ubo_binding >= kMaxFragmentBufferIndex) {
      return core::ErrorCode::invalid_argument;
    }

    std::uint32_t expected_tex_mask = 0U;
    for (const std::uint32_t binding : desc.texture_bindings) {
      if (binding >= kMaxFragmentSamplerIndex) {
        return core::ErrorCode::invalid_argument;
      }
      if (desc.ubo_size_bytes > 0U && binding == desc.ubo_binding) {
        return core::ErrorCode::invalid_argument;
      }
      const std::uint32_t bit = 1U << binding;
      if ((expected_tex_mask & bit) != 0U) {
        return core::ErrorCode::invalid_argument;
      }
      expected_tex_mask |= bit;
    }

    const bool has_cache_key = !desc.cache_key.empty();
    if (has_cache_key) {
      std::lock_guard<std::mutex> lock(programs_mutex_);
      const auto it = key_to_handle_.find(ProgramCacheKey{desc.cache_key, desc.output_format});
      if (it != key_to_handle_.end()) {
        return it->second;
      }
    }

    const std::string entry_str =
        desc.entry_point.empty() ? std::string("frag_main") : std::string(desc.entry_point);

    id<MTLRenderPipelineState> pso = nil;
    @autoreleasepool {
      NSString* entry_ns = [[NSString alloc] initWithBytes:entry_str.data()
                                                    length:entry_str.size()
                                                  encoding:NSUTF8StringEncoding];
      if (entry_ns == nil) {
        return core::ErrorCode::invalid_argument;
      }

      id<MTLFunction> frag_fn = nil;
      bool used_msl_fallback = false;

      // 优先级 1：直接加载预编译 .metallib 字节流。
      if (!desc.metal_lib.empty()) {
        dispatch_data_t data = dispatch_data_create(desc.metal_lib.data(), desc.metal_lib.size(),
                                                    nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        if (data != nullptr) {
          NSError* err = nil;
          id<MTLLibrary> lib = [device_ newLibraryWithData:data error:&err];
          if (lib != nil) {
            frag_fn = [lib newFunctionWithName:entry_ns];
          }
        }
      }

      // 优先级 2：回退编译离线转译的 metal_msl 源码（可搭配 MTLBinaryArchive 磁盘缓存）。
      if (frag_fn == nil && !desc.metal_msl.empty()) {
        used_msl_fallback = true;
        NSString* src = [[NSString alloc] initWithBytes:desc.metal_msl.data()
                                                 length:desc.metal_msl.size()
                                               encoding:NSUTF8StringEncoding];
        if (src != nil) {
          NSError* err = nil;
          MTLCompileOptions* opts = [[MTLCompileOptions alloc] init];
          id<MTLLibrary> lib = [device_ newLibraryWithSource:src options:opts error:&err];
          if (lib != nil) {
            frag_fn = [lib newFunctionWithName:entry_ns];
          }
        }
      }

      if (frag_fn == nil) {
        return core::ErrorCode::render_failed;
      }

      MTLRenderPipelineDescriptor* pipe_desc = [[MTLRenderPipelineDescriptor alloc] init];
      pipe_desc.vertexFunction = vertex_fn_;
      pipe_desc.fragmentFunction = frag_fn;
      pipe_desc.colorAttachments[0].pixelFormat = mtl_fmt;
      pipe_desc.colorAttachments[0].blendingEnabled = NO;

      // MSL 源码回退路径启用可选 MTLBinaryArchive 磁盘缓存（失败不影响正常编译）。
      if (used_msl_fallback && has_cache_key) {
        if (@available(macOS 11.0, iOS 14.0, *)) {
          pso = build_pso_with_binary_archive(pipe_desc, desc.cache_key, entry_str,
                                              desc.output_format);
        }
      }
      if (pso == nil) {
        NSError* err = nil;
        pso = [device_ newRenderPipelineStateWithDescriptor:pipe_desc error:&err];
      }
      if (pso == nil) {
        return core::ErrorCode::render_failed;
      }
    }

    std::lock_guard<std::mutex> lock(programs_mutex_);
    if (has_cache_key) {
      const ProgramCacheKey cache_key{desc.cache_key, desc.output_format};
      const auto it = key_to_handle_.find(cache_key);
      if (it != key_to_handle_.end()) {
        return it->second;
      }
      const hal::ShaderProgramHandle handle = next_handle_++;
      programs_.emplace(
          handle, ProgramEntry{pso, desc.output_format, desc.ubo_binding, desc.ubo_size_bytes,
                               expected_tex_mask, desc.texture_bindings.size(), desc.cache_key});
      key_to_handle_.emplace(cache_key, handle);
      return handle;
    }

    const hal::ShaderProgramHandle handle = next_handle_++;
    programs_.emplace(handle,
                      ProgramEntry{pso, desc.output_format, desc.ubo_binding, desc.ubo_size_bytes,
                                   expected_tex_mask, desc.texture_bindings.size(), {}});
    return handle;
  }

  void unload_program(hal::ShaderProgramHandle handle) noexcept override {
    if (handle == hal::kInvalidShaderProgram) {
      return;
    }
    @autoreleasepool {
      ProgramEntry removed;
      {
        std::lock_guard<std::mutex> lock(programs_mutex_);
        const auto it = programs_.find(handle);
        if (it == programs_.end()) {
          return;
        }
        if (!it->second.cache_key.empty()) {
          const ProgramCacheKey key{it->second.cache_key, it->second.output_format};
          const auto kit = key_to_handle_.find(key);
          if (kit != key_to_handle_.end() && kit->second == handle) {
            key_to_handle_.erase(kit);
          }
        }
        removed = std::move(it->second);
        programs_.erase(it);
      }
      removed.pso = nil;
    }
  }

  core::Expected<core::FrameRef> upload_static_texture(
      const hal::StaticTextureDesc& desc) override {
    if (!ready_ || device_ == nil) {
      return core::ErrorCode::not_ready;
    }
    if (desc.width == 0 || desc.height == 0 || desc.width > kMaxTextureSize ||
        desc.height > kMaxTextureSize) {
      return core::ErrorCode::invalid_argument;
    }
    const std::uint64_t expected_bytes =
        static_cast<std::uint64_t>(desc.width) * static_cast<std::uint64_t>(desc.height) * 4ULL;
    if (desc.rgba8_pixels.size() != expected_bytes) {
      return core::ErrorCode::invalid_argument;
    }

    const bool hardware_srgb_decode =
        (desc.color_mode == hal::StaticTextureColorMode::working_color &&
         desc.target_working_color.transfer == hal::TransferFunction::linear);
    const MTLPixelFormat mtl_fmt =
        hardware_srgb_decode ? MTLPixelFormatRGBA8Unorm_sRGB : MTLPixelFormatRGBA8Unorm;

    @autoreleasepool {
      MTLTextureDescriptor* tdesc =
          [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:mtl_fmt
                                                             width:desc.width
                                                            height:desc.height
                                                         mipmapped:NO];
      tdesc.storageMode = MTLStorageModeShared;
      tdesc.usage = MTLTextureUsageShaderRead;
      id<MTLTexture> tex = [device_ newTextureWithDescriptor:tdesc];
      if (tex == nil) {
        return core::ErrorCode::render_failed;
      }
      [tex replaceRegion:MTLRegionMake2D(0, 0, desc.width, desc.height)
             mipmapLevel:0
               withBytes:desc.rgba8_pixels.data()
             bytesPerRow:static_cast<std::size_t>(desc.width) * 4U];

      core::BufferHandle handle = static_tex_pool_.acquire();
      if (!handle.valid()) {
        return core::ErrorCode::render_failed;
      }
      auto* storage = hal::texture_storage_cast<MetalTextureStorage>(handle.data());
      storage->planes[0] = tex;
      storage->plane_count = 1;
      storage->native_texture = (__bridge const void*)storage->planes[0];
      storage->completion_fence = 0;
      storage->width = desc.width;
      storage->height = desc.height;
      storage->format = hal::PixelFormat::rgba8;
      storage->kind = hal::TextureKind::native_texture;
      if (desc.color_mode == hal::StaticTextureColorMode::data) {
        storage->color = hal::ColorInfo{};
      } else {
        storage->color = desc.target_working_color;
        storage->color.range = hal::ColorRange::full;
        storage->color.bit_depth = hal::BitDepth::bit8;
        storage->color.alpha = hal::AlphaMode::straight;
      }
      return core::FrameRef(std::move(handle));
    }
  }

  core::Expected<core::FrameRef> builtin_texture(hal::BuiltinTextureKind kind) override {
    if (!ready_ || device_ == nil) {
      return core::ErrorCode::not_ready;
    }
    std::size_t idx = 0;
    std::array<std::uint8_t, 4> px{0, 0, 0, 255};
    switch (kind) {
      case hal::BuiltinTextureKind::black:
        idx = 0;
        px = {0, 0, 0, 255};
        break;
      case hal::BuiltinTextureKind::white:
        idx = 1;
        px = {255, 255, 255, 255};
        break;
      case hal::BuiltinTextureKind::transparent:
        idx = 2;
        px = {0, 0, 0, 0};
        break;
      default:
        return core::ErrorCode::invalid_argument;
    }

    std::lock_guard<std::mutex> lock(builtin_mutex_);
    if (builtin_textures_[idx].valid()) {
      return builtin_textures_[idx];
    }

    hal::StaticTextureDesc desc;
    desc.rgba8_pixels = px;
    desc.width = 1;
    desc.height = 1;
    desc.color_mode = hal::StaticTextureColorMode::data;
    auto uploaded = upload_static_texture(desc);
    if (!uploaded) {
      return uploaded.error();
    }
    builtin_textures_[idx] = uploaded.value();
    return builtin_textures_[idx];
  }

  core::Task<core::Expected<hal::RenderResult>> render(const hal::CustomShaderRequest& request,
                                                       const core::VideoToken& token) override {
    co_await core::schedule_on(context_.executor());

    if (!ready_ || !context_.valid() || device_ == nil) {
      co_return core::ErrorCode::not_ready;
    }
    if (token.cancelled()) {
      co_return core::ErrorCode::cancelled;
    }

    const hal::TextureDescriptor out_desc = request.output;
    if (out_desc.width == 0 || out_desc.height == 0 || out_desc.width > kMaxTextureSize ||
        out_desc.height > kMaxTextureSize) {
      co_return core::ErrorCode::invalid_argument;
    }
    if (custom_output_mtl_format(out_desc.format) == MTLPixelFormatInvalid) {
      co_return core::ErrorCode::unsupported_format;
    }
    if (out_desc.kind != hal::TextureKind::native_texture &&
        out_desc.kind != hal::TextureKind::cpu_buffer) {
      co_return core::ErrorCode::unsupported_format;
    }
    if (out_desc.kind == hal::TextureKind::cpu_buffer &&
        out_desc.format == hal::PixelFormat::rgba16f) {
      co_return core::ErrorCode::unsupported_format;
    }
    if (request.output_color.hdr()) {
      co_return core::ErrorCode::unsupported_format;
    }

    ProgramEntry program;
    {
      std::lock_guard<std::mutex> lock(programs_mutex_);
      const auto it = programs_.find(request.program);
      if (it == programs_.end() || it->second.pso == nil) {
        co_return core::ErrorCode::invalid_argument;
      }
      program = it->second;
    }
    if (program.output_format != out_desc.format) {
      co_return core::ErrorCode::unsupported_format;
    }
    if (program.ubo_size_bytes > 0 && request.uniform_bytes.size() < program.ubo_size_bytes) {
      co_return core::ErrorCode::invalid_argument;
    }

    // 在申请目标纹理与编码前强制执行 1:1 纹理槽位校验（与 Vulkan 后端严格对齐）。
    if (request.textures.size() != program.texture_binding_count) {
      co_return core::ErrorCode::invalid_argument;
    }
    std::uint32_t bound_mask = 0U;
    for (const hal::ShaderTextureBinding& b : request.textures) {
      if (b.binding >= kMaxFragmentSamplerIndex) {
        co_return core::ErrorCode::invalid_argument;
      }
      const std::uint32_t bit = 1U << b.binding;
      if ((program.expected_texture_mask & bit) == 0U || (bound_mask & bit) != 0U) {
        co_return core::ErrorCode::invalid_argument;
      }
      bound_mask |= bit;
      if (!b.texture.valid() || MetalGpuContext::plane_texture(b.texture, 0) == nullptr) {
        co_return core::ErrorCode::invalid_argument;
      }
    }
    if (bound_mask != program.expected_texture_mask) {
      co_return core::ErrorCode::invalid_argument;
    }

    const auto started = std::chrono::steady_clock::now();
    core::BufferHandle out_handle = context_.texture_pool(out_desc).acquire();
    if (!out_handle.valid()) {
      co_return core::ErrorCode::render_failed;
    }
    auto* out_gpu = out_handle.as<hal::GpuTexture>();
    out_gpu->color = request.output_color;
    out_gpu->color.alpha = hal::AlphaMode::premultiplied;
    if (out_desc.format == hal::PixelFormat::rgba16f) {
      out_gpu->color.bit_depth = hal::BitDepth::float16;
      if (out_gpu->color.transfer == hal::TransferFunction::unspecified) {
        out_gpu->color.transfer = hal::TransferFunction::linear;
      }
    }
    out_gpu->completion_fence = 0;

    core::FrameRef out_frame(std::move(out_handle));
    const bool async =
        context_.timeline_available() && out_desc.kind != hal::TextureKind::cpu_buffer;
    std::uint64_t seq = 0;
    auto done = std::make_shared<core::CallbackAwaiter>(&context_.executor());
    bool committed = false;

    @autoreleasepool {
      id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)context_.native_command_queue();
      id<MTLTexture> dst_tex =
          (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(out_frame, 0);
      if (queue == nil || dst_tex == nil) {
        co_return core::ErrorCode::render_failed;
      }

      id<MTLCommandBuffer> cmd = [queue commandBuffer];
      if (cmd == nil) {
        co_return core::ErrorCode::render_failed;
      }

      MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
      rpd.colorAttachments[0].texture = dst_tex;
      rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
      rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 0.0);
      rpd.colorAttachments[0].storeAction = MTLStoreActionStore;

      id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rpd];
      if (enc == nil) {
        co_return core::ErrorCode::render_failed;
      }

      const MTLViewport vp{0.0,
                           0.0,
                           static_cast<double>(out_desc.width),
                           static_cast<double>(out_desc.height),
                           0.0,
                           1.0};
      [enc setViewport:vp];
      [enc setRenderPipelineState:program.pso];

      if (program.ubo_size_bytes > 0U) {
        const std::size_t ubo_len = static_cast<std::size_t>(program.ubo_size_bytes);
        if (ubo_len <= kMaxInlineFragmentBytes) {
          [enc setFragmentBytes:request.uniform_bytes.data()
                         length:ubo_len
                        atIndex:program.ubo_binding];
        } else {
          id<MTLBuffer> ubo_buf =
              [device_ newBufferWithBytes:request.uniform_bytes.data()
                                   length:ubo_len
                                  options:MTLResourceStorageModeShared];
          if (ubo_buf == nil) {
            [enc endEncoding];
            co_return core::ErrorCode::render_failed;
          }
          [enc setFragmentBuffer:ubo_buf offset:0 atIndex:program.ubo_binding];
        }
      }

      // 严格遵守 --msl-decoration-binding 1:1 槽位契约：texture(k) 与 sampler(k) 同下标绑定。
      for (const hal::ShaderTextureBinding& b : request.textures) {
        id<MTLTexture> tex = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(b.texture, 0);
        id<MTLSamplerState> sampler =
            samplers_[filter_index(b.filter)][address_index(b.address)];
        [enc setFragmentTexture:tex atIndex:b.binding];
        [enc setFragmentSamplerState:sampler atIndex:b.binding];
      }

      [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
      [enc endEncoding];

      // 持有全部输入纹理与输出帧直到 GPU 完成，防止纹理池提前复用。
      auto held = std::make_shared<std::vector<core::FrameRef>>();
      held->reserve(request.textures.size() + 1U);
      for (const hal::ShaderTextureBinding& b : request.textures) {
        held->push_back(b.texture);
      }
      held->push_back(out_frame);
      auto completion_guard =
          std::make_shared<std::shared_ptr<void>>(context_.track_command_completion());
      [cmd addCompletedHandler:^(id<MTLCommandBuffer>) {
        held->clear();
        completion_guard->reset();
      }];

      if (async) {
        seq = context_.next_timeline_value();
        [cmd encodeSignalEvent:(__bridge id<MTLSharedEvent>)context_.native_shared_event()
                         value:seq];
      } else {
        [cmd addCompletedHandler:^(id<MTLCommandBuffer>) {
          done->complete();
        }];
      }
      [cmd commit];
      committed = true;
    }

    if (!committed) {
      co_return core::ErrorCode::render_failed;
    }
    if (async) {
      out_gpu->completion_fence = seq;
      out_frame.set_sync(core::FrameSync{seq});
    } else {
      co_await *done;
    }

    if (token.cancelled()) {
      co_return core::ErrorCode::cancelled;
    }

    if (out_desc.kind == hal::TextureKind::cpu_buffer) {
      if (!MetalGpuContext::readback_to_cpu(out_frame)) {
        co_return core::ErrorCode::render_failed;
      }
    }

    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - started);
    co_return hal::RenderResult{std::move(out_frame), seq, elapsed};
  }

 private:
  API_AVAILABLE(macos(11.0), ios(14.0))
  id<MTLRenderPipelineState> build_pso_with_binary_archive(MTLRenderPipelineDescriptor* pipe_desc,
                                                           std::string_view cache_key,
                                                           std::string_view entry_point,
                                                           hal::PixelFormat fmt) {
    std::error_code ec;
    const std::filesystem::path cache_dir =
        std::filesystem::temp_directory_path(ec) / "yacut_metal_shader_cache";
    if (ec) {
      return nil;
    }
    std::filesystem::create_directories(cache_dir, ec);
    if (ec) {
      return nil;
    }

    const std::string dev_name =
        device_.name != nil ? std::string(device_.name.UTF8String) : std::string("metal");
    const std::filesystem::path archive_path =
        cache_dir / binary_archive_filename(cache_key, entry_point, fmt, dev_name);
    NSURL* archive_url =
        [NSURL fileURLWithPath:[NSString stringWithUTF8String:archive_path.c_str()]];
    if (archive_url == nil) {
      return nil;
    }

    id<MTLBinaryArchive> archive = nil;
    bool loaded_from_disk = false;
    if (std::filesystem::exists(archive_path, ec) && !ec) {
      MTLBinaryArchiveDescriptor* adesc = [[MTLBinaryArchiveDescriptor alloc] init];
      adesc.url = archive_url;
      NSError* aerr = nil;
      archive = [device_ newBinaryArchiveWithDescriptor:adesc error:&aerr];
      if (archive != nil) {
        loaded_from_disk = true;
      }
    }
    if (archive == nil) {
      MTLBinaryArchiveDescriptor* adesc = [[MTLBinaryArchiveDescriptor alloc] init];
      adesc.url = nil;
      NSError* aerr = nil;
      archive = [device_ newBinaryArchiveWithDescriptor:adesc error:&aerr];
    }
    if (archive == nil) {
      return nil;
    }

    pipe_desc.binaryArchives = @[ archive ];
    NSError* perr = nil;
    id<MTLRenderPipelineState> pso =
        [device_ newRenderPipelineStateWithDescriptor:pipe_desc error:&perr];
    if (pso == nil) {
      pipe_desc.binaryArchives = nil;
      return nil;
    }

    if (!loaded_from_disk) {
      NSError* add_err = nil;
      if ([archive addRenderPipelineFunctionsWithDescriptor:pipe_desc error:&add_err]) {
        const auto pid = static_cast<unsigned long>(::getpid());
        const std::size_t tid_hash = std::hash<std::thread::id>{}(std::this_thread::get_id());
        const std::filesystem::path tmp_path = archive_path.string() + ".tmp." +
                                               std::to_string(pid) + "." +
                                               std::to_string(tid_hash);
        NSURL* tmp_url =
            [NSURL fileURLWithPath:[NSString stringWithUTF8String:tmp_path.c_str()]];
        NSError* ser_err = nil;
        if (tmp_url != nil && [archive serializeToURL:tmp_url error:&ser_err]) {
          std::error_code ren_ec;
          std::filesystem::rename(tmp_path, archive_path, ren_ec);
          if (ren_ec) {
            std::filesystem::remove(tmp_path, ren_ec);
          }
        } else {
          std::error_code rm_ec;
          std::filesystem::remove(tmp_path, rm_ec);
        }
      }
    }
    return pso;
  }

  MetalGpuContext& context_;
  id<MTLDevice> device_ = nil;
  bool ready_ = false;
  id<MTLLibrary> vertex_library_ = nil;
  id<MTLFunction> vertex_fn_ = nil;
  std::array<std::array<id<MTLSamplerState>, 3>, 2> samplers_{};
  core::FrameBufferPool static_tex_pool_;

  std::mutex programs_mutex_;
  hal::ShaderProgramHandle next_handle_ = 1;
  std::unordered_map<hal::ShaderProgramHandle, ProgramEntry> programs_;
  std::unordered_map<ProgramCacheKey, hal::ShaderProgramHandle, ProgramCacheKeyHash> key_to_handle_;

  std::mutex builtin_mutex_;
  std::array<core::FrameRef, 3> builtin_textures_;
};

}  // namespace

std::unique_ptr<hal::ICustomShaderRenderer> create_metal_custom_shader_renderer(
    MetalGpuContext& context, id<MTLDevice> device) {
  auto renderer = std::make_unique<MetalCustomShaderRenderer>(context, device);
  if (!renderer->ready()) {
    return nullptr;
  }
  return renderer;
}

}  // namespace yacut::platform::apple
