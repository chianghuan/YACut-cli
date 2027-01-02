// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/apple/metal_gpu_context.hpp"
#include "yacut/core/color_math.hpp"
#include "yacut/platform/apple/metal_color_convert_shaders.hpp"

#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <utility>
#include <vector>

#include "yacut/core/cube_lut.hpp"
#include "yacut/core/executor/thread_pool_executor.hpp"
#include "yacut/core/pixel_pack_utils.hpp"
#include "yacut/platform/apple/cv_color_utils.hpp"
#include "yacut/platform/apple/cv_pixel_buffer_box.hpp"
#include "yacut/platform/apple/metal_texture_storage.hpp"

namespace yacut::platform::apple {
namespace {

MTLPixelFormat mtl_pixel_format_for_single_plane(hal::PixelFormat fmt) noexcept {
  switch (fmt) {
    case hal::PixelFormat::rgba8:
      return MTLPixelFormatRGBA8Unorm;
    case hal::PixelFormat::bgra8:
      return MTLPixelFormatBGRA8Unorm;
    case hal::PixelFormat::rgba16f:
      return MTLPixelFormatRGBA16Float;
    case hal::PixelFormat::rgb10a2:
      return MTLPixelFormatRGB10A2Unorm;
    default:
      return MTLPixelFormatInvalid;
  }
}

id<MTLTexture> make_2d_texture(id<MTLDevice> device, MTLPixelFormat fmt, std::uint32_t width,
                               std::uint32_t height, MTLTextureUsage usage,
                               MTLStorageMode storage_mode) {
  MTLTextureDescriptor* desc =
      [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                         width:width
                                                        height:height
                                                     mipmapped:NO];
  desc.storageMode = storage_mode;
  desc.usage = usage;
  return [device newTextureWithDescriptor:desc];
}

using core::chroma_dimensions;
using core::is_10bit_yuv;
using core::is_2plane_yuv;
using core::is_3plane_yuv;
using core::is_4plane_yuva;
using core::is_planar_yuv_format;

std::uint16_t rb_f32_to_f16(float value) noexcept {
  std::uint32_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  const std::uint32_t sign = (bits >> 16U) & 0x8000U;
  const std::int32_t exp = static_cast<std::int32_t>((bits >> 23U) & 0xFFU) - 127 + 15;
  const std::uint32_t mant = bits & 0x007FFFFFU;
  if (exp <= 0) {
    if (exp < -10) {
      return static_cast<std::uint16_t>(sign);
    }
    const std::uint32_t m = (mant | 0x00800000U) >> static_cast<std::uint32_t>(1 - exp);
    return static_cast<std::uint16_t>(sign | ((m + 0x00001000U) >> 13U));
  }
  if (exp >= 31) {
    return static_cast<std::uint16_t>(sign | 0x7BFFU);
  }
  return static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(exp) << 10U) |
                                    ((mant + 0x00001000U) >> 13U));
}

// 须与 metal_color_convert_shaders.hpp 中的 ReadbackUniforms 字节布局严格一致（readback 与零拷贝导出共用）。
struct ReadbackUniformsCpu {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint32_t src_transfer = 0;
  std::uint32_t dst_transfer = 1;
  std::uint32_t dst_bgra = 1;
  std::uint32_t apply_gamut = 0;
  float y_offset = 16.0F / 255.0F;
  float y_scale = 219.0F / 255.0F;
  float uv_offset = 128.0F / 255.0F;
  float uv_scale = 224.0F / 255.0F;
  float kr = 0.2126F;
  float kg = 0.7152F;
  float kb = 0.0722F;
  std::uint32_t unpremultiply = 0;
  float lut_size = 0.0F;
  std::uint32_t lut_shaper = 0;
  float gamut_row0[4] = {1.0F, 0.0F, 0.0F, 0.0F};
  float gamut_row1[4] = {0.0F, 1.0F, 0.0F, 0.0F};
  float gamut_row2[4] = {0.0F, 0.0F, 1.0F, 0.0F};
  float lut_domain_min[4] = {0.0F, 0.0F, 0.0F, 0.0F};
  float lut_domain_inv_span[4] = {1.0F, 1.0F, 1.0F, 0.0F};
  std::uint32_t sub_enabled = 0;
  std::uint32_t sub_pad0 = 0;
  std::uint32_t sub_pad1 = 0;
  std::uint32_t sub_pad2 = 0;
  float sub_rect_px[4] = {0.0F, 0.0F, 0.0F, 0.0F};
  float sub_gamut_row0[4] = {1.0F, 0.0F, 0.0F, 203.0F};
  float sub_gamut_row1[4] = {0.0F, 1.0F, 0.0F, 0.0F};
  float sub_gamut_row2[4] = {0.0F, 0.0F, 1.0F, 0.0F};
};
static_assert(sizeof(ReadbackUniformsCpu) == 224);

ReadbackUniformsCpu build_readback_uniforms(
    const MetalTextureStorage& storage, hal::PixelFormat dst_fmt, const hal::ColorInfo& out_color,
    bool unpremultiply_alpha = false, const core::BakedColorLut3D* color_lut = nullptr,
    const hal::SubtitleOverlayDesc* sub = nullptr) noexcept {
  ReadbackUniformsCpu u{};
  u.width = storage.width;
  u.height = storage.height;
  u.src_transfer =
      (storage.format == hal::PixelFormat::rgba16f &&
       (storage.color.transfer == hal::TransferFunction::linear ||
        storage.color.transfer == hal::TransferFunction::unspecified))
          ? core::color_math::kTransferLinear
          : core::color_math::transfer_code(storage.color.transfer);
  u.dst_transfer = core::color_math::transfer_code(
      out_color.transfer == hal::TransferFunction::unspecified ? hal::TransferFunction::sdr
                                                               : out_color.transfer);
  u.dst_bgra = (dst_fmt == hal::PixelFormat::bgra8) ? 1U : 0U;
  u.unpremultiply =
      (unpremultiply_alpha && storage.color.alpha == hal::AlphaMode::premultiplied) ? 1U : 0U;
  if (color_lut != nullptr && color_lut->valid()) {
    u.lut_size = static_cast<float>(color_lut->edge_size);
    u.lut_shaper = (color_lut->shaper == core::ColorShaperMode::acescct) ? 1U : 0U;
    for (std::size_t i = 0; i < 3U; ++i) {
      u.lut_domain_min[i] = color_lut->domain_min[i];
      const float span = std::max(color_lut->domain_max[i] - color_lut->domain_min[i], 1e-6F);
      u.lut_domain_inv_span[i] = 1.0F / span;
    }
  }

  const hal::ColorPrimaries sp = core::color_math::effective_primaries(storage.color.primaries);
  const hal::ColorPrimaries dp = core::color_math::effective_primaries(out_color.primaries);
  if (sp != dp) {
    const core::color_math::Mat3 gm = core::color_math::gamut_matrix(sp, dp);
    u.apply_gamut = 1U;
    for (int j = 0; j < 3; ++j) {
      u.gamut_row0[j] = gm.m[0][j];
      u.gamut_row1[j] = gm.m[1][j];
      u.gamut_row2[j] = gm.m[2][j];
    }
  }

  const hal::MatrixCoefficients out_mat =
      (out_color.matrix == hal::MatrixCoefficients::identity ||
       out_color.matrix == hal::MatrixCoefficients::unspecified)
          ? (dp == hal::ColorPrimaries::bt2020 ? hal::MatrixCoefficients::bt2020_ncl
                                               : hal::MatrixCoefficients::bt709)
          : out_color.matrix;
  const hal::ColorRange out_range = out_color.range == hal::ColorRange::unspecified
                                        ? hal::ColorRange::limited
                                        : out_color.range;
  const bool is_10bit_dst =
      (dst_fmt == hal::PixelFormat::p010 || dst_fmt == hal::PixelFormat::p210);
  const core::color_math::RgbToYuvCoeffs r2y =
      core::color_math::rgb_to_yuv_coeffs(out_mat, out_range, is_10bit_dst);
  u.y_offset = r2y.y_offset;
  u.y_scale = r2y.y_scale;
  u.uv_offset = r2y.uv_offset;
  u.uv_scale = r2y.uv_scale;
  u.kr = r2y.kr;
  u.kg = r2y.kg;
  u.kb = r2y.kb;
  if (sub != nullptr && sub->valid()) {
    const std::uint32_t dst_w = sub->effective_dst_width();
    const std::uint32_t dst_h = sub->effective_dst_height();
    if (dst_w > 0 && dst_h > 0) {
      u.sub_enabled = 1U;
      u.sub_rect_px[0] = static_cast<float>(sub->dst_x);
      u.sub_rect_px[1] = static_cast<float>(sub->dst_y);
      u.sub_rect_px[2] = static_cast<float>(dst_w);
      u.sub_rect_px[3] = static_cast<float>(dst_h);
      const hal::ColorPrimaries sub_dst_prim =
          (u.dst_transfer == core::color_math::kTransferPq ||
           u.dst_transfer == core::color_math::kTransferHlg)
              ? hal::ColorPrimaries::bt2020
              : dp;
      const core::color_math::Mat3 sm =
          core::color_math::gamut_matrix(hal::ColorPrimaries::bt709, sub_dst_prim);
      for (int j = 0; j < 3; ++j) {
        u.sub_gamut_row0[j] = sm.m[0][j];
        u.sub_gamut_row1[j] = sm.m[1][j];
        u.sub_gamut_row2[j] = sm.m[2][j];
      }
      u.sub_gamut_row0[3] = sub->reference_white_nits;
    }
  }
  return u;
}

core::BufferTraits pool_texture_traits(id<MTLDevice> device,
                                       const hal::TextureDescriptor& descriptor,
                                       bool force_shared) {
  core::BufferTraits traits;
  traits.create = [device, descriptor, force_shared]() -> void* {
    @autoreleasepool {
      auto* storage = new MetalTextureStorage{};
      storage->completion_fence = 0;
      storage->width = descriptor.width;
      storage->height = descriptor.height;
      storage->format = descriptor.format;
      storage->kind = descriptor.kind;

      const bool is_yuv = is_planar_yuv_format(descriptor.format);
      const MTLTextureUsage usage =
          is_yuv ? MTLTextureUsageShaderRead
                 : (MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
      // 纯 GPU 中间渲染纹理走 MTLStorageModePrivate，降低 TBDR 内存与带宽开销；
      // cpu_buffer 输出及 CPU replaceRegion 上传池使用 MTLStorageModeShared。
      const MTLStorageMode storage_mode =
          (force_shared || descriptor.kind == hal::TextureKind::cpu_buffer || is_yuv)
              ? MTLStorageModeShared
              : MTLStorageModePrivate;

      const MTLPixelFormat r_fmt =
          is_10bit_yuv(descriptor.format) ? MTLPixelFormatR16Unorm : MTLPixelFormatR8Unorm;
      const MTLPixelFormat rg_fmt =
          is_10bit_yuv(descriptor.format) ? MTLPixelFormatRG16Unorm : MTLPixelFormatRG8Unorm;
      if (is_2plane_yuv(descriptor.format)) {
        const std::uint32_t cw = (descriptor.width + 1U) / 2U;
        const std::uint32_t ch = (descriptor.height + 1U) / 2U;
        storage->planes[0] =
            make_2d_texture(device, r_fmt, descriptor.width, descriptor.height, usage, storage_mode);
        storage->planes[1] = make_2d_texture(device, rg_fmt, cw, ch, usage, storage_mode);
        storage->plane_count = 2;
      } else if (is_3plane_yuv(descriptor.format)) {
        std::uint32_t cw = 0;
        std::uint32_t ch = 0;
        chroma_dimensions(descriptor.format, descriptor.width, descriptor.height, cw, ch);
        storage->planes[0] =
            make_2d_texture(device, r_fmt, descriptor.width, descriptor.height, usage, storage_mode);
        storage->planes[1] = make_2d_texture(device, r_fmt, cw, ch, usage, storage_mode);
        storage->planes[2] = make_2d_texture(device, r_fmt, cw, ch, usage, storage_mode);
        storage->plane_count = 3;
      } else if (is_4plane_yuva(descriptor.format)) {
        std::uint32_t cw = 0;
        std::uint32_t ch = 0;
        chroma_dimensions(descriptor.format, descriptor.width, descriptor.height, cw, ch);
        storage->planes[0] =
            make_2d_texture(device, r_fmt, descriptor.width, descriptor.height, usage, storage_mode);
        storage->planes[1] = make_2d_texture(device, r_fmt, cw, ch, usage, storage_mode);
        storage->planes[2] = make_2d_texture(device, r_fmt, cw, ch, usage, storage_mode);
        storage->planes[3] =
            make_2d_texture(device, r_fmt, descriptor.width, descriptor.height, usage, storage_mode);
        storage->plane_count = 4;
      } else {
        const MTLPixelFormat mtl_fmt = mtl_pixel_format_for_single_plane(descriptor.format);
        if (mtl_fmt != MTLPixelFormatInvalid) {
          storage->planes[0] = make_2d_texture(device, mtl_fmt, descriptor.width, descriptor.height,
                                               usage, storage_mode);
          storage->plane_count = 1;
        }
      }

      if (descriptor.kind == hal::TextureKind::cpu_buffer) {
        storage->cpu_pixels.resize(
            static_cast<std::size_t>(descriptor.width) * descriptor.height * 4U, 0);
        storage->native_texture = storage->cpu_pixels.data();
      } else {
        storage->native_texture = (__bridge const void*)storage->planes[0];
      }
      return hal::to_texture_payload(storage);
    }
  };
  traits.destroy = [](void* payload) {
    @autoreleasepool {
      delete hal::texture_storage_cast<MetalTextureStorage>(payload);
    }
  };
  traits.reset = [](void* payload) {
    @autoreleasepool {
      auto* storage = hal::texture_storage_cast<MetalTextureStorage>(payload);
      storage->release_cv_textures();
      storage->owner.reset();
    }
  };
  traits.payload_size = 0;
  return traits;
}

core::BufferTraits imported_cv_traits() {
  core::BufferTraits traits;
  traits.create = []() -> void* { return hal::to_texture_payload(new MetalTextureStorage{}); };
  traits.destroy = [](void* payload) {
    @autoreleasepool {
      delete hal::texture_storage_cast<MetalTextureStorage>(payload);
    }
  };
  traits.reset = [](void* payload) {
    @autoreleasepool {
      auto* storage = hal::texture_storage_cast<MetalTextureStorage>(payload);
      storage->release_cv_textures();
      for (std::size_t i = 0; i < storage->planes.size(); ++i) {
        storage->planes[i] = nil;
      }
      storage->plane_count = 0;
      storage->native_texture = nullptr;
      storage->owner.reset();
    }
  };
  traits.payload_size = 0;
  return traits;
}

id<MTLDevice> shared_metal_device() noexcept {
  static id<MTLDevice> device = MTLCreateSystemDefaultDevice();
  return device;
}

}  // namespace

struct MetalGpuContext::Impl {
  static constexpr std::size_t kMaxTexturePools = 64U;

  struct PoolEntry {
    hal::TextureDescriptor descriptor;
    std::unique_ptr<core::FrameBufferPool> pool;
    std::uint64_t last_used_seq = 0;
  };

  Impl() : gpu_pool(1, "yacut-metal-gpu"), strand(gpu_pool) {
    @autoreleasepool {
      device = shared_metal_device();
      if (device != nil) {
        command_queue = [device newCommandQueue];
        if ([device respondsToSelector:@selector(newSharedEvent)]) {
          shared_event = [device newSharedEvent];
        }
        if (command_queue != nil) {
          // 默认 1s 过期时间会导致高频 Scrub 突发期间 CVMetalTextureCache 滞留数百 MB 的
          // 历史 IOSurface Metal 纹理包装；设为 10ms 配合周期性 Flush 可及时回收已归零的映射，
          // 同时不影响仍在途或刚完成帧的短窗口复用。
          NSDictionary* cache_attrs = @{
            (__bridge NSString*)kCVMetalTextureCacheMaximumTextureAgeKey : @(0.01)
          };
          CVMetalTextureCacheCreate(kCFAllocatorDefault, (__bridge CFDictionaryRef)cache_attrs,
                                    device, nullptr, &cv_cache);
        }
      }
    }
  }

  struct CompletionTracker {
    std::mutex mutex;
    std::condition_variable cv;
    std::size_t in_flight = 0;
  };

  ~Impl() {
    // 严格先停并排空 gpu_pool 工作线程，再等待所有在途 GPU/CPU 回调归零并释放 Metal 对象。
    gpu_pool.stop();
    clear_pools();
    @autoreleasepool {
      if (cv_cache != nullptr) {
        CVMetalTextureCacheFlush(cv_cache, 0);
        CFRelease(cv_cache);
        cv_cache = nullptr;
      }
      pso_export_p210_tex = nil;
      pso_export_p010_tex = nil;
      pso_export_nv12_tex = nil;
      pso_readback_p010 = nil;
      pso_readback_nv12 = nil;
      pso_readback_u8 = nil;
      readback_lut_cache.clear();
      dummy_readback_lut_3d = nil;
      dummy_sub_tex = nil;
      sub_upload_tex = nil;
      sub_upload_gen = 0;
      readback_lut_sampler = nil;
      rb_primary_buf = nil;
      rb_primary_cap = 0;
      rb_uv_buf = nil;
      rb_uv_cap = 0;
      readback_library = nil;
      shared_event = nil;
      command_queue = nil;
      device = nil;
    }
  }

  bool wait_completions_drained(
      std::chrono::milliseconds timeout = std::chrono::milliseconds(5000)) const noexcept {
    if (!completion_tracker) {
      return true;
    }
    std::unique_lock<std::mutex> lock(completion_tracker->mutex);
    return completion_tracker->cv.wait_for(
        lock, timeout, [this] { return completion_tracker->in_flight == 0; });
  }

  bool wait_timeline(std::uint64_t seq) const noexcept {
    if (seq == 0 || shared_event == nil) {
      return true;
    }
    @autoreleasepool {
      id<MTLSharedEvent> event = shared_event;
      // 分片等待：单次超时不代表失败，同时避免设备异常时永久挂死呈现或析构线程。
      for (int attempt = 0; attempt < 50; ++attempt) {
        if ([event waitUntilSignaledValue:seq timeoutMS:100]) {
          return true;
        }
      }
    }
    return false;
  }

  void flush_active_batch() noexcept {
    std::lock_guard<std::mutex> lock(batch_hook_mutex);
    if (batch_flush_hook) {
      try {
        batch_flush_hook();
      } catch (...) {
      }
    }
  }

  void set_batch_flush_hook(std::function<void()> hook) {
    std::lock_guard<std::mutex> lock(batch_hook_mutex);
    batch_flush_hook = std::move(hook);
  }

  void clear_batch_flush_hook() noexcept {
    std::lock_guard<std::mutex> lock(batch_hook_mutex);
    batch_flush_hook = nullptr;
  }

  void clear_pools() noexcept {
    // 释放纹理池与刷新 CVMetalTextureCache 前，先提交未刷新的命令批次并等 GPU timeline 到达，
    // 再等全部 CPU 侧 addCompletedHandler（含渲染与 CAMetalLayer 上屏）释放完持有的 FrameRef。
    flush_active_batch();
    static_cast<void>(wait_timeline(timeline_value.load(std::memory_order_acquire)));
    static_cast<void>(wait_completions_drained());
    std::lock_guard<std::mutex> lock(pools_mutex);
    pools.clear();
    upload_pools.clear();
    export_cv_pools.clear();
    imported_cv_pool.reset();
    if (cv_cache != nullptr) {
      std::lock_guard<std::mutex> cv_lock(cv_cache_mutex);
      @autoreleasepool {
        CVMetalTextureCacheFlush(cv_cache, 0);
      }
      cv_cache_ops = 0;
    }
    std::lock_guard<std::mutex> rlock(readback_mutex);
    @autoreleasepool {
      rb_primary_buf = nil;
      rb_primary_cap = 0;
      rb_uv_buf = nil;
      rb_uv_cap = 0;
      readback_lut_cache.clear();
      sub_upload_tex = nil;
      sub_upload_gen = 0;
    }
  }

  void trim_caches() noexcept {
    flush_active_batch();
    // 非阻塞裁剪：仅销毁各池空闲链表中的保留纹理，绝不销毁 FrameBufferPool 实例本身，
    // 也不影响正在途（live_count > 0）的 GPU/CPU 帧引用。
    {
      std::lock_guard<std::mutex> lock(pools_mutex);
      @autoreleasepool {
        for (PoolEntry& entry : pools) {
          if (entry.pool) {
            entry.pool->clear_retained();
          }
        }
        for (PoolEntry& entry : upload_pools) {
          if (entry.pool) {
            entry.pool->clear_retained();
          }
        }
        for (ExportCvPoolEntry& entry : export_cv_pools) {
          if (entry.pool) {
            entry.pool->clear_retained();
          }
        }
        if (imported_cv_pool) {
          imported_cv_pool->clear_retained();
        }
      }
    }
    if (cv_cache != nullptr) {
      std::lock_guard<std::mutex> cv_lock(cv_cache_mutex);
      @autoreleasepool {
        CVMetalTextureCacheFlush(cv_cache, 0);
      }
      cv_cache_ops = 0;
    }
    {
      std::lock_guard<std::mutex> rlock(readback_mutex);
      @autoreleasepool {
        rb_primary_buf = nil;
        rb_primary_cap = 0;
        rb_uv_buf = nil;
        rb_uv_cap = 0;
        readback_lut_cache.clear();
        sub_upload_tex = nil;
        sub_upload_gen = 0;
      }
    }
  }

  void trim_lru_pools_locked() {
    if (pools.size() <= kMaxTexturePools) {
      return;
    }
    // 找出第 kMaxTexturePools 个最新访问序号阈值，释放更旧空闲池的保留纹理；
    // 绝不销毁 FrameBufferPool 对象本身，确保外部持有的 FrameBufferPool& 引用 100% 生命周期安全。
    std::vector<std::uint64_t> seqs;
    seqs.reserve(pools.size());
    for (const PoolEntry& entry : pools) {
      seqs.push_back(entry.last_used_seq);
    }
    const auto nth = seqs.begin() + static_cast<std::ptrdiff_t>(pools.size() - kMaxTexturePools);
    std::nth_element(seqs.begin(), nth, seqs.end());
    const std::uint64_t cutoff = *nth;
    for (PoolEntry& entry : pools) {
      if (entry.last_used_seq < cutoff && entry.pool && entry.pool->retained_count() > 0U) {
        entry.pool->clear_retained();
      }
    }
  }

  core::FrameBufferPool& texture_pool(const hal::TextureDescriptor& descriptor) {
    std::lock_guard<std::mutex> lock(pools_mutex);
    const std::uint64_t seq = ++pool_access_seq;
    for (PoolEntry& entry : pools) {
      if (entry.descriptor == descriptor) {
        entry.last_used_seq = seq;
        return *entry.pool;
      }
    }
    pools.push_back(PoolEntry{descriptor,
                              std::make_unique<core::FrameBufferPool>(
                                  pool_texture_traits(device, descriptor, false), 16),
                              seq});
    trim_lru_pools_locked();
    return *pools.back().pool;
  }

  core::FrameBufferPool& upload_pool(const hal::TextureDescriptor& descriptor) {
    std::lock_guard<std::mutex> lock(pools_mutex);
    for (PoolEntry& entry : upload_pools) {
      if (entry.descriptor == descriptor) {
        return *entry.pool;
      }
    }
    upload_pools.push_back(PoolEntry{
        descriptor,
        std::make_unique<core::FrameBufferPool>(pool_texture_traits(device, descriptor, true), 16),
        0});
    return *upload_pools.back().pool;
  }

  enum class ReadbackKernel : std::uint8_t {
    readback_u8,
    readback_nv12,
    readback_p010,
    export_nv12_tex,
    export_p010_tex,
    export_p210_tex,
  };

  bool ensure_readback_common_locked() noexcept {
    if (readback_library != nil && readback_lut_sampler != nil && dummy_readback_lut_3d != nil &&
        dummy_sub_tex != nil) {
      return true;
    }
    if (device == nil) {
      return false;
    }
    @autoreleasepool {
      if (readback_library == nil) {
        NSError* err = nil;
        MTLCompileOptions* opts = [[MTLCompileOptions alloc] init];
        NSString* src = [NSString stringWithUTF8String:kMetalReadbackShaderSource];
        readback_library = [device newLibraryWithSource:src options:opts error:&err];
        if (readback_library == nil) {
          return false;
        }
      }

      if (readback_lut_sampler == nil) {
        MTLSamplerDescriptor* sdesc = [[MTLSamplerDescriptor alloc] init];
        sdesc.minFilter = MTLSamplerMinMagFilterLinear;
        sdesc.magFilter = MTLSamplerMinMagFilterLinear;
        sdesc.sAddressMode = MTLSamplerAddressModeClampToEdge;
        sdesc.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sdesc.rAddressMode = MTLSamplerAddressModeClampToEdge;
        readback_lut_sampler = [device newSamplerStateWithDescriptor:sdesc];
      }
      if (dummy_readback_lut_3d == nil) {
        MTLTextureDescriptor* ddesc = [[MTLTextureDescriptor alloc] init];
        ddesc.textureType = MTLTextureType3D;
        ddesc.pixelFormat = MTLPixelFormatRGBA16Float;
        ddesc.width = 1;
        ddesc.height = 1;
        ddesc.depth = 1;
        ddesc.usage = MTLTextureUsageShaderRead;
        ddesc.storageMode = MTLStorageModeShared;
        dummy_readback_lut_3d = [device newTextureWithDescriptor:ddesc];
        if (dummy_readback_lut_3d != nil) {
          const std::uint16_t zero[4] = {0, 0, 0, rb_f32_to_f16(1.0F)};
          [dummy_readback_lut_3d replaceRegion:MTLRegionMake3D(0, 0, 0, 1, 1, 1)
                                   mipmapLevel:0
                                         slice:0
                                     withBytes:zero
                                   bytesPerRow:8
                                 bytesPerImage:8];
        }
      }

      if (dummy_sub_tex == nil) {
        MTLTextureDescriptor* sdesc2d =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                               width:1
                                                              height:1
                                                           mipmapped:NO];
        sdesc2d.usage = MTLTextureUsageShaderRead;
        sdesc2d.storageMode = MTLStorageModeShared;
        dummy_sub_tex = [device newTextureWithDescriptor:sdesc2d];
        if (dummy_sub_tex != nil) {
          const std::uint8_t zero_sub[4] = {0, 0, 0, 0};
          [dummy_sub_tex replaceRegion:MTLRegionMake2D(0, 0, 1, 1)
                           mipmapLevel:0
                             withBytes:zero_sub
                           bytesPerRow:4];
        }
      }

      return readback_library != nil && readback_lut_sampler != nil &&
             dummy_readback_lut_3d != nil && dummy_sub_tex != nil;
    }
  }

  // 按需编译单个 Compute PSO，避免首次回读或单格式导出时把全部 6 个内核一次性冷编译阻塞呈现线程。
  bool ensure_readback_kernel(ReadbackKernel kernel) noexcept {
    std::lock_guard<std::mutex> lock(pools_mutex);
    if (!ensure_readback_common_locked()) {
      return false;
    }
    auto compile_pso = [this](__strong id<MTLComputePipelineState>& slot,
                              NSString* fn_name) noexcept -> bool {
      if (slot != nil) {
        return true;
      }
      @autoreleasepool {
        id<MTLFunction> fn = [readback_library newFunctionWithName:fn_name];
        if (fn == nil) {
          return false;
        }
        NSError* err = nil;
        slot = [device newComputePipelineStateWithFunction:fn error:&err];
        return slot != nil;
      }
    };

    switch (kernel) {
      case ReadbackKernel::readback_u8:
        return compile_pso(pso_readback_u8, @"mf_readback_to_u8");
      case ReadbackKernel::readback_nv12:
        return compile_pso(pso_readback_nv12, @"mf_readback_to_nv12");
      case ReadbackKernel::readback_p010:
        return compile_pso(pso_readback_p010, @"mf_readback_to_p010");
      case ReadbackKernel::export_nv12_tex:
        return compile_pso(pso_export_nv12_tex, @"mf_export_to_nv12_tex");
      case ReadbackKernel::export_p010_tex:
        return compile_pso(pso_export_p010_tex, @"mf_export_to_p010_tex");
      case ReadbackKernel::export_p210_tex:
        return compile_pso(pso_export_p210_tex, @"mf_export_to_p210_tex");
    }
    return false;
  }

  id<MTLBuffer> ensure_shared_buffer_locked(__strong id<MTLBuffer>& buf, std::size_t& cap,
                                            std::size_t required_bytes) noexcept {
    if (buf != nil && cap >= required_bytes) {
      return buf;
    }
    const std::size_t alloc_bytes =
        std::max<std::size_t>(required_bytes, std::size_t{1024U} * std::size_t{1024U});
    id<MTLBuffer> next =
        [device newBufferWithLength:alloc_bytes options:MTLResourceStorageModeShared];
    if (next == nil) {
      return nil;
    }
    buf = next;
    cap = alloc_bytes;
    return buf;
  }

  id<MTLTexture> ensure_readback_lut_texture_locked(
      const core::BakedColorLut3D* lut) {
    if (lut == nullptr || !lut->valid() || device == nil) {
      return dummy_readback_lut_3d;
    }
    for (const ReadbackLutEntry& entry : readback_lut_cache) {
      if (entry.hash == lut->hash && entry.edge_size == lut->edge_size && entry.texture != nil) {
        return entry.texture;
      }
    }
    @autoreleasepool {
      MTLTextureDescriptor* desc = [[MTLTextureDescriptor alloc] init];
      desc.textureType = MTLTextureType3D;
      desc.pixelFormat = MTLPixelFormatRGBA16Float;
      desc.width = lut->edge_size;
      desc.height = lut->edge_size;
      desc.depth = lut->edge_size;
      desc.usage = MTLTextureUsageShaderRead;
      desc.storageMode = MTLStorageModeShared;
      id<MTLTexture> tex = [device newTextureWithDescriptor:desc];
      if (tex == nil) {
        return dummy_readback_lut_3d;
      }
      std::vector<std::uint16_t> half_data(lut->rgba.size());
      for (std::size_t i = 0; i < lut->rgba.size(); ++i) {
        half_data[i] = rb_f32_to_f16(lut->rgba[i]);
      }
      const std::size_t row_bytes = static_cast<std::size_t>(lut->edge_size) * 8U;
      const std::size_t img_bytes = row_bytes * lut->edge_size;
      [tex replaceRegion:MTLRegionMake3D(0, 0, 0, lut->edge_size, lut->edge_size, lut->edge_size)
             mipmapLevel:0
                   slice:0
               withBytes:half_data.data()
             bytesPerRow:row_bytes
           bytesPerImage:img_bytes];
      if (readback_lut_cache.size() >= 8U) {
        readback_lut_cache.erase(readback_lut_cache.begin());
      }
      readback_lut_cache.push_back(ReadbackLutEntry{lut->hash, lut->edge_size, tex});
      return tex;
    }
  }

  id<MTLTexture> resolve_readback_subtitle_locked(const hal::SubtitleOverlayDesc* sub) noexcept {
    if (sub == nullptr || !sub->valid() || device == nil) {
      return dummy_sub_tex;
    }
    const std::uint8_t* upload_ptr = nullptr;
    std::uint32_t upload_w = 0;
    std::uint32_t upload_h = 0;
    std::size_t upload_stride = 0;
    hal::PixelFormat upload_fmt = hal::PixelFormat::rgba8;
    if (sub->texture.valid()) {
      const auto* gtex = sub->texture.as<hal::GpuTexture>();
      if (gtex != nullptr && gtex->kind == hal::TextureKind::native_texture) {
        const auto* st = hal::texture_storage_cast<MetalTextureStorage>(sub->texture.payload());
        if (st != nullptr && st->plane_count > 0 && st->planes[0] != nil) {
          return st->planes[0];
        }
        return dummy_sub_tex;
      }
      if (gtex != nullptr && gtex->kind == hal::TextureKind::cpu_buffer &&
          gtex->native_texture != nullptr) {
        upload_ptr = static_cast<const std::uint8_t*>(gtex->native_texture);
        upload_w = gtex->width;
        upload_h = gtex->height;
        upload_stride = static_cast<std::size_t>(upload_w) * 4U;
        upload_fmt = gtex->format;
      }
    } else if (sub->cpu_pixels != nullptr) {
      upload_ptr = sub->cpu_pixels;
      upload_w = sub->src_width;
      upload_h = sub->src_height;
      upload_stride =
          sub->src_stride == 0 ? (static_cast<std::size_t>(upload_w) * 4U) : sub->src_stride;
      upload_fmt = sub->format;
    }
    if (upload_ptr == nullptr || upload_w == 0 || upload_h == 0) {
      return dummy_sub_tex;
    }
    const MTLPixelFormat mtl_fmt =
        (upload_fmt == hal::PixelFormat::bgra8) ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatRGBA8Unorm;
    if (sub->generation != 0 && sub_upload_gen == sub->generation && sub_upload_tex != nil &&
        sub_upload_tex.width == upload_w && sub_upload_tex.height == upload_h &&
        sub_upload_tex.pixelFormat == mtl_fmt) {
      return sub_upload_tex;
    }
    @autoreleasepool {
      if (sub_upload_tex == nil || sub_upload_tex.width != upload_w ||
          sub_upload_tex.height != upload_h || sub_upload_tex.pixelFormat != mtl_fmt) {
        MTLTextureDescriptor* tdesc =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:mtl_fmt
                                                               width:upload_w
                                                              height:upload_h
                                                           mipmapped:NO];
        tdesc.usage = MTLTextureUsageShaderRead;
        tdesc.storageMode = MTLStorageModeShared;
        sub_upload_tex = [device newTextureWithDescriptor:tdesc];
      }
      if (sub_upload_tex == nil) {
        return dummy_sub_tex;
      }
      [sub_upload_tex replaceRegion:MTLRegionMake2D(0, 0, upload_w, upload_h)
                        mipmapLevel:0
                          withBytes:upload_ptr
                        bytesPerRow:upload_stride];
      sub_upload_gen = sub->generation;
      return sub_upload_tex;
    }
  }

  struct ExportCvKey {
    hal::PixelFormat format = hal::PixelFormat::nv12;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    bool full_range = false;
    friend bool operator==(const ExportCvKey&, const ExportCvKey&) noexcept = default;
  };
  struct ExportCvPoolEntry {
    ExportCvKey key;
    std::unique_ptr<core::FrameBufferPool> pool;
  };

  core::FrameBufferPool& export_cv_pool(const ExportCvKey& key);

  core::ThreadPoolExecutor gpu_pool;
  core::SerialExecutor strand;
  id<MTLDevice> device = nil;
  id<MTLCommandQueue> command_queue = nil;
  id<MTLSharedEvent> shared_event = nil;
  // 提交序号在所有 GPU 提交点共享，必须单调且与 commit 顺序一致。
  std::atomic<std::uint64_t> timeline_value{0};
  std::shared_ptr<CompletionTracker> completion_tracker = std::make_shared<CompletionTracker>();
  // 锁层级：readback_mutex -> batch_hook_mutex -> MetalRenderer::Impl::batch_mutex -> pools_mutex。
  std::mutex batch_hook_mutex;
  std::function<void()> batch_flush_hook;
  CVMetalTextureCacheRef cv_cache = nullptr;
  // 串行化 CVMetalTextureCache 创建与周期性 Flush，防止高频 Scrub 时僵尸 IOSurface 纹理滞留堆积。
  std::mutex cv_cache_mutex;
  std::uint64_t cv_cache_ops = 0;
  // 保护 pools / upload_pools / export_cv_pools / imported_cv_pool 与 readback PSO 一次性初始化。
  std::mutex pools_mutex;
  std::vector<PoolEntry> pools;
  std::uint64_t pool_access_seq = 0;
  std::vector<PoolEntry> upload_pools;
  std::vector<ExportCvPoolEntry> export_cv_pools;
  std::unique_ptr<core::FrameBufferPool> imported_cv_pool;
  struct ReadbackLutEntry {
    std::uint64_t hash = 0;
    std::uint32_t edge_size = 0;
    id<MTLTexture> texture = nil;
  };

  id<MTLLibrary> readback_library = nil;
  id<MTLComputePipelineState> pso_readback_u8 = nil;
  id<MTLComputePipelineState> pso_readback_nv12 = nil;
  id<MTLComputePipelineState> pso_readback_p010 = nil;
  id<MTLComputePipelineState> pso_export_nv12_tex = nil;
  id<MTLComputePipelineState> pso_export_p010_tex = nil;
  id<MTLComputePipelineState> pso_export_p210_tex = nil;
  id<MTLSamplerState> readback_lut_sampler = nil;
  id<MTLTexture> dummy_readback_lut_3d = nil;
  id<MTLTexture> dummy_sub_tex = nil;

  // 保护持久复用的 Unified Memory 回读缓冲、ODT 3D LUT 与字幕上传纹理缓存，避免每帧分配。
  std::mutex readback_mutex;
  id<MTLBuffer> rb_primary_buf = nil;
  std::size_t rb_primary_cap = 0;
  id<MTLBuffer> rb_uv_buf = nil;
  std::size_t rb_uv_cap = 0;
  std::vector<ReadbackLutEntry> readback_lut_cache;
  id<MTLTexture> sub_upload_tex = nil;
  std::uint64_t sub_upload_gen = 0;
};

MetalGpuContext::MetalGpuContext() : impl_(std::make_unique<Impl>()) {}

MetalGpuContext::~MetalGpuContext() = default;

bool MetalGpuContext::valid() const noexcept {
  return impl_ != nullptr && impl_->device != nil && impl_->command_queue != nil;
}

core::SerialExecutor& MetalGpuContext::executor() noexcept { return impl_->strand; }

core::FrameBufferPool& MetalGpuContext::texture_pool(const hal::TextureDescriptor& descriptor) {
  return impl_->texture_pool(descriptor);
}

core::Expected<hal::ImportedTexture> MetalGpuContext::import_texture(
    const hal::ExternalTexture& external) {
  if (!valid()) {
    return core::ErrorCode::not_ready;
  }
  if (external.native_handle == nullptr || external.width == 0 || external.height == 0) {
    return core::ErrorCode::invalid_argument;
  }

  @autoreleasepool {
    // 路径 1：零拷贝导入 CVPixelBufferRef（VideoToolbox 8-bit NV12 / 10-bit P010 直通 Metal）。
    if (external.kind == hal::TextureKind::platform_buffer) {
      if (impl_->cv_cache == nullptr || !is_2plane_yuv(external.format)) {
        return core::ErrorCode::unsupported_format;
      }
      const auto* box = static_cast<const CvPixelBufferBox*>(external.native_handle);
      CVPixelBufferRef pixel_buffer = box != nullptr ? box->pixel_buffer : nullptr;
      if (pixel_buffer == nullptr || !CVPixelBufferIsPlanar(pixel_buffer) ||
          CVPixelBufferGetPlaneCount(pixel_buffer) < 2) {
        return core::ErrorCode::unsupported_format;
      }

      const std::size_t y_w = CVPixelBufferGetWidthOfPlane(pixel_buffer, 0);
      const std::size_t y_h = CVPixelBufferGetHeightOfPlane(pixel_buffer, 0);
      const std::size_t uv_w = CVPixelBufferGetWidthOfPlane(pixel_buffer, 1);
      const std::size_t uv_h = CVPixelBufferGetHeightOfPlane(pixel_buffer, 1);
      const bool is_p010 = (external.format == hal::PixelFormat::p010);
      const MTLPixelFormat y_mtl_fmt = is_p010 ? MTLPixelFormatR16Unorm : MTLPixelFormatR8Unorm;
      const MTLPixelFormat uv_mtl_fmt = is_p010 ? MTLPixelFormatRG16Unorm : MTLPixelFormatRG8Unorm;

      CVMetalTextureRef cv_y = nullptr;
      CVMetalTextureRef cv_uv = nullptr;
      {
        std::lock_guard<std::mutex> cv_lock(impl_->cv_cache_mutex);
        // 周期性刷新 CVMetalTextureCache，仅回收外部引用计数已归零的历史 IOSurface 映射，不影响在途帧。
        if ((++impl_->cv_cache_ops & 3U) == 0U) {
          CVMetalTextureCacheFlush(impl_->cv_cache, 0);
        }
        const CVReturn r0 = CVMetalTextureCacheCreateTextureFromImage(
            kCFAllocatorDefault, impl_->cv_cache, pixel_buffer, nullptr, y_mtl_fmt, y_w, y_h, 0,
            &cv_y);
        if (r0 != kCVReturnSuccess || cv_y == nullptr) {
          return core::ErrorCode::render_failed;
        }
        const CVReturn r1 = CVMetalTextureCacheCreateTextureFromImage(
            kCFAllocatorDefault, impl_->cv_cache, pixel_buffer, nullptr, uv_mtl_fmt, uv_w, uv_h, 1,
            &cv_uv);
        if (r1 != kCVReturnSuccess || cv_uv == nullptr) {
          CFRelease(cv_y);
          return core::ErrorCode::render_failed;
        }
      }

      core::BufferHandle handle;
      {
        std::lock_guard<std::mutex> lock(impl_->pools_mutex);
        if (!impl_->imported_cv_pool) {
          impl_->imported_cv_pool =
              std::make_unique<core::FrameBufferPool>(imported_cv_traits(), 32);
        }
        handle = impl_->imported_cv_pool->acquire();
      }
      if (!handle.valid()) {
        CFRelease(cv_y);
        CFRelease(cv_uv);
        return core::ErrorCode::render_failed;
      }

      auto* storage = hal::texture_storage_cast<MetalTextureStorage>(handle.data());
      storage->cv_textures[0] = cv_y;
      storage->cv_textures[1] = cv_uv;
      storage->planes[0] = CVMetalTextureGetTexture(cv_y);
      storage->planes[1] = CVMetalTextureGetTexture(cv_uv);
      storage->planes[2] = nil;
      storage->planes[3] = nil;
      storage->plane_count = 2;
      storage->owner = external.owner;
      storage->native_texture = (__bridge const void*)storage->planes[0];
      storage->completion_fence = 0;
      storage->width = static_cast<std::uint32_t>(y_w);
      storage->height = static_cast<std::uint32_t>(y_h);
      storage->format = external.format;
      storage->kind = hal::TextureKind::native_texture;
      storage->color = external.color;
      return hal::ImportedTexture{core::FrameRef(std::move(handle)), 0};
    }

    // 路径 2：CPU 紧致平面缓冲上传至 UMA MTLStorageModeShared 池化纹理。
    if (external.kind == hal::TextureKind::cpu_buffer) {
      if (!is_planar_yuv_format(external.format) &&
          external.format != hal::PixelFormat::bgra8 &&
          external.format != hal::PixelFormat::rgba8) {
        return core::ErrorCode::unsupported_format;
      }

      const hal::TextureDescriptor desc{hal::TextureKind::native_texture, external.format,
                                        external.width, external.height};
      core::BufferHandle handle = impl_->upload_pool(desc).acquire();
      if (!handle.valid()) {
        return core::ErrorCode::render_failed;
      }

      auto* storage = hal::texture_storage_cast<MetalTextureStorage>(handle.data());
      const auto* src = static_cast<const std::uint8_t*>(external.native_handle);
      const std::uint32_t w = external.width;
      const std::uint32_t h = external.height;

      const std::size_t bps = is_10bit_yuv(external.format) ? 2U : 1U;
      if (is_2plane_yuv(external.format)) {
        if (storage->planes[0] == nil || storage->planes[1] == nil) {
          return core::ErrorCode::render_failed;
        }
        const std::size_t y_row = static_cast<std::size_t>(w) * bps;
        [storage->planes[0] replaceRegion:MTLRegionMake2D(0, 0, w, h)
                              mipmapLevel:0
                                withBytes:src
                              bytesPerRow:y_row];
        const std::uint32_t cw = (w + 1U) / 2U;
        const std::uint32_t ch = (h + 1U) / 2U;
        const std::uint8_t* uv = src + y_row * h;
        [storage->planes[1] replaceRegion:MTLRegionMake2D(0, 0, cw, ch)
                              mipmapLevel:0
                                withBytes:uv
                              bytesPerRow:static_cast<std::size_t>(cw) * 2U * bps];
      } else if (is_3plane_yuv(external.format) || is_4plane_yuva(external.format)) {
        const bool has_alpha = is_4plane_yuva(external.format);
        if (storage->planes[0] == nil || storage->planes[1] == nil || storage->planes[2] == nil ||
            (has_alpha && storage->planes[3] == nil)) {
          return core::ErrorCode::render_failed;
        }
        const std::size_t y_row = static_cast<std::size_t>(w) * bps;
        [storage->planes[0] replaceRegion:MTLRegionMake2D(0, 0, w, h)
                              mipmapLevel:0
                                withBytes:src
                              bytesPerRow:y_row];
        std::uint32_t cw = 0;
        std::uint32_t ch = 0;
        chroma_dimensions(external.format, w, h, cw, ch);
        const std::size_t c_row = static_cast<std::size_t>(cw) * bps;
        const std::size_t y_bytes = y_row * h;
        const std::size_t c_bytes = c_row * ch;
        [storage->planes[1] replaceRegion:MTLRegionMake2D(0, 0, cw, ch)
                              mipmapLevel:0
                                withBytes:src + y_bytes
                              bytesPerRow:c_row];
        [storage->planes[2] replaceRegion:MTLRegionMake2D(0, 0, cw, ch)
                              mipmapLevel:0
                                withBytes:src + y_bytes + c_bytes
                              bytesPerRow:c_row];
        if (has_alpha) {
          [storage->planes[3] replaceRegion:MTLRegionMake2D(0, 0, w, h)
                                mipmapLevel:0
                                  withBytes:src + y_bytes + c_bytes * 2U
                                bytesPerRow:y_row];
        }
      } else {
        if (storage->planes[0] == nil) {
          return core::ErrorCode::render_failed;
        }
        [storage->planes[0] replaceRegion:MTLRegionMake2D(0, 0, w, h)
                              mipmapLevel:0
                                withBytes:src
                              bytesPerRow:static_cast<std::size_t>(w) * 4U];
      }

      storage->color = external.color;
      storage->completion_fence = 0;
      storage->kind = hal::TextureKind::native_texture;
      storage->native_texture = (__bridge const void*)storage->planes[0];
      return hal::ImportedTexture{core::FrameRef(std::move(handle)), 0};
    }

    return core::ErrorCode::unsupported_format;
  }
}

void MetalGpuContext::clear_pools() noexcept { impl_->clear_pools(); }

void MetalGpuContext::trim_caches() noexcept {
  if (impl_ != nullptr) {
    impl_->trim_caches();
  }
}

std::shared_ptr<void> MetalGpuContext::track_command_completion() noexcept {
  if (!impl_ || !impl_->completion_tracker) {
    return {};
  }
  auto tracker = impl_->completion_tracker;
  {
    std::lock_guard<std::mutex> lock(tracker->mutex);
    ++tracker->in_flight;
  }
  void* non_null_tag = tracker.get();
  return std::shared_ptr<void>(non_null_tag, [tracker = std::move(tracker)](void*) {
    {
      std::lock_guard<std::mutex> lock(tracker->mutex);
      if (tracker->in_flight > 0) {
        --tracker->in_flight;
      }
    }
    tracker->cv.notify_all();
  });
}

void MetalGpuContext::flush_active_batch() noexcept {
  if (impl_ != nullptr) {
    impl_->flush_active_batch();
  }
}

void MetalGpuContext::set_batch_flush_hook(std::function<void()> hook) {
  if (impl_ != nullptr) {
    impl_->set_batch_flush_hook(std::move(hook));
  }
}

void MetalGpuContext::clear_batch_flush_hook() noexcept {
  if (impl_ != nullptr) {
    impl_->clear_batch_flush_hook();
  }
}

void* MetalGpuContext::native_device() const noexcept {
  return (__bridge void*)impl_->device;
}

void* MetalGpuContext::native_command_queue() const noexcept {
  return (__bridge void*)impl_->command_queue;
}

void* MetalGpuContext::native_shared_event() const noexcept {
  return (__bridge void*)impl_->shared_event;
}

bool MetalGpuContext::timeline_available() const noexcept {
  return impl_ != nullptr && impl_->shared_event != nil;
}

std::uint64_t MetalGpuContext::next_timeline_value() noexcept {
  return impl_->timeline_value.fetch_add(1, std::memory_order_acq_rel) + 1;
}

bool MetalGpuContext::wait_cpu(core::FrameSync sync) {
  if (impl_ == nullptr) {
    return true;
  }
  impl_->flush_active_batch();
  return impl_->wait_timeline(sync.seq);
}

core::Status MetalGpuContext::readback(const core::FrameRef& frame,
                                       const hal::ReadbackTarget& target) {
  if (!frame.valid() || target.data == nullptr || target.width == 0 || target.height == 0) {
    return core::ErrorCode::invalid_argument;
  }
  const auto* tex = frame.as<hal::GpuTexture>();
  if (tex == nullptr) {
    return core::ErrorCode::invalid_argument;
  }
  if (tex->kind == hal::TextureKind::cpu_buffer) {
    return hal::IGpuContext::readback(frame, target);
  }
  if (tex->kind != hal::TextureKind::native_texture || impl_ == nullptr) {
    return core::ErrorCode::unsupported_format;
  }
  const auto* storage = hal::texture_storage_cast<MetalTextureStorage>(frame.payload());
  if (storage == nullptr || storage->plane_count == 0 || storage->planes[0] == nil ||
      storage->width != target.width || storage->height != target.height) {
    return core::ErrorCode::invalid_argument;
  }
  const bool src_supported =
      (storage->format == hal::PixelFormat::bgra8 || storage->format == hal::PixelFormat::rgba8 ||
       storage->format == hal::PixelFormat::rgba16f);
  const bool dst_supported =
      (target.format == hal::PixelFormat::bgra8 || target.format == hal::PixelFormat::rgba8 ||
       target.format == hal::PixelFormat::nv12 || target.format == hal::PixelFormat::p010);
  if (!src_supported || !dst_supported) {
    return core::ErrorCode::unsupported_format;
  }
  if ((target.format == hal::PixelFormat::nv12 || target.format == hal::PixelFormat::p010) &&
      target.uv_data == nullptr) {
    return core::ErrorCode::invalid_argument;
  }
  impl_->flush_active_batch();
  const core::FrameSync sync = frame.sync();
  if (!sync.ready() && !wait_cpu(sync)) {
    return core::ErrorCode::render_failed;
  }

  const bool unpremultiply_to_straight =
      target.unpremultiply_alpha && (storage->color.alpha == hal::AlphaMode::premultiplied);
  const core::BakedColorLut3D* active_lut =
      (target.color_lut != nullptr && target.color_lut->valid()) ? target.color_lut.get() : nullptr;
  const bool sub_active =
      (target.subtitle_overlay != nullptr && target.subtitle_overlay->valid());
  if (sub_active && target.subtitle_overlay->texture.valid()) {
    const core::FrameSync sub_sync = target.subtitle_overlay->texture.sync();
    if (!sub_sync.ready() && !wait_cpu(sub_sync)) {
      return core::ErrorCode::render_failed;
    }
  }
  // GPU Compute 转换回读路径：rgba16f -> bgra8/rgba8，或任意支持格式 -> NV12 / P010，或预乘反解，或 ODT 3D LUT / 字幕叠加。
  if (storage->format == hal::PixelFormat::rgba16f || target.format == hal::PixelFormat::nv12 ||
      target.format == hal::PixelFormat::p010 || unpremultiply_to_straight ||
      active_lut != nullptr || sub_active) {
    const Impl::ReadbackKernel needed_kernel =
        (target.format == hal::PixelFormat::nv12)
            ? Impl::ReadbackKernel::readback_nv12
            : (target.format == hal::PixelFormat::p010 ? Impl::ReadbackKernel::readback_p010
                                                       : Impl::ReadbackKernel::readback_u8);
    if (impl_->device == nil || impl_->command_queue == nil ||
        !impl_->ensure_readback_kernel(needed_kernel)) {
      return core::ErrorCode::render_failed;
    }

    std::lock_guard<std::mutex> rlock(impl_->readback_mutex);
    id<MTLTexture> lut_tex = impl_->ensure_readback_lut_texture_locked(active_lut);
    const bool lut_bound =
        (active_lut != nullptr && lut_tex != nil && lut_tex != impl_->dummy_readback_lut_3d);
    id<MTLTexture> sub_tex = impl_->resolve_readback_subtitle_locked(target.subtitle_overlay);
    const bool sub_bound =
        (sub_active && sub_tex != nil && sub_tex != impl_->dummy_sub_tex);
    const ReadbackUniformsCpu u = build_readback_uniforms(
        *storage, target.format, target.output_color, target.unpremultiply_alpha,
        lut_bound ? active_lut : nullptr, sub_bound ? target.subtitle_overlay : nullptr);

    @autoreleasepool {
      id<MTLTexture> mtl_tex = storage->planes[0];
      id<MTLCommandBuffer> cmd = [impl_->command_queue commandBuffer];
      id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
      if (cmd == nil || enc == nil) {
        return core::ErrorCode::render_failed;
      }

      if (target.format == hal::PixelFormat::nv12 || target.format == hal::PixelFormat::p010) {
        const bool is_p010 = (target.format == hal::PixelFormat::p010);
        const std::size_t sample_bytes = is_p010 ? 2U : 1U;
        const std::size_t y_row_bytes = static_cast<std::size_t>(target.width) * sample_bytes;
        const std::size_t y_dst_stride = target.stride == 0 ? y_row_bytes : target.stride;
        const std::uint32_t cw = (target.width + 1U) / 2U;
        const std::uint32_t ch = (target.height + 1U) / 2U;
        const std::size_t uv_row_bytes = static_cast<std::size_t>(cw) * 2U * sample_bytes;
        const std::size_t uv_dst_stride = target.uv_stride == 0 ? uv_row_bytes : target.uv_stride;
        if (y_dst_stride < y_row_bytes || uv_dst_stride < uv_row_bytes) {
          [enc endEncoding];
          return core::ErrorCode::invalid_argument;
        }
        const std::size_t y_total = y_row_bytes * target.height;
        const std::size_t uv_total = uv_row_bytes * ch;
        id<MTLBuffer> y_buf =
            impl_->ensure_shared_buffer_locked(impl_->rb_primary_buf, impl_->rb_primary_cap, y_total);
        id<MTLBuffer> uv_buf =
            impl_->ensure_shared_buffer_locked(impl_->rb_uv_buf, impl_->rb_uv_cap, uv_total);
        if (y_buf == nil || uv_buf == nil) {
          [enc endEncoding];
          return core::ErrorCode::render_failed;
        }
        [enc setComputePipelineState:is_p010 ? impl_->pso_readback_p010 : impl_->pso_readback_nv12];
        [enc setTexture:mtl_tex atIndex:0];
        [enc setTexture:lut_tex atIndex:3];
        [enc setTexture:sub_tex atIndex:4];
        [enc setSamplerState:impl_->readback_lut_sampler atIndex:0];
        [enc setBuffer:y_buf offset:0 atIndex:0];
        [enc setBuffer:uv_buf offset:0 atIndex:1];
        [enc setBytes:&u length:sizeof(u) atIndex:2];
        const MTLSize tg = MTLSizeMake(16, 16, 1);
        const MTLSize grid = MTLSizeMake(cw, ch, 1);
        [enc dispatchThreads:grid threadsPerThreadgroup:tg];
        [enc endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];
        if ([cmd status] != MTLCommandBufferStatusCompleted) {
          return core::ErrorCode::render_failed;
        }
        const auto* y_src = static_cast<const std::uint8_t*>([y_buf contents]);
        if (y_dst_stride == y_row_bytes) {
          std::memcpy(target.data, y_src, y_total);
        } else {
          for (std::uint32_t y = 0; y < target.height; ++y) {
            std::memcpy(target.data + static_cast<std::size_t>(y) * y_dst_stride,
                        y_src + static_cast<std::size_t>(y) * y_row_bytes, y_row_bytes);
          }
        }
        const auto* uv_src = static_cast<const std::uint8_t*>([uv_buf contents]);
        if (uv_dst_stride == uv_row_bytes) {
          std::memcpy(target.uv_data, uv_src, uv_total);
        } else {
          for (std::uint32_t y = 0; y < ch; ++y) {
            std::memcpy(target.uv_data + static_cast<std::size_t>(y) * uv_dst_stride,
                        uv_src + static_cast<std::size_t>(y) * uv_row_bytes, uv_row_bytes);
          }
        }
        return {};
      }

      // rgba16f / ODT LUT / unpremultiply -> bgra8 / rgba8
      const std::size_t row_bytes = static_cast<std::size_t>(target.width) * 4U;
      const std::size_t dst_stride = target.stride == 0 ? row_bytes : target.stride;
      if (dst_stride < row_bytes) {
        [enc endEncoding];
        return core::ErrorCode::invalid_argument;
      }
      const std::size_t total_bytes = row_bytes * target.height;
      id<MTLBuffer> dst_buf = impl_->ensure_shared_buffer_locked(
          impl_->rb_primary_buf, impl_->rb_primary_cap, total_bytes);
      if (dst_buf == nil) {
        [enc endEncoding];
        return core::ErrorCode::render_failed;
      }
      [enc setComputePipelineState:impl_->pso_readback_u8];
      [enc setTexture:mtl_tex atIndex:0];
      [enc setTexture:lut_tex atIndex:3];
      [enc setTexture:sub_tex atIndex:4];
      [enc setSamplerState:impl_->readback_lut_sampler atIndex:0];
      [enc setBuffer:dst_buf offset:0 atIndex:0];
      [enc setBytes:&u length:sizeof(u) atIndex:1];
      const MTLSize tg = MTLSizeMake(16, 16, 1);
      const MTLSize grid = MTLSizeMake(target.width, target.height, 1);
      [enc dispatchThreads:grid threadsPerThreadgroup:tg];
      [enc endEncoding];
      [cmd commit];
      [cmd waitUntilCompleted];
      if ([cmd status] != MTLCommandBufferStatusCompleted) {
        return core::ErrorCode::render_failed;
      }
      const auto* src_ptr = static_cast<const std::uint8_t*>([dst_buf contents]);
      if (dst_stride == row_bytes) {
        std::memcpy(target.data, src_ptr, total_bytes);
      } else {
        for (std::uint32_t y = 0; y < target.height; ++y) {
          std::memcpy(target.data + static_cast<std::size_t>(y) * dst_stride,
                      src_ptr + static_cast<std::size_t>(y) * row_bytes, row_bytes);
        }
      }
      return {};
    }
  }

  const std::size_t row_bytes = static_cast<std::size_t>(target.width) * 4U;
  const std::size_t dst_stride = target.stride == 0 ? row_bytes : target.stride;
  if (dst_stride < row_bytes) {
    return core::ErrorCode::invalid_argument;
  }
  const bool swap_rb = (storage->format != target.format);

  @autoreleasepool {
    id<MTLTexture> mtl_tex = storage->planes[0];
    if (mtl_tex.storageMode == MTLStorageModeShared) {
      if (!swap_rb) {
        [mtl_tex getBytes:target.data
              bytesPerRow:dst_stride
               fromRegion:MTLRegionMake2D(0, 0, target.width, target.height)
              mipmapLevel:0];
        return {};
      }
      std::vector<std::uint8_t> tmp(row_bytes * target.height);
      [mtl_tex getBytes:tmp.data()
            bytesPerRow:row_bytes
             fromRegion:MTLRegionMake2D(0, 0, target.width, target.height)
            mipmapLevel:0];
      for (std::uint32_t y = 0; y < target.height; ++y) {
        const std::uint8_t* src_row = tmp.data() + static_cast<std::size_t>(y) * row_bytes;
        std::uint8_t* dst_row = target.data + static_cast<std::size_t>(y) * dst_stride;
        for (std::uint32_t x = 0; x < target.width; ++x) {
          dst_row[x * 4U + 0] = src_row[x * 4U + 2];
          dst_row[x * 4U + 1] = src_row[x * 4U + 1];
          dst_row[x * 4U + 2] = src_row[x * 4U + 0];
          dst_row[x * 4U + 3] = src_row[x * 4U + 3];
        }
      }
      return {};
    }

    // 非 Shared（例如 MTLStorageModePrivate）：经复用 blit staging buffer 回读。
    if (impl_->device == nil || impl_->command_queue == nil) {
      return core::ErrorCode::render_failed;
    }
    const std::size_t total_bytes = row_bytes * target.height;
    std::lock_guard<std::mutex> rlock(impl_->readback_mutex);
    id<MTLBuffer> staging = impl_->ensure_shared_buffer_locked(
        impl_->rb_primary_buf, impl_->rb_primary_cap, total_bytes);
    id<MTLCommandBuffer> cmd = [impl_->command_queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
    if (staging == nil || cmd == nil || blit == nil) {
      return core::ErrorCode::render_failed;
    }
    [blit copyFromTexture:mtl_tex
              sourceSlice:0
              sourceLevel:0
             sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(target.width, target.height, 1)
                 toBuffer:staging
        destinationOffset:0
   destinationBytesPerRow:row_bytes
 destinationBytesPerImage:total_bytes];
    [blit endEncoding];
    [cmd commit];
    [cmd waitUntilCompleted];
    if ([cmd status] != MTLCommandBufferStatusCompleted) {
      return core::ErrorCode::render_failed;
    }
    const auto* src = static_cast<const std::uint8_t*>([staging contents]);
    if (!swap_rb && dst_stride == row_bytes) {
      std::memcpy(target.data, src, total_bytes);
      return {};
    }
    for (std::uint32_t y = 0; y < target.height; ++y) {
      const std::uint8_t* src_row = src + static_cast<std::size_t>(y) * row_bytes;
      std::uint8_t* dst_row = target.data + static_cast<std::size_t>(y) * dst_stride;
      if (!swap_rb) {
        std::memcpy(dst_row, src_row, row_bytes);
      } else {
        for (std::uint32_t x = 0; x < target.width; ++x) {
          dst_row[x * 4U + 0] = src_row[x * 4U + 2];
          dst_row[x * 4U + 1] = src_row[x * 4U + 1];
          dst_row[x * 4U + 2] = src_row[x * 4U + 0];
          dst_row[x * 4U + 3] = src_row[x * 4U + 3];
        }
      }
    }
    return {};
  }
}

const void* MetalGpuContext::plane_texture(const core::FrameRef& frame,
                                           std::size_t plane_index) noexcept {
  if (!frame.valid() || plane_index >= 4) {
    return nullptr;
  }
  const auto* storage = hal::texture_storage_cast<MetalTextureStorage>(frame.payload());
  if (storage == nullptr || plane_index >= storage->plane_count) {
    return nullptr;
  }
  return (__bridge const void*)storage->planes[plane_index];
}

std::size_t MetalGpuContext::plane_count(const core::FrameRef& frame) noexcept {
  if (!frame.valid()) {
    return 0;
  }
  const auto* storage = hal::texture_storage_cast<MetalTextureStorage>(frame.payload());
  return storage != nullptr ? storage->plane_count : 0;
}

bool MetalGpuContext::readback_to_cpu(const core::FrameRef& frame) noexcept {
  if (!frame.valid()) {
    return false;
  }
  auto* storage =
      const_cast<MetalTextureStorage*>(hal::texture_storage_cast<MetalTextureStorage>(frame.mutable_payload()));
  if (storage == nullptr || storage->planes[0] == nil || storage->cpu_pixels.empty()) {
    return false;
  }
  const std::uint32_t w = storage->width;
  const std::uint32_t h = storage->height;
  [storage->planes[0] getBytes:storage->cpu_pixels.data()
                   bytesPerRow:static_cast<std::size_t>(w) * 4U
                    fromRegion:MTLRegionMake2D(0, 0, w, h)
                   mipmapLevel:0];
  return true;
}

namespace {

struct ExportCvPixelBufferStorage : hal::GpuTexture {
  CvPixelBufferBox box{};
  ~ExportCvPixelBufferStorage() {
    if (box.pixel_buffer != nullptr) {
      CVPixelBufferRelease(box.pixel_buffer);
      box.pixel_buffer = nullptr;
    }
  }
};

core::BufferTraits export_cv_traits(hal::PixelFormat fmt, std::uint32_t width, std::uint32_t height,
                                    bool full_range) {
  core::BufferTraits traits;
  traits.create = [fmt, width, height, full_range]() -> void* {
    @autoreleasepool {
      auto* storage = new ExportCvPixelBufferStorage{};
      storage->width = width;
      storage->height = height;
      storage->format = fmt;
      storage->kind = hal::TextureKind::platform_buffer;
      NSDictionary* attrs = @{
        (__bridge NSString*)kCVPixelBufferIOSurfacePropertiesKey : @{},
        (__bridge NSString*)kCVPixelBufferMetalCompatibilityKey : @YES,
      };
      CVPixelBufferRef pb = nullptr;
      const CVReturn rc = CVPixelBufferCreate(
          kCFAllocatorDefault, width, height, cv_biplanar_pixel_format(fmt, full_range),
          (__bridge CFDictionaryRef)attrs, &pb);
      if (rc != kCVReturnSuccess || pb == nullptr) {
        // 必须返回空指针：半初始化槽位一旦被 FrameBufferPool 缓存，会在该 key 上被永久复用，
        // 使 (format, 宽, 高, range) 相同的后续导出全部失败且无法重建。
        // 池的 acquire() 已把 create 返回 nullptr 视为失败并返回无效句柄。
        delete storage;
        return nullptr;
      }
      storage->box.pixel_buffer = pb;
      storage->native_texture = &storage->box;
      return hal::to_texture_payload(storage);
    }
  };
  traits.destroy = [](void* payload) {
    @autoreleasepool {
      delete hal::texture_storage_cast<ExportCvPixelBufferStorage>(payload);
    }
  };
  traits.payload_size = 0;
  return traits;
}

}  // namespace

core::FrameBufferPool& MetalGpuContext::Impl::export_cv_pool(const ExportCvKey& key) {
  std::lock_guard<std::mutex> lock(pools_mutex);
  for (ExportCvPoolEntry& entry : export_cv_pools) {
    if (entry.key == key) {
      return *entry.pool;
    }
  }
  export_cv_pools.push_back(ExportCvPoolEntry{
      key, std::make_unique<core::FrameBufferPool>(
               export_cv_traits(key.format, key.width, key.height, key.full_range), 8)});
  return *export_cv_pools.back().pool;
}

core::Expected<core::FrameRef> MetalGpuContext::export_platform_buffer(
    const core::FrameRef& frame, hal::PixelFormat format, const hal::ColorInfo& output_color,
    const std::shared_ptr<const core::BakedColorLut3D>& output_color_lut,
    const hal::SubtitleOverlayDesc* subtitle_overlay) {
  if (!frame.valid() || impl_ == nullptr || impl_->device == nil || impl_->command_queue == nil ||
      impl_->cv_cache == nullptr) {
    return core::ErrorCode::unsupported_format;
  }
  if (format != hal::PixelFormat::nv12 && format != hal::PixelFormat::p010 &&
      format != hal::PixelFormat::p210) {
    return core::ErrorCode::unsupported_format;
  }
  const auto* tex = frame.as<hal::GpuTexture>();
  if (tex == nullptr || tex->kind != hal::TextureKind::native_texture) {
    return core::ErrorCode::unsupported_format;
  }
  const auto* storage = hal::texture_storage_cast<MetalTextureStorage>(frame.payload());
  if (storage == nullptr || storage->plane_count == 0 || storage->planes[0] == nil ||
      storage->width == 0 || storage->height == 0) {
    return core::ErrorCode::invalid_argument;
  }
  if (storage->format != hal::PixelFormat::bgra8 && storage->format != hal::PixelFormat::rgba8 &&
      storage->format != hal::PixelFormat::rgba16f) {
    return core::ErrorCode::unsupported_format;
  }
  const Impl::ReadbackKernel needed_kernel =
      (format == hal::PixelFormat::p210)
          ? Impl::ReadbackKernel::export_p210_tex
          : (format == hal::PixelFormat::p010 ? Impl::ReadbackKernel::export_p010_tex
                                              : Impl::ReadbackKernel::export_nv12_tex);
  if (!impl_->ensure_readback_kernel(needed_kernel)) {
    return core::ErrorCode::render_failed;
  }

  impl_->flush_active_batch();
  const core::FrameSync sync = frame.sync();
  if (!sync.ready() && !wait_cpu(sync)) {
    return core::ErrorCode::render_failed;
  }

  const bool full_range = (output_color.range == hal::ColorRange::full);
  const Impl::ExportCvKey key{format, storage->width, storage->height, full_range};
  core::BufferHandle handle = impl_->export_cv_pool(key).acquire();
  if (!handle.valid()) {
    return core::ErrorCode::render_failed;
  }
  auto* dst = hal::texture_storage_cast<ExportCvPixelBufferStorage>(handle.data());
  if (dst == nullptr || dst->box.pixel_buffer == nullptr) {
    return core::ErrorCode::render_failed;
  }
  dst->color = output_color;
  attach_cv_color_info(dst->box.pixel_buffer, output_color);

  const core::BakedColorLut3D* active_lut =
      (output_color_lut != nullptr && output_color_lut->valid()) ? output_color_lut.get() : nullptr;
  const bool sub_active = (subtitle_overlay != nullptr && subtitle_overlay->valid());
  if (sub_active && subtitle_overlay->texture.valid()) {
    const core::FrameSync sub_sync = subtitle_overlay->texture.sync();
    if (!sub_sync.ready() && !wait_cpu(sub_sync)) {
      return core::ErrorCode::render_failed;
    }
  }
  id<MTLTexture> lut_tex = impl_->dummy_readback_lut_3d;
  id<MTLTexture> sub_tex = impl_->dummy_sub_tex;
  bool lut_bound = false;
  bool sub_bound = false;
  if (active_lut != nullptr || sub_active) {
    std::lock_guard<std::mutex> rlock(impl_->readback_mutex);
    if (active_lut != nullptr) {
      lut_tex = impl_->ensure_readback_lut_texture_locked(active_lut);
      lut_bound = (lut_tex != nil && lut_tex != impl_->dummy_readback_lut_3d);
    }
    if (sub_active) {
      sub_tex = impl_->resolve_readback_subtitle_locked(subtitle_overlay);
      sub_bound = (sub_tex != nil && sub_tex != impl_->dummy_sub_tex);
    }
  }
  const ReadbackUniformsCpu u = build_readback_uniforms(
      *storage, format, output_color, /*unpremultiply_alpha=*/false,
      lut_bound ? active_lut : nullptr, sub_bound ? subtitle_overlay : nullptr);
  const bool is_10bit = (format == hal::PixelFormat::p010 || format == hal::PixelFormat::p210);

  @autoreleasepool {
    NSDictionary* tex_attrs = @{
      (__bridge NSString*)kCVMetalTextureUsage :
          @(MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead),
    };
    const std::uint32_t cw = (storage->width + 1U) / 2U;
    const std::uint32_t ch =
        (format == hal::PixelFormat::p210) ? storage->height : ((storage->height + 1U) / 2U);
    const MTLPixelFormat y_fmt = is_10bit ? MTLPixelFormatR16Unorm : MTLPixelFormatR8Unorm;
    const MTLPixelFormat uv_fmt = is_10bit ? MTLPixelFormatRG16Unorm : MTLPixelFormatRG8Unorm;

    CVMetalTextureRef cv_y = nullptr;
    CVMetalTextureRef cv_uv = nullptr;
    {
      std::lock_guard<std::mutex> cv_lock(impl_->cv_cache_mutex);
      if ((++impl_->cv_cache_ops & 3U) == 0U) {
        CVMetalTextureCacheFlush(impl_->cv_cache, 0);
      }
      const CVReturn rc0 = CVMetalTextureCacheCreateTextureFromImage(
          kCFAllocatorDefault, impl_->cv_cache, dst->box.pixel_buffer,
          (__bridge CFDictionaryRef)tex_attrs, y_fmt, storage->width, storage->height, 0, &cv_y);
      const CVReturn rc1 = CVMetalTextureCacheCreateTextureFromImage(
          kCFAllocatorDefault, impl_->cv_cache, dst->box.pixel_buffer,
          (__bridge CFDictionaryRef)tex_attrs, uv_fmt, cw, ch, 1, &cv_uv);
      if (rc0 != kCVReturnSuccess || rc1 != kCVReturnSuccess || cv_y == nullptr || cv_uv == nullptr) {
        if (cv_y != nullptr) CFRelease(cv_y);
        if (cv_uv != nullptr) CFRelease(cv_uv);
        return core::ErrorCode::unsupported_format;
      }
    }

    id<MTLTexture> y_tex = CVMetalTextureGetTexture(cv_y);
    id<MTLTexture> uv_tex = CVMetalTextureGetTexture(cv_uv);
    if (y_tex == nil || uv_tex == nil) {
      CFRelease(cv_y);
      CFRelease(cv_uv);
      return core::ErrorCode::render_failed;
    }

    id<MTLCommandBuffer> cmd = [impl_->command_queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    if (cmd == nil || enc == nil) {
      CFRelease(cv_y);
      CFRelease(cv_uv);
      return core::ErrorCode::render_failed;
    }
    id<MTLComputePipelineState> pso =
        (format == hal::PixelFormat::p210)
            ? impl_->pso_export_p210_tex
            : (format == hal::PixelFormat::p010 ? impl_->pso_export_p010_tex
                                                : impl_->pso_export_nv12_tex);
    [enc setComputePipelineState:pso];
    [enc setTexture:storage->planes[0] atIndex:0];
    [enc setTexture:y_tex atIndex:1];
    [enc setTexture:uv_tex atIndex:2];
    [enc setTexture:lut_tex atIndex:3];
    [enc setTexture:sub_tex atIndex:4];
    [enc setSamplerState:impl_->readback_lut_sampler atIndex:0];
    [enc setBytes:&u length:sizeof(u) atIndex:0];
    const MTLSize tg = MTLSizeMake(16, 16, 1);
    const MTLSize grid = MTLSizeMake(cw, ch, 1);
    [enc dispatchThreads:grid threadsPerThreadgroup:tg];
    [enc endEncoding];
    [cmd commit];
    [cmd waitUntilCompleted];
    const bool ok = ([cmd status] == MTLCommandBufferStatusCompleted);
    CFRelease(cv_y);
    CFRelease(cv_uv);
    if (!ok) {
      return core::ErrorCode::render_failed;
    }
  }

  return core::FrameRef(std::move(handle));
}

}  // namespace yacut::platform::apple
