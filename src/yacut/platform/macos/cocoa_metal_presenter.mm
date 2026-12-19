// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// macOS CAMetalLayer 零回读上屏与 HDR EDR 直通呈现（从 cocoa_window.mm 拆离）。

#include "yacut/platform/macos/cocoa_window_internal.hpp"

#import <QuartzCore/CATransaction.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>

#include "yacut/core/color_math.hpp"
#include "yacut/core/hdr_display_policy.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/platform/apple/metal_color_convert_shaders.hpp"

namespace yacut::platform::macos {

bool DesktopWindow::hdr_edr_active() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->metal_hdr_edr_active;
}

float DesktopWindow::display_edr_headroom() const noexcept {
  @autoreleasepool {
    NSWindow* win = nil;
    {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      win = impl_->window;
    }
    NSScreen* screen = (win != nil && [win screen] != nil) ? [win screen] : [NSScreen mainScreen];
    if (screen == nil) {
      return 1.0F;
    }
    CGFloat headroom = 1.0;
    if (@available(macOS 10.15, *)) {
      headroom = std::max(headroom, [screen maximumExtendedDynamicRangeColorComponentValue]);
      headroom =
          std::max(headroom, [screen maximumPotentialExtendedDynamicRangeColorComponentValue]);
    }
    return static_cast<float>(std::max<CGFloat>(1.0, headroom));
  }
}

void DesktopWindow::set_metal_output_color_lut(
    std::shared_ptr<const core::BakedColorLut3D> lut) noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->metal_pending_odt_lut = std::move(lut);
}

hal::ColorInfo DesktopWindow::metal_display_color_space() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  if (impl_->metal_hdr_edr_active) {
    return hal::ColorInfo{impl_->metal_layer_primaries, hal::TransferFunction::linear,
                          hal::MatrixCoefficients::identity, hal::ColorRange::full,
                          hal::BitDepth::float16};
  }
  return hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                        hal::MatrixCoefficients::identity, hal::ColorRange::full,
                        hal::BitDepth::bit8};
}

core::Status DesktopWindow::present_metal_texture(const void* mtl_texture,
                                                  const void* mtl_command_queue,
                                                  core::FrameRef frame, std::uint32_t rect_x,
                                                  std::uint32_t rect_y, std::uint32_t rect_w,
                                                  std::uint32_t rect_h,
                                                  std::shared_ptr<void> completion_guard,
                                                  const hal::ColorInfo& src_color) {
  if (mtl_texture == nullptr || mtl_command_queue == nullptr || rect_w == 0 || rect_h == 0) {
    return core::ErrorCode::invalid_argument;
  }

  @autoreleasepool {
    CAMetalLayer* layer = nil;
    id<MTLRenderPipelineState> pso_sdr = nil;
    id<MTLRenderPipelineState> pso_hdr = nil;
    id<MTLSamplerState> sampler = nil;
    id<MTLTexture> odt_lut_tex = nil;
    std::shared_ptr<const core::BakedColorLut3D> active_odt_lut;
    std::uint32_t vp_w = 0;
    std::uint32_t vp_h = 0;
    bool need_activate = false;
    bool enable_hdr_edr = true;
    bool prev_edr_active = false;
    hal::ColorPrimaries prev_layer_primaries = hal::ColorPrimaries::bt709;

    id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)mtl_command_queue;
    id<MTLDevice> device = [queue device];
    if (device == nil) {
      return core::ErrorCode::not_ready;
    }

    {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      if (!impl_->open || impl_->metal_layer == nil) {
        return core::ErrorCode::shutting_down;
      }
      layer = impl_->metal_layer;
      vp_w = std::max<std::uint32_t>(1, impl_->client_width);
      vp_h = std::max<std::uint32_t>(1, impl_->client_height);
      enable_hdr_edr = impl_->config.enable_hdr_edr;
      prev_edr_active = impl_->metal_hdr_edr_active;
      prev_layer_primaries = impl_->metal_layer_primaries;
      if (!impl_->metal_active) {
        impl_->metal_active = true;
        need_activate = true;
      }

      if (impl_->metal_present_pso_sdr == nil) {
        NSError* err = nil;
        NSString* src =
            [NSString stringWithUTF8String:yacut::platform::apple::kMetalPresentShaderSource];
        id<MTLLibrary> lib = [device newLibraryWithSource:src options:nil error:&err];
        if (lib != nil) {
          id<MTLFunction> vs_fn = [lib newFunctionWithName:@"mf_present_vs"];
          id<MTLFunction> fs_fn = [lib newFunctionWithName:@"mf_present_fs"];
          if (vs_fn != nil && fs_fn != nil) {
            MTLRenderPipelineDescriptor* desc = [[MTLRenderPipelineDescriptor alloc] init];
            desc.vertexFunction = vs_fn;
            desc.fragmentFunction = fs_fn;
            desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            impl_->metal_present_pso_sdr =
                [device newRenderPipelineStateWithDescriptor:desc error:&err];

            MTLRenderPipelineDescriptor* hdr_desc = [[MTLRenderPipelineDescriptor alloc] init];
            hdr_desc.vertexFunction = vs_fn;
            hdr_desc.fragmentFunction = fs_fn;
            hdr_desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
            impl_->metal_present_pso_hdr =
                [device newRenderPipelineStateWithDescriptor:hdr_desc error:&err];
          }
        }
        MTLSamplerDescriptor* sdesc = [[MTLSamplerDescriptor alloc] init];
        sdesc.minFilter = MTLSamplerMinMagFilterLinear;
        sdesc.magFilter = MTLSamplerMinMagFilterLinear;
        sdesc.sAddressMode = MTLSamplerAddressModeClampToEdge;
        sdesc.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sdesc.rAddressMode = MTLSamplerAddressModeClampToEdge;
        impl_->metal_present_sampler = [device newSamplerStateWithDescriptor:sdesc];

        MTLTextureDescriptor* ddesc = [[MTLTextureDescriptor alloc] init];
        ddesc.textureType = MTLTextureType3D;
        ddesc.pixelFormat = MTLPixelFormatRGBA32Float;
        ddesc.width = 1;
        ddesc.height = 1;
        ddesc.depth = 1;
        ddesc.usage = MTLTextureUsageShaderRead;
        ddesc.storageMode = MTLStorageModeShared;
        id<MTLTexture> dummy_tex = [device newTextureWithDescriptor:ddesc];
        if (dummy_tex != nil) {
          const float zero_rgba[4] = {0.0F, 0.0F, 0.0F, 1.0F};
          [dummy_tex replaceRegion:MTLRegionMake3D(0, 0, 0, 1, 1, 1)
                       mipmapLevel:0
                             slice:0
                         withBytes:zero_rgba
                       bytesPerRow:sizeof(zero_rgba)
                     bytesPerImage:sizeof(zero_rgba)];
          impl_->metal_dummy_odt_lut = dummy_tex;
        }
      }
      pso_sdr = impl_->metal_present_pso_sdr;
      pso_hdr = impl_->metal_present_pso_hdr;
      sampler = impl_->metal_present_sampler;
      active_odt_lut = impl_->metal_pending_odt_lut;
      if (active_odt_lut != nullptr && active_odt_lut->valid()) {
        if (impl_->metal_odt_lut_tex == nil || impl_->metal_odt_lut_hash != active_odt_lut->hash ||
            impl_->metal_odt_lut_edge != active_odt_lut->edge_size) {
          const NSUInteger edge = static_cast<NSUInteger>(active_odt_lut->edge_size);
          MTLTextureDescriptor* ldesc = [[MTLTextureDescriptor alloc] init];
          ldesc.textureType = MTLTextureType3D;
          ldesc.pixelFormat = MTLPixelFormatRGBA32Float;
          ldesc.width = edge;
          ldesc.height = edge;
          ldesc.depth = edge;
          ldesc.usage = MTLTextureUsageShaderRead;
          ldesc.storageMode = MTLStorageModeShared;
          id<MTLTexture> uploaded = [device newTextureWithDescriptor:ldesc];
          if (uploaded != nil) {
            const NSUInteger bpr = edge * 4U * sizeof(float);
            const NSUInteger bpi = bpr * edge;
            [uploaded replaceRegion:MTLRegionMake3D(0, 0, 0, edge, edge, edge)
                        mipmapLevel:0
                              slice:0
                          withBytes:active_odt_lut->rgba.data()
                        bytesPerRow:bpr
                      bytesPerImage:bpi];
            impl_->metal_odt_lut_tex = uploaded;
            impl_->metal_odt_lut_hash = active_odt_lut->hash;
            impl_->metal_odt_lut_edge = active_odt_lut->edge_size;
          }
        }
        odt_lut_tex = impl_->metal_odt_lut_tex;
      }
      if (odt_lut_tex == nil) {
        odt_lut_tex = impl_->metal_dummy_odt_lut;
        active_odt_lut.reset();
      }
    }

    if (pso_sdr == nil || sampler == nil || odt_lut_tex == nil) {
      return core::ErrorCode::render_failed;
    }

    if (layer.device != device) {
      layer.device = device;
    }

    id<MTLTexture> src_tex = (__bridge id<MTLTexture>)mtl_texture;
    const bool src_is_fp16 = (src_tex.pixelFormat == MTLPixelFormatRGBA16Float);
    const hal::PixelFormat src_pf =
        src_is_fp16 ? hal::PixelFormat::rgba16f : hal::PixelFormat::bgra8;
    const hal::ColorPrimaries eff_src_prim =
        core::color_math::effective_primaries(src_color.primaries);
    const float edr_headroom = enable_hdr_edr ? display_edr_headroom() : 1.0F;
    const bool want_edr = enable_hdr_edr && pso_hdr != nil && edr_headroom > 1.01F &&
                          core::frame_prefers_hdr_passthrough(src_pf, src_color);
    const hal::ColorPrimaries desired_layer_prim =
        want_edr ? eff_src_prim : hal::ColorPrimaries::bt709;

    if (want_edr != prev_edr_active || (want_edr && desired_layer_prim != prev_layer_primaries)) {
      CFStringRef cs_name = kCGColorSpaceSRGB;
      if (want_edr) {
        if (desired_layer_prim == hal::ColorPrimaries::bt2020) {
          cs_name = kCGColorSpaceExtendedLinearITUR_2020;
        } else if (desired_layer_prim == hal::ColorPrimaries::display_p3) {
          cs_name = kCGColorSpaceExtendedLinearDisplayP3;
        } else {
          cs_name = kCGColorSpaceExtendedLinearSRGB;
        }
      }
      [CATransaction begin];
      [CATransaction setDisableActions:YES];
      layer.pixelFormat = want_edr ? MTLPixelFormatRGBA16Float : MTLPixelFormatBGRA8Unorm;
      if (@available(macOS 10.11, *)) {
        layer.wantsExtendedDynamicRangeContent = want_edr ? YES : NO;
      }
      if (CGColorSpaceRef cs = CGColorSpaceCreateWithName(cs_name)) {
        layer.colorspace = cs;
        CGColorSpaceRelease(cs);
      }
      [CATransaction commit];

      std::lock_guard<std::mutex> lock(impl_->mutex);
      impl_->metal_hdr_edr_active = want_edr;
      impl_->metal_layer_primaries = desired_layer_prim;
    }

    if (need_activate) {
      std::weak_ptr<DesktopWindowImpl> weak = impl_;
      dispatch_async(dispatch_get_main_queue(), ^{
        auto locked = weak.lock();
        if (!locked) {
          return;
        }
        CAMetalLayer* ml = nil;
        id ov = nil;
        {
          std::lock_guard<std::mutex> lock(locked->mutex);
          if (!locked->open) {
            return;
          }
          ml = locked->metal_layer;
          ov = locked->overlay_view;
        }
        if (ml != nil) {
          ml.hidden = NO;
        }
        if (ov != nil) {
          [(NSView*)ov setNeedsDisplay:YES];
        }
      });
    }

    id<CAMetalDrawable> drawable = [layer nextDrawable];
    if (drawable == nil) {
      return {};
    }

    const bool drawable_is_fp16 = (drawable.texture.pixelFormat == MTLPixelFormatRGBA16Float);
    id<MTLRenderPipelineState> active_pso =
        (drawable_is_fp16 && pso_hdr != nil) ? pso_hdr : pso_sdr;

    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    if (cmd == nil) {
      return core::ErrorCode::render_failed;
    }

    MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = drawable.texture;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rpd];
    if (enc == nil) {
      return core::ErrorCode::render_failed;
    }

    const float x0 = static_cast<float>(rect_x) / static_cast<float>(vp_w);
    const float y0 = static_cast<float>(rect_y) / static_cast<float>(vp_h);
    const float x1 = static_cast<float>(rect_x + rect_w) / static_cast<float>(vp_w);
    const float y1 = static_cast<float>(rect_y + rect_h) / static_cast<float>(vp_h);
    const float rect_norm[4] = {x0, y0, x1, y1};

    struct PresentFragUniforms {
      std::uint32_t src_transfer = 2U;
      std::uint32_t dst_mode = 0U;
      std::uint32_t apply_gamut = 0U;
      std::uint32_t odt_shaper = 0U;
      float gamut_row0[4] = {1.0F, 0.0F, 0.0F, 0.0F};
      float gamut_row1[4] = {0.0F, 1.0F, 0.0F, 0.0F};
      float gamut_row2[4] = {0.0F, 0.0F, 1.0F, 0.0F};
      float odt_domain_min[4] = {0.0F, 0.0F, 0.0F, 0.0F};
      float odt_domain_inv_span[4] = {1.0F, 1.0F, 1.0F, 0.0F};
    } frag_u{};
    static_assert(sizeof(PresentFragUniforms) == 96);

    if (src_is_fp16 || src_color.transfer == hal::TransferFunction::linear) {
      frag_u.src_transfer = 0U;
    } else if (src_color.transfer == hal::TransferFunction::sdr) {
      frag_u.src_transfer = 1U;
    } else {
      frag_u.src_transfer = 2U;
    }
    frag_u.dst_mode = drawable_is_fp16 ? 2U : 0U;

    if (active_odt_lut != nullptr && active_odt_lut->valid()) {
      frag_u.odt_shaper = (active_odt_lut->shaper == core::ColorShaperMode::acescct) ? 1U : 0U;
      for (std::size_t i = 0; i < 3U; ++i) {
        frag_u.odt_domain_min[i] = active_odt_lut->domain_min[i];
        const float span = std::max(active_odt_lut->domain_max[i] - active_odt_lut->domain_min[i],
                                    1e-6F);
        frag_u.odt_domain_inv_span[i] = 1.0F / span;
      }
      frag_u.odt_domain_min[3] = static_cast<float>(active_odt_lut->edge_size);
    } else {
      const hal::ColorPrimaries dst_prim =
          drawable_is_fp16 ? desired_layer_prim : hal::ColorPrimaries::bt709;
      if (eff_src_prim != dst_prim) {
        const core::color_math::Mat3 gm = core::color_math::gamut_matrix(eff_src_prim, dst_prim);
        frag_u.apply_gamut = 1U;
        frag_u.gamut_row0[0] = gm.m[0][0];
        frag_u.gamut_row0[1] = gm.m[0][1];
        frag_u.gamut_row0[2] = gm.m[0][2];
        frag_u.gamut_row1[0] = gm.m[1][0];
        frag_u.gamut_row1[1] = gm.m[1][1];
        frag_u.gamut_row1[2] = gm.m[1][2];
        frag_u.gamut_row2[0] = gm.m[2][0];
        frag_u.gamut_row2[1] = gm.m[2][1];
        frag_u.gamut_row2[2] = gm.m[2][2];
      }
    }

    [enc setRenderPipelineState:active_pso];
    [enc setVertexBytes:rect_norm length:sizeof(rect_norm) atIndex:0];
    [enc setFragmentTexture:src_tex atIndex:0];
    [enc setFragmentTexture:odt_lut_tex atIndex:1];
    [enc setFragmentSamplerState:sampler atIndex:0];
    [enc setFragmentBytes:&frag_u length:sizeof(frag_u) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [enc endEncoding];

    if (frame.valid() || completion_guard != nullptr) {
      auto held_frame = std::make_shared<core::FrameRef>(std::move(frame));
      auto guard_box = std::make_shared<std::shared_ptr<void>>(std::move(completion_guard));
      [cmd addCompletedHandler:^(id<MTLCommandBuffer> completed_buffer) {
        (void)completed_buffer;
        *held_frame = core::FrameRef{};
        guard_box->reset();
      }];
    }
    [cmd presentDrawable:drawable];
    [cmd commit];
    return {};
  }
}

}  // namespace yacut::platform::macos
