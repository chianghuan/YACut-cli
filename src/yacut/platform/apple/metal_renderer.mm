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
#include <memory>

#include "yacut/platform/apple/metal_color_convert_shaders.hpp"

namespace yacut::platform::apple {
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

}  // namespace

MetalRenderer::Impl::Impl(MetalGpuContext& ctx) {
  @autoreleasepool {
    id<MTLDevice> device = (__bridge id<MTLDevice>)ctx.native_device();
    if (device == nil) {
      return;
    }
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
    linear_sampler = [device newSamplerStateWithDescriptor:sdesc];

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
    }

    ready = (linear_sampler != nil && pso_nv12[0] != nil && pso_yuv420p[0] != nil &&
             pso_yuva[0] != nil && pso_rgb[0] != nil && pso_compose[0][0] != nil &&
             pso_compose[0][1] != nil && pso_compose[0][2] != nil && pso_nv12[1] != nil &&
             pso_yuva[1] != nil && pso_compose[1][0] != nil && pso_nv12[2] != nil &&
             pso_yuva[2] != nil && pso_compose[2][0] != nil);
  }
}

MetalRenderer::Impl::~Impl() {
  @autoreleasepool {
    for (std::size_t f = 0; f < kFormatCount; ++f) {
      pso_nv12[f] = nil;
      pso_yuv420p[f] = nil;
      pso_yuva[f] = nil;
      pso_rgb[f] = nil;
      for (std::size_t b = 0; b < 3; ++b) {
        pso_compose[f][b] = nil;
      }
    }
    linear_sampler = nil;
    library = nil;
  }
}

MetalRenderer::MetalRenderer() : impl_(std::make_unique<Impl>(context_)) {}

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

void MetalRenderer::reset_pools() noexcept { context_.clear_pools(); }

}  // namespace yacut::platform::apple
