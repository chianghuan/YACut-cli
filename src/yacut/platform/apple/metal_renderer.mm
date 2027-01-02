// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// MetalRenderer 的公共入口与基础设施：实例生命周期、能力查询、
// 以及三条实现单元共用的 MSL 库、采样器与 PSO 预编译。
//
// 具体 GPU 工作分在另两个翻译单元：
//   metal_color_convert_renderer.mm —— convert（单轨色彩归一化）
//   metal_compositor_renderer.mm    —— render（多轨图层合成）

#include "yacut/platform/apple/metal_renderer_internal.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/executor/executor.hpp"
#include "yacut/platform/apple/metal_color_convert_shaders.hpp"

namespace yacut::platform::apple {

std::unique_ptr<hal::IVectorRenderer> create_metal_vector_renderer(MetalGpuContext& context);
void trim_metal_vector_renderer(hal::IVectorRenderer* renderer) noexcept;
void reset_metal_vector_renderer(hal::IVectorRenderer* renderer) noexcept;

namespace {

id<MTLRenderPipelineState> build_pso(id<MTLDevice> device, id<MTLLibrary> lib, NSString* vs_name,
                                     NSString* fs_name, MTLPixelFormat color_fmt,
                                     bool enable_blend, hal::BlendMode blend_mode) {
  id<MTLFunction> vs = [lib newFunctionWithName:vs_name];
  id<MTLFunction> fs = [lib newFunctionWithName:fs_name];
  if (vs == nil || fs == nil) {
    return nil;
  }
  MTLRenderPipelineDescriptor* desc = [[MTLRenderPipelineDescriptor alloc] init];
  desc.vertexFunction = vs;
  desc.fragmentFunction = fs;
  desc.colorAttachments[0].pixelFormat = color_fmt;
  if (enable_blend) {
    desc.colorAttachments[0].blendingEnabled = YES;
    desc.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
    desc.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
    if (blend_mode == hal::BlendMode::source_over) {
      // 统一 Premultiplied Alpha Porter-Duff source-over，同时支持透明画布与嵌套合成。
      desc.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
      desc.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
      desc.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
      desc.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    } else if (blend_mode == hal::BlendMode::add) {
      desc.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
      desc.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
      desc.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
      desc.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    } else if (blend_mode == hal::BlendMode::screen) {
      // Premultiplied Alpha screen: C_o = C_s * (1 - C_d) + C_d, A_o = A_s + A_d * (1 - A_s)
      desc.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOneMinusDestinationColor;
      desc.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
      desc.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
      desc.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    } else {
      // multiply：fragment 已输出 premult 混合因子 c.rgb + (1 - c.a)，用 dst * src_out 精确混合。
      desc.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorDestinationColor;
      desc.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorZero;
      desc.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorZero;
      desc.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
    }
  }
  NSError* err = nil;
  return [device newRenderPipelineStateWithDescriptor:desc error:&err];
}

std::uint16_t metal_f32_to_f16(float value) noexcept {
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

}  // namespace

MetalRenderer::Impl::Impl(MetalGpuContext& ctx) : context(ctx) {
  @autoreleasepool {
    id<MTLDevice> dev = (__bridge id<MTLDevice>)ctx.native_device();
    if (dev == nil) {
      return;
    }
    device = dev;
    NSError* err = nil;
    MTLCompileOptions* opts = [[MTLCompileOptions alloc] init];
    NSString* src = [NSString stringWithUTF8String:kMetalColorConvertAndComposeShaderSource];
    library = [device newLibraryWithSource:src options:opts error:&err];
    if (library == nil) {
      return;
    }

    MTLSamplerDescriptor* sdesc = [[MTLSamplerDescriptor alloc] init];
    sdesc.minFilter = MTLSamplerMinMagFilterLinear;
    sdesc.magFilter = MTLSamplerMinMagFilterLinear;
    sdesc.sAddressMode = MTLSamplerAddressModeClampToEdge;
    sdesc.tAddressMode = MTLSamplerAddressModeClampToEdge;
    sdesc.rAddressMode = MTLSamplerAddressModeClampToEdge;
    linear_sampler = [device newSamplerStateWithDescriptor:sdesc];

    MTLTextureDescriptor* ddesc = [[MTLTextureDescriptor alloc] init];
    ddesc.textureType = MTLTextureType3D;
    ddesc.pixelFormat = MTLPixelFormatRGBA16Float;
    ddesc.width = 1;
    ddesc.height = 1;
    ddesc.depth = 1;
    ddesc.usage = MTLTextureUsageShaderRead;
    ddesc.storageMode = MTLStorageModeShared;
    dummy_lut_3d = [device newTextureWithDescriptor:ddesc];
    if (dummy_lut_3d != nil) {
      const std::uint16_t zero_px[4] = {0, 0, 0, metal_f32_to_f16(1.0F)};
      [dummy_lut_3d replaceRegion:MTLRegionMake3D(0, 0, 0, 1, 1, 1)
                      mipmapLevel:0
                            slice:0
                        withBytes:zero_px
                      bytesPerRow:sizeof(zero_px)
                    bytesPerImage:sizeof(zero_px)];
    }

    // 预编译 BGRA8 (0)、RGBA8 (1)、RGBA16F (2) 三套目标格式的全部 PSO。
    const std::array<MTLPixelFormat, kFormatCount> fmts{
        MTLPixelFormatBGRA8Unorm, MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA16Float};
    for (std::size_t f = 0; f < kFormatCount; ++f) {
      pso_nv12[f] = build_pso(device, library, @"mf_color_vertex", @"mf_convert_nv12", fmts[f],
                              false, hal::BlendMode::source_over);
      pso_yuv420p[f] = build_pso(device, library, @"mf_color_vertex", @"mf_convert_yuv420p",
                                 fmts[f], false, hal::BlendMode::source_over);
      pso_yuva[f] = build_pso(device, library, @"mf_color_vertex", @"mf_convert_yuva",
                              fmts[f], false, hal::BlendMode::source_over);
      pso_rgb[f] = build_pso(device, library, @"mf_color_vertex", @"mf_convert_rgb", fmts[f],
                             false, hal::BlendMode::source_over);
      pso_compose[f][0] = build_pso(device, library, @"mf_compose_vertex", @"mf_compose_fragment",
                                    fmts[f], true, hal::BlendMode::source_over);
      pso_compose[f][1] = build_pso(device, library, @"mf_compose_vertex", @"mf_compose_fragment",
                                    fmts[f], true, hal::BlendMode::add);
      pso_compose[f][2] = build_pso(device, library, @"mf_compose_vertex", @"mf_compose_fragment",
                                    fmts[f], true, hal::BlendMode::multiply);
      pso_compose[f][3] = build_pso(device, library, @"mf_compose_vertex", @"mf_compose_fragment",
                                    fmts[f], true, hal::BlendMode::screen);
      pso_compose_blend[f] =
          build_pso(device, library, @"mf_color_vertex", @"mf_compose_blend_fragment", fmts[f],
                    false, hal::BlendMode::source_over);
      pso_color_grade[f] =
          build_pso(device, library, @"mf_color_vertex", @"mf_color_grade_fragment", fmts[f],
                    false, hal::BlendMode::source_over);
      pso_clahe_apply[f] =
          build_pso(device, library, @"mf_color_vertex", @"mf_clahe_apply_fragment", fmts[f],
                    false, hal::BlendMode::source_over);
    }

    {
      id<MTLFunction> fn_hist = [library newFunctionWithName:@"mf_clahe_hist"];
      id<MTLFunction> fn_cdf = [library newFunctionWithName:@"mf_clahe_cdf"];
      if (fn_hist != nil) {
        NSError* cerr = nil;
        cps_clahe_hist = [device newComputePipelineStateWithFunction:fn_hist error:&cerr];
      }
      if (fn_cdf != nil) {
        NSError* cerr = nil;
        cps_clahe_cdf = [device newComputePipelineStateWithFunction:fn_cdf error:&cerr];
      }
    }

    custom_shader = create_metal_custom_shader_renderer(ctx, *this, device);

    ready = (linear_sampler != nil && pso_nv12[0] != nil && pso_yuv420p[0] != nil &&
             pso_yuva[0] != nil && pso_rgb[0] != nil && pso_compose[0][0] != nil &&
             pso_compose[0][1] != nil && pso_compose[0][2] != nil && pso_compose[0][3] != nil &&
             pso_compose_blend[0] != nil && pso_color_grade[0] != nil && pso_clahe_apply[0] != nil &&
             pso_nv12[1] != nil && pso_yuva[1] != nil && pso_compose[1][0] != nil &&
             pso_compose[1][3] != nil && pso_compose_blend[1] != nil && pso_color_grade[1] != nil &&
             pso_clahe_apply[1] != nil && pso_nv12[2] != nil && pso_yuva[2] != nil &&
             pso_compose[2][0] != nil && pso_compose[2][3] != nil && pso_compose_blend[2] != nil &&
             pso_color_grade[2] != nil && pso_clahe_apply[2] != nil && cps_clahe_hist != nil &&
             cps_clahe_cdf != nil && custom_shader != nullptr);

    if (ready && context.valid()) {
      context.set_batch_flush_hook(
          [this]() noexcept { flush_active_batch(FlushReason::forced); });
      context.executor().set_on_drain_idle(
          [this]() { flush_active_batch(FlushReason::idle_drain); });
    }
  }
}

MetalRenderer::Impl::~Impl() {
  context.executor().set_on_drain_idle(nullptr);
  if (context.valid() && !context.executor().is_current()) {
    auto barrier = [](core::SerialExecutor& ex) -> core::Task<void> {
      co_await core::schedule_on(ex);
    }(context.executor());
    core::sync_wait(std::move(barrier));
  }
  context.clear_batch_flush_hook();
  flush_active_batch(FlushReason::forced);
  @autoreleasepool {
    custom_shader.reset();
    for (std::size_t f = 0; f < kFormatCount; ++f) {
      pso_nv12[f] = nil;
      pso_yuv420p[f] = nil;
      pso_yuva[f] = nil;
      pso_rgb[f] = nil;
      for (std::size_t b = 0; b < 4; ++b) {
        pso_compose[f][b] = nil;
      }
      pso_compose_blend[f] = nil;
      pso_color_grade[f] = nil;
      pso_clahe_apply[f] = nil;
    }
    cps_clahe_hist = nil;
    cps_clahe_cdf = nil;
    lut3d_cache.clear();
    dummy_lut_3d = nil;
    linear_sampler = nil;
    library = nil;
    device = nil;
  }
}

id<MTLCommandBuffer> MetalRenderer::Impl::begin_or_continue_batch_locked() noexcept {
  if (active_batch.cmd != nil) {
    return active_batch.cmd;
  }
  @autoreleasepool {
    id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)context.native_command_queue();
    if (queue == nil) {
      return nil;
    }
    active_batch.cmd = [queue commandBuffer];
    return active_batch.cmd;
  }
}

void MetalRenderer::Impl::abort_empty_batch_locked() noexcept {
  if (active_batch.op_count == 0U) {
    @autoreleasepool {
      active_batch.cmd = nil;
    }
    active_batch.reserved_seq = 0;
    active_batch.held_frames.clear();
    active_batch.waiters.clear();
  }
}

std::uint64_t MetalRenderer::Impl::finish_batched_op_locked(
    std::vector<core::FrameRef> op_held, bool async, bool force_flush,
    const std::shared_ptr<core::CallbackAwaiter>& done) {
  for (core::FrameRef& f : op_held) {
    active_batch.held_frames.push_back(std::move(f));
  }
  if (async && active_batch.reserved_seq == 0 && context.timeline_available()) {
    active_batch.reserved_seq = context.next_timeline_value();
  }
  ++active_batch.op_count;
  ++stats.batched_ops_count;
  const std::uint64_t seq = async ? active_batch.reserved_seq : 0;
  if (done != nullptr) {
    active_batch.waiters.push_back(done);
  }
  if (force_flush || active_batch.op_count >= kMaxBatchOps) {
    flush_active_batch_locked(FlushReason::forced);
  }
  return seq;
}

void MetalRenderer::Impl::flush_active_batch_locked(FlushReason reason) noexcept {
  if (active_batch.cmd == nil) {
    return;
  }
  if (active_batch.op_count == 0U) {
    abort_empty_batch_locked();
    return;
  }
  @autoreleasepool {
    id<MTLCommandBuffer> cmd = active_batch.cmd;
    const std::uint64_t reserved_seq = active_batch.reserved_seq;
    std::vector<core::FrameRef> held_frames = std::move(active_batch.held_frames);
    std::vector<std::shared_ptr<core::CallbackAwaiter>> waiters = std::move(active_batch.waiters);

    active_batch.cmd = nil;
    active_batch.reserved_seq = 0;
    active_batch.op_count = 0;
    active_batch.held_frames.clear();
    active_batch.waiters.clear();

    struct BatchCompletionState {
      std::vector<core::FrameRef> frames;
      std::shared_ptr<void> guard;
      std::vector<std::shared_ptr<core::CallbackAwaiter>> waiters;
    };
    auto state = std::make_shared<BatchCompletionState>(BatchCompletionState{
        std::move(held_frames),
        context.track_command_completion(),
        std::move(waiters),
    });

    if (reserved_seq > 0 && context.timeline_available()) {
      [cmd encodeSignalEvent:(__bridge id<MTLSharedEvent>)context.native_shared_event()
                       value:reserved_seq];
    }
    [cmd addCompletedHandler:^(id<MTLCommandBuffer>) {
      state->frames.clear();
      state->guard.reset();
      auto local_waiters = std::move(state->waiters);
      for (auto& aw : local_waiters) {
        if (aw != nullptr) {
          aw->complete();
        }
      }
    }];
    [cmd commit];

    ++stats.submit_count;
    if (reason == FlushReason::idle_drain) {
      ++stats.idle_flush_count;
    } else {
      ++stats.forced_flush_count;
    }
  }
}

void MetalRenderer::Impl::flush_active_batch(FlushReason reason) noexcept {
  std::lock_guard<std::mutex> lock(batch_mutex);
  flush_active_batch_locked(reason);
}

id<MTLTexture> MetalRenderer::Impl::ensure_color_lut_texture(
    const core::BakedColorLut3D* lut) noexcept {
  if (lut == nullptr || !lut->valid() || device == nil) {
    return dummy_lut_3d;
  }
  try {
    std::lock_guard<std::mutex> lock(lut_mutex);
    for (const MetalLut3DEntry& entry : lut3d_cache) {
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
        return dummy_lut_3d;
      }
      std::vector<std::uint16_t> half_data(lut->rgba.size());
      for (std::size_t i = 0; i < lut->rgba.size(); ++i) {
        half_data[i] = metal_f32_to_f16(lut->rgba[i]);
      }
      const std::size_t row_bytes = static_cast<std::size_t>(lut->edge_size) * 8U;
      const std::size_t img_bytes = row_bytes * lut->edge_size;
      [tex replaceRegion:MTLRegionMake3D(0, 0, 0, lut->edge_size, lut->edge_size, lut->edge_size)
             mipmapLevel:0
                   slice:0
               withBytes:half_data.data()
             bytesPerRow:row_bytes
           bytesPerImage:img_bytes];
      if (lut3d_cache.size() >= 8U) {
        lut3d_cache.erase(lut3d_cache.begin());
      }
      lut3d_cache.push_back(MetalLut3DEntry{lut->hash, lut->edge_size, tex});
      return tex;
    }
  } catch (...) {
    return dummy_lut_3d;
  }
}

MetalRenderer::MetalRenderer()
    : impl_(std::make_unique<Impl>(context_)),
      vector_renderer_(create_metal_vector_renderer(context_)) {}

MetalRenderer::~MetalRenderer() { reset_pools(); }

bool MetalRenderer::valid() const noexcept {
  return context_.valid() && impl_ != nullptr && impl_->ready;
}

hal::RendererCapabilities MetalRenderer::query_capabilities() const noexcept {
  return hal::RendererCapabilities{
      kMaxTextureSize,
      kMaxTextureSize,
      kMaxLayerCount,
      std::span<const hal::PixelFormat>(kOutputFormats.data(), kOutputFormats.size()),
      std::span<const hal::TransferFunction>(kTransferFunctions.data(), kTransferFunctions.size()),
  };
}

std::chrono::nanoseconds MetalRenderer::latency() const noexcept {
  return std::chrono::nanoseconds{impl_->latency_ns.load(std::memory_order_relaxed)};
}

hal::IGpuContext& MetalRenderer::context() noexcept { return context_; }

hal::ICustomShaderRenderer* MetalRenderer::custom_shader_renderer() noexcept {
  return (valid() && impl_ != nullptr) ? impl_->custom_shader.get() : nullptr;
}

void MetalRenderer::reset_pools() noexcept {
  context_.flush_active_batch();
  reset_metal_vector_renderer(vector_renderer_.get());
  context_.clear_pools();
}

void MetalRenderer::trim_caches() noexcept {
  context_.flush_active_batch();
  trim_metal_vector_renderer(vector_renderer_.get());
  context_.trim_caches();
  if (impl_ != nullptr) {
    std::lock_guard<std::mutex> lock(impl_->lut_mutex);
    @autoreleasepool {
      impl_->lut3d_cache.clear();
    }
  }
}

MetalBatchStats MetalRenderer::batch_stats() const noexcept {
  if (impl_ == nullptr) {
    return {};
  }
  std::lock_guard<std::mutex> lock(impl_->batch_mutex);
  return impl_->stats;
}

void MetalRenderer::reset_batch_stats() noexcept {
  if (impl_ == nullptr) {
    return;
  }
  std::lock_guard<std::mutex> lock(impl_->batch_mutex);
  impl_->stats = {};
}

hal::IMaskRenderer* MetalRenderer::mask_renderer() noexcept {
  if (!valid() || impl_ == nullptr) {
    return nullptr;
  }
  try {
    std::call_once(mask_once_, [this]() { mask_ = create_mask_renderer(); });
  } catch (...) {
    return nullptr;
  }
  return mask_.get();
}

hal::IVectorRenderer* MetalRenderer::vector_renderer() noexcept {
  return (valid() && vector_renderer_ != nullptr) ? vector_renderer_.get() : nullptr;
}

}  // namespace yacut::platform::apple
