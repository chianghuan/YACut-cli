// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/apple/metal_layer_presenter.hpp"

#import <CoreGraphics/CGColorSpace.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CATransaction.h>
#import <dispatch/dispatch.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>

#include "yacut/core/color_math.hpp"
#include "yacut/core/hdr_display_policy.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/platform/apple/metal_color_convert_shaders.hpp"
#include "yacut/platform/apple/metal_texture_storage.hpp"

namespace yacut::platform::apple {
namespace {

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
  std::uint32_t sub_enabled = 0U;
  std::uint32_t sub_pad0 = 0U;
  std::uint32_t sub_pad1 = 0U;
  std::uint32_t sub_pad2 = 0U;
  float sub_rect_uv[4] = {0.0F, 0.0F, 0.0F, 0.0F};
  float sub_gamut_row0[4] = {1.0F, 0.0F, 0.0F, 203.0F};
  float sub_gamut_row1[4] = {0.0F, 1.0F, 0.0F, 0.0F};
  float sub_gamut_row2[4] = {0.0F, 0.0F, 1.0F, 0.0F};
};
static_assert(sizeof(PresentFragUniforms) == 176);

}  // namespace

struct MetalLayerPresenter::Impl {
  mutable std::mutex mutex;
  CAMetalLayer* layer = nil;
  MetalLayerPresenterOptions options{};
  std::uint32_t width = 1;
  std::uint32_t height = 1;
  float edr_headroom = 1.0F;
  bool hdr_edr_active = false;
  hal::ColorPrimaries layer_primaries = hal::ColorPrimaries::bt709;

  // 主线程层配置镜像与代际号：渲染线程仅更新目标值并异步投递主队列，
  // 所有 CAMetalLayer 属性修改与 CATransaction 严格收口在主线程执行。
  id<MTLDevice> desired_device = nil;
  id<MTLDevice> applied_device = nil;
  bool applied_edr_active = false;
  hal::ColorPrimaries applied_layer_primaries = hal::ColorPrimaries::bt709;
  std::uint64_t layer_config_gen = 0;
  bool layer_config_pending = false;

  id<MTLRenderPipelineState> pso_sdr = nil;
  id<MTLRenderPipelineState> pso_hdr = nil;
  id<MTLSamplerState> sampler = nil;
  id<MTLTexture> dummy_odt_lut = nil;
  id<MTLTexture> dummy_sub_tex = nil;
  id<MTLTexture> dummy_black_tex = nil;
  id<MTLTexture> sub_upload_tex = nil;
  std::uint64_t sub_upload_gen = 0;
  id<MTLTexture> odt_lut_tex = nil;
  std::uint64_t odt_lut_hash = 0;
  std::uint32_t odt_lut_edge = 0;
  std::shared_ptr<const core::BakedColorLut3D> pending_odt_lut;

  static void apply_layer_config_main_thread(const std::shared_ptr<Impl>& impl) noexcept {
    if (!impl) {
      return;
    }
    @autoreleasepool {
      for (;;) {
        CAMetalLayer* target_layer = nil;
        id<MTLDevice> target_device = nil;
        bool edr_active = false;
        hal::ColorPrimaries prim = hal::ColorPrimaries::bt709;
        std::uint64_t observed_gen = 0;
        {
          std::lock_guard<std::mutex> lock(impl->mutex);
          impl->layer_config_pending = false;
          if (impl->layer == nil) {
            return;
          }
          target_layer = impl->layer;
          target_device = impl->desired_device;
          edr_active = impl->hdr_edr_active && impl->edr_headroom > 1.01F;
          if (!edr_active && impl->hdr_edr_active) {
            impl->hdr_edr_active = false;
            impl->layer_primaries = hal::ColorPrimaries::bt709;
          }
          prim = edr_active ? impl->layer_primaries : hal::ColorPrimaries::bt709;
          observed_gen = impl->layer_config_gen;
        }

        if (target_device == nil) {
          target_device = target_layer.device;
          if (target_device == nil) {
            target_device = MTLCreateSystemDefaultDevice();
          }
        }

        CFStringRef cs_name = kCGColorSpaceSRGB;
        if (edr_active) {
          if (prim == hal::ColorPrimaries::bt2020) {
            cs_name = kCGColorSpaceExtendedLinearITUR_2020;
          } else if (prim == hal::ColorPrimaries::display_p3) {
            cs_name = kCGColorSpaceExtendedLinearDisplayP3;
          } else {
            cs_name = kCGColorSpaceExtendedLinearSRGB;
          }
        }

        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        if (target_device != nil && target_layer.device != target_device) {
          target_layer.device = target_device;
        }
        const MTLPixelFormat target_pf =
            edr_active ? MTLPixelFormatRGBA16Float : MTLPixelFormatBGRA8Unorm;
        if (target_layer.pixelFormat != target_pf) {
          target_layer.pixelFormat = target_pf;
        }
        if (@available(macOS 10.11, iOS 16.0, *)) {
          const BOOL want_edr_flag = edr_active ? YES : NO;
          if (target_layer.wantsExtendedDynamicRangeContent != want_edr_flag) {
            target_layer.wantsExtendedDynamicRangeContent = want_edr_flag;
          }
        }
        if (CGColorSpaceRef cs = CGColorSpaceCreateWithName(cs_name)) {
          target_layer.colorspace = cs;
          CGColorSpaceRelease(cs);
        }
        [CATransaction commit];

        id<MTLDevice> actual_device = target_layer.device;
        bool need_retry = false;
        {
          std::lock_guard<std::mutex> lock(impl->mutex);
          if (impl->layer == target_layer) {
            impl->applied_device = actual_device;
            impl->applied_edr_active = edr_active;
            impl->applied_layer_primaries = prim;
            if (impl->layer_config_gen != observed_gen && !impl->layer_config_pending) {
              need_retry = true;
            }
          }
        }
        if (!need_retry) {
          return;
        }
      }
    }
  }

  static void schedule_layer_config_on_main(const std::shared_ptr<Impl>& impl) noexcept {
    if (!impl) {
      return;
    }
    if ([NSThread isMainThread]) {
      apply_layer_config_main_thread(impl);
      return;
    }
    bool should_dispatch = false;
    {
      std::lock_guard<std::mutex> lock(impl->mutex);
      if (impl->layer != nil && !impl->layer_config_pending) {
        impl->layer_config_pending = true;
        should_dispatch = true;
      }
    }
    if (should_dispatch) {
      std::weak_ptr<Impl> weak_impl = impl;
      dispatch_async(dispatch_get_main_queue(), ^{
        if (auto locked = weak_impl.lock()) {
          apply_layer_config_main_thread(locked);
        }
      });
    }
  }
};

MetalLayerPresenter::MetalLayerPresenter(void* ca_metal_layer,
                                         MetalLayerPresenterOptions options)
    : impl_(std::make_shared<Impl>()) {
  impl_->layer = (__bridge CAMetalLayer*)ca_metal_layer;
  impl_->options = options;
  if (impl_->layer != nil) {
    if ([NSThread isMainThread]) {
      @autoreleasepool {
        if (impl_->layer.device == nil) {
          id<MTLDevice> default_dev = MTLCreateSystemDefaultDevice();
          if (default_dev != nil) {
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            impl_->layer.device = default_dev;
            [CATransaction commit];
          }
        }
        impl_->applied_device = impl_->layer.device;
        impl_->desired_device = impl_->applied_device;
      }
    } else {
      Impl::schedule_layer_config_on_main(impl_);
    }
  }
}

MetalLayerPresenter::~MetalLayerPresenter() { detach(); }

bool MetalLayerPresenter::valid() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->layer != nil;
}

void MetalLayerPresenter::set_drawable_size(std::uint32_t width, std::uint32_t height) noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->width = std::max<std::uint32_t>(1U, width);
  impl_->height = std::max<std::uint32_t>(1U, height);
}

void MetalLayerPresenter::set_device(const void* mtl_device) noexcept {
  if (mtl_device == nullptr) {
    return;
  }
  id<MTLDevice> dev = (__bridge id<MTLDevice>)mtl_device;
  bool need_apply = false;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->layer == nil) {
      return;
    }
    if (impl_->desired_device != dev || impl_->applied_device != dev) {
      impl_->desired_device = dev;
      ++impl_->layer_config_gen;
      need_apply = true;
    }
  }
  if (need_apply) {
    Impl::schedule_layer_config_on_main(impl_);
  }
}

void MetalLayerPresenter::set_display_edr_headroom(float headroom) noexcept {
  const float clamped = std::max(1.0F, headroom);
  bool need_apply = false;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->edr_headroom = clamped;
    if (impl_->hdr_edr_active && clamped <= 1.01F && impl_->layer != nil) {
      impl_->hdr_edr_active = false;
      impl_->layer_primaries = hal::ColorPrimaries::bt709;
      ++impl_->layer_config_gen;
      need_apply = true;
    }
  }
  if (need_apply) {
    Impl::schedule_layer_config_on_main(impl_);
  }
}

void MetalLayerPresenter::refresh_display_colorspace() noexcept {
  bool has_layer = false;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->layer == nil) {
      return;
    }
    has_layer = true;
    if (impl_->hdr_edr_active && impl_->edr_headroom <= 1.01F) {
      impl_->hdr_edr_active = false;
      impl_->layer_primaries = hal::ColorPrimaries::bt709;
    }
    ++impl_->layer_config_gen;
  }
  if (has_layer) {
    Impl::schedule_layer_config_on_main(impl_);
  }
}

void MetalLayerPresenter::set_output_color_lut(
    std::shared_ptr<const core::BakedColorLut3D> lut) noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->pending_odt_lut = std::move(lut);
}

bool MetalLayerPresenter::hdr_edr_active() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->hdr_edr_active;
}

hal::ColorInfo MetalLayerPresenter::display_color_space() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  if (impl_->hdr_edr_active) {
    return hal::ColorInfo{impl_->layer_primaries, hal::TransferFunction::linear,
                          hal::MatrixCoefficients::identity, hal::ColorRange::full,
                          hal::BitDepth::float16};
  }
  return hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                        hal::MatrixCoefficients::identity, hal::ColorRange::full,
                        hal::BitDepth::bit8};
}

void MetalLayerPresenter::detach() noexcept {
  CAMetalLayer* detached_layer = nil;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    detached_layer = impl_->layer;
    impl_->layer = nil;
    impl_->desired_device = nil;
    impl_->applied_device = nil;
    impl_->applied_edr_active = false;
    impl_->applied_layer_primaries = hal::ColorPrimaries::bt709;
    ++impl_->layer_config_gen;
    impl_->pso_sdr = nil;
    impl_->pso_hdr = nil;
    impl_->sampler = nil;
    impl_->dummy_odt_lut = nil;
    impl_->dummy_sub_tex = nil;
    impl_->dummy_black_tex = nil;
    impl_->sub_upload_tex = nil;
    impl_->sub_upload_gen = 0;
    impl_->odt_lut_tex = nil;
    impl_->odt_lut_hash = 0;
    impl_->odt_lut_edge = 0;
    impl_->pending_odt_lut.reset();
    impl_->hdr_edr_active = false;
    impl_->layer_primaries = hal::ColorPrimaries::bt709;
  }
  if (detached_layer != nil && ![NSThread isMainThread]) {
    dispatch_async(dispatch_get_main_queue(), ^{
      (void)detached_layer;
    });
  }
}

core::Status MetalLayerPresenter::present_texture(
    const void* mtl_texture, const void* mtl_command_queue, core::FrameRef frame,
    std::uint32_t rect_x, std::uint32_t rect_y, std::uint32_t rect_w, std::uint32_t rect_h,
    std::shared_ptr<void> completion_guard, const hal::ColorInfo& src_color,
    const hal::SubtitleOverlayDesc* subtitle_overlay) {
  const bool sub_requested = (subtitle_overlay != nullptr && subtitle_overlay->valid());
  if ((mtl_texture == nullptr && !sub_requested) || mtl_command_queue == nullptr || rect_w == 0U ||
      rect_h == 0U) {
    return core::ErrorCode::invalid_argument;
  }

  @autoreleasepool {
    CAMetalLayer* layer = nil;
    id<MTLRenderPipelineState> pso_sdr = nil;
    id<MTLRenderPipelineState> pso_hdr = nil;
    id<MTLSamplerState> sampler = nil;
    id<MTLTexture> odt_lut_tex = nil;
    id<MTLTexture> sub_tex = nil;
    id<MTLTexture> dummy_black_tex = nil;
    core::FrameRef held_sub_frame;
    std::shared_ptr<const core::BakedColorLut3D> active_odt_lut;
    std::uint32_t vp_w = 1;
    std::uint32_t vp_h = 1;
    float edr_headroom = 1.0F;
    bool enable_hdr_edr = true;
    bool prev_edr_active = false;
    bool sub_bound = false;
    hal::ColorPrimaries prev_layer_primaries = hal::ColorPrimaries::bt709;
    id<MTLDevice> desired_device = nil;
    id<MTLDevice> applied_device = nil;
    hal::ColorPrimaries applied_layer_primaries = hal::ColorPrimaries::bt709;

    id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)mtl_command_queue;
    id<MTLDevice> device = [queue device];
    if (device == nil) {
      return core::ErrorCode::not_ready;
    }

    {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      if (impl_->layer == nil) {
        return core::ErrorCode::shutting_down;
      }
      layer = impl_->layer;
      vp_w = std::max<std::uint32_t>(1U, impl_->width);
      vp_h = std::max<std::uint32_t>(1U, impl_->height);
      edr_headroom = impl_->edr_headroom;
      enable_hdr_edr = impl_->options.enable_hdr_edr;
      prev_edr_active = impl_->hdr_edr_active;
      prev_layer_primaries = impl_->layer_primaries;
      desired_device = impl_->desired_device;
      applied_device = impl_->applied_device;
      applied_layer_primaries = impl_->applied_layer_primaries;

      if (impl_->pso_sdr == nil) {
        NSError* err = nil;
        NSString* src = [NSString stringWithUTF8String:kMetalPresentShaderSource];
        id<MTLLibrary> lib = [device newLibraryWithSource:src options:nil error:&err];
        if (lib != nil) {
          id<MTLFunction> vs_fn = [lib newFunctionWithName:@"mf_present_vs"];
          id<MTLFunction> fs_fn = [lib newFunctionWithName:@"mf_present_fs"];
          if (vs_fn != nil && fs_fn != nil) {
            MTLRenderPipelineDescriptor* desc = [[MTLRenderPipelineDescriptor alloc] init];
            desc.vertexFunction = vs_fn;
            desc.fragmentFunction = fs_fn;
            desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            impl_->pso_sdr = [device newRenderPipelineStateWithDescriptor:desc error:&err];

            MTLRenderPipelineDescriptor* hdr_desc = [[MTLRenderPipelineDescriptor alloc] init];
            hdr_desc.vertexFunction = vs_fn;
            hdr_desc.fragmentFunction = fs_fn;
            hdr_desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
            impl_->pso_hdr = [device newRenderPipelineStateWithDescriptor:hdr_desc error:&err];
          }
        }
        MTLSamplerDescriptor* sdesc = [[MTLSamplerDescriptor alloc] init];
        sdesc.minFilter = MTLSamplerMinMagFilterLinear;
        sdesc.magFilter = MTLSamplerMinMagFilterLinear;
        sdesc.sAddressMode = MTLSamplerAddressModeClampToEdge;
        sdesc.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sdesc.rAddressMode = MTLSamplerAddressModeClampToEdge;
        impl_->sampler = [device newSamplerStateWithDescriptor:sdesc];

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
          impl_->dummy_odt_lut = dummy_tex;
        }

        MTLTextureDescriptor* tdesc2d =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                               width:1
                                                              height:1
                                                           mipmapped:NO];
        tdesc2d.usage = MTLTextureUsageShaderRead;
        tdesc2d.storageMode = MTLStorageModeShared;
        id<MTLTexture> dsub = [device newTextureWithDescriptor:tdesc2d];
        if (dsub != nil) {
          const std::uint8_t zero_sub[4] = {0, 0, 0, 0};
          [dsub replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:zero_sub bytesPerRow:4];
          impl_->dummy_sub_tex = dsub;
        }
        id<MTLTexture> dblk = [device newTextureWithDescriptor:tdesc2d];
        if (dblk != nil) {
          const std::uint8_t blk[4] = {0, 0, 0, 255};
          [dblk replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:blk bytesPerRow:4];
          impl_->dummy_black_tex = dblk;
        }
      }

      pso_sdr = impl_->pso_sdr;
      pso_hdr = impl_->pso_hdr;
      sampler = impl_->sampler;
      active_odt_lut = impl_->pending_odt_lut;
      if (active_odt_lut != nullptr && active_odt_lut->valid()) {
        if (impl_->odt_lut_tex == nil || impl_->odt_lut_hash != active_odt_lut->hash ||
            impl_->odt_lut_edge != active_odt_lut->edge_size) {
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
            impl_->odt_lut_tex = uploaded;
            impl_->odt_lut_hash = active_odt_lut->hash;
            impl_->odt_lut_edge = active_odt_lut->edge_size;
          }
        }
        odt_lut_tex = impl_->odt_lut_tex;
      }
      if (odt_lut_tex == nil) {
        odt_lut_tex = impl_->dummy_odt_lut;
        active_odt_lut.reset();
      }
      dummy_black_tex = impl_->dummy_black_tex;
      sub_tex = impl_->dummy_sub_tex;
      if (sub_requested) {
        const std::uint8_t* upload_ptr = nullptr;
        std::uint32_t upload_w = 0;
        std::uint32_t upload_h = 0;
        std::size_t upload_stride = 0;
        hal::PixelFormat upload_fmt = hal::PixelFormat::rgba8;
        if (subtitle_overlay->texture.valid()) {
          const auto* gtex = subtitle_overlay->texture.as<hal::GpuTexture>();
          if (gtex != nullptr && gtex->kind == hal::TextureKind::native_texture) {
            const auto* st =
                hal::texture_storage_cast<MetalTextureStorage>(subtitle_overlay->texture.payload());
            if (st != nullptr && st->plane_count > 0 && st->planes[0] != nil) {
              sub_tex = st->planes[0];
              held_sub_frame = subtitle_overlay->texture;
            }
          } else if (gtex != nullptr && gtex->kind == hal::TextureKind::cpu_buffer &&
                     gtex->native_texture != nullptr) {
            upload_ptr = static_cast<const std::uint8_t*>(gtex->native_texture);
            upload_w = gtex->width;
            upload_h = gtex->height;
            upload_stride = static_cast<std::size_t>(upload_w) * 4U;
            upload_fmt = gtex->format;
          }
        } else if (subtitle_overlay->cpu_pixels != nullptr) {
          upload_ptr = subtitle_overlay->cpu_pixels;
          upload_w = subtitle_overlay->src_width;
          upload_h = subtitle_overlay->src_height;
          upload_stride = subtitle_overlay->src_stride == 0
                              ? (static_cast<std::size_t>(upload_w) * 4U)
                              : subtitle_overlay->src_stride;
          upload_fmt = subtitle_overlay->format;
        }
        if (upload_ptr != nullptr && upload_w > 0 && upload_h > 0) {
          const MTLPixelFormat mtl_fmt = (upload_fmt == hal::PixelFormat::bgra8)
                                             ? MTLPixelFormatBGRA8Unorm
                                             : MTLPixelFormatRGBA8Unorm;
          const bool cached = (subtitle_overlay->generation != 0 &&
                               impl_->sub_upload_gen == subtitle_overlay->generation &&
                               impl_->sub_upload_tex != nil &&
                               impl_->sub_upload_tex.width == upload_w &&
                               impl_->sub_upload_tex.height == upload_h &&
                               impl_->sub_upload_tex.pixelFormat == mtl_fmt);
          if (!cached) {
            if (impl_->sub_upload_tex == nil || impl_->sub_upload_tex.width != upload_w ||
                impl_->sub_upload_tex.height != upload_h ||
                impl_->sub_upload_tex.pixelFormat != mtl_fmt) {
              MTLTextureDescriptor* sdesc =
                  [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:mtl_fmt
                                                                     width:upload_w
                                                                    height:upload_h
                                                                 mipmapped:NO];
              sdesc.usage = MTLTextureUsageShaderRead;
              sdesc.storageMode = MTLStorageModeShared;
              impl_->sub_upload_tex = [device newTextureWithDescriptor:sdesc];
            }
            if (impl_->sub_upload_tex != nil) {
              [impl_->sub_upload_tex replaceRegion:MTLRegionMake2D(0, 0, upload_w, upload_h)
                                       mipmapLevel:0
                                         withBytes:upload_ptr
                                       bytesPerRow:upload_stride];
              impl_->sub_upload_gen = subtitle_overlay->generation;
            }
          }
          if (impl_->sub_upload_tex != nil) {
            sub_tex = impl_->sub_upload_tex;
          }
        }
      }
      sub_bound = (sub_requested && sub_tex != nil && sub_tex != impl_->dummy_sub_tex);
    }

    if (pso_sdr == nil || sampler == nil || odt_lut_tex == nil || sub_tex == nil ||
        dummy_black_tex == nil) {
      return core::ErrorCode::render_failed;
    }

    const bool has_video = (mtl_texture != nullptr);
    id<MTLTexture> src_tex =
        has_video ? (__bridge id<MTLTexture>)mtl_texture : dummy_black_tex;
    const bool src_is_fp16 = (src_tex.pixelFormat == MTLPixelFormatRGBA16Float);
    const hal::PixelFormat src_pf =
        src_is_fp16 ? hal::PixelFormat::rgba16f : hal::PixelFormat::bgra8;
    const hal::ColorPrimaries eff_src_prim =
        core::color_math::effective_primaries(src_color.primaries);
    const bool want_edr = enable_hdr_edr && pso_hdr != nil && edr_headroom > 1.01F &&
                          core::frame_prefers_hdr_passthrough(src_pf, src_color);
    const hal::ColorPrimaries desired_layer_prim =
        want_edr ? eff_src_prim : hal::ColorPrimaries::bt709;

    const bool need_device_sync = (desired_device != device || applied_device != device);
    const bool need_color_sync =
        (want_edr != prev_edr_active || (want_edr && desired_layer_prim != prev_layer_primaries));
    if (need_device_sync || need_color_sync) {
      {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->layer == nil) {
          return core::ErrorCode::shutting_down;
        }
        impl_->desired_device = device;
        impl_->hdr_edr_active = want_edr;
        impl_->layer_primaries = desired_layer_prim;
        ++impl_->layer_config_gen;
      }
      Impl::schedule_layer_config_on_main(impl_);
      {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        applied_device = impl_->applied_device;
        applied_layer_primaries = impl_->applied_layer_primaries;
      }
    }

    // CAMetalLayer.device 尚未在主线程绑定到目标 MTLDevice 时静默跳过该帧，
    // 绝不在渲染线程直接修改 CAMetalLayer 属性或向未绑定设备的 layer 申请 drawable。
    if (applied_device != device) {
      return {};
    }

    if ([NSThread isMainThread]) {
      const CGSize drawable_size = layer.drawableSize;
      if (drawable_size.width <= 0.0 || drawable_size.height <= 0.0) {
        return {};
      }
    }

    id<CAMetalDrawable> drawable = [layer nextDrawable];
    if (drawable == nil || drawable.texture == nil) {
      // 退后台瞬间或高负载抢占时静默跳过本帧，不作为 render_failed 终止播放。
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

    PresentFragUniforms frag_u{};
    if (src_is_fp16 || src_color.transfer == hal::TransferFunction::linear) {
      frag_u.src_transfer = 0U;
    } else if (src_color.transfer == hal::TransferFunction::sdr) {
      frag_u.src_transfer = 1U;
    } else {
      frag_u.src_transfer = 2U;
    }
    frag_u.dst_mode = drawable_is_fp16 ? 2U : 0U;

    const hal::ColorPrimaries dst_prim =
        drawable_is_fp16 ? applied_layer_primaries : hal::ColorPrimaries::bt709;
    if (has_video && active_odt_lut != nullptr && active_odt_lut->valid()) {
      frag_u.odt_shaper = (active_odt_lut->shaper == core::ColorShaperMode::acescct) ? 1U : 0U;
      for (std::size_t i = 0; i < 3U; ++i) {
        frag_u.odt_domain_min[i] = active_odt_lut->domain_min[i];
        const float span =
            std::max(active_odt_lut->domain_max[i] - active_odt_lut->domain_min[i], 1e-6F);
        frag_u.odt_domain_inv_span[i] = 1.0F / span;
      }
      frag_u.odt_domain_min[3] = static_cast<float>(active_odt_lut->edge_size);
    } else if (has_video) {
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
    if (sub_bound) {
      const float canvas_w = static_cast<float>(
          (has_video && src_tex.width > 0) ? src_tex.width : rect_w);
      const float canvas_h = static_cast<float>(
          (has_video && src_tex.height > 0) ? src_tex.height : rect_h);
      frag_u.sub_enabled = 1U;
      frag_u.sub_rect_uv[0] = static_cast<float>(subtitle_overlay->dst_x) / canvas_w;
      frag_u.sub_rect_uv[1] = static_cast<float>(subtitle_overlay->dst_y) / canvas_h;
      frag_u.sub_rect_uv[2] =
          static_cast<float>(subtitle_overlay->effective_dst_width()) / canvas_w;
      frag_u.sub_rect_uv[3] =
          static_cast<float>(subtitle_overlay->effective_dst_height()) / canvas_h;
      const core::color_math::Mat3 sm =
          core::color_math::gamut_matrix(hal::ColorPrimaries::bt709, dst_prim);
      for (int i = 0; i < 3; ++i) {
        frag_u.sub_gamut_row0[i] = sm.m[0][i];
        frag_u.sub_gamut_row1[i] = sm.m[1][i];
        frag_u.sub_gamut_row2[i] = sm.m[2][i];
      }
      frag_u.sub_gamut_row0[3] = subtitle_overlay->reference_white_nits;
    }

    [enc setRenderPipelineState:active_pso];
    [enc setVertexBytes:rect_norm length:sizeof(rect_norm) atIndex:0];
    [enc setFragmentTexture:src_tex atIndex:0];
    [enc setFragmentTexture:odt_lut_tex atIndex:1];
    [enc setFragmentTexture:sub_tex atIndex:2];
    [enc setFragmentSamplerState:sampler atIndex:0];
    [enc setFragmentBytes:&frag_u length:sizeof(frag_u) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [enc endEncoding];

    if (frame.valid() || held_sub_frame.valid() || completion_guard != nullptr) {
      auto held_frame = std::make_shared<core::FrameRef>(std::move(frame));
      auto held_sub = std::make_shared<core::FrameRef>(std::move(held_sub_frame));
      auto guard_box = std::make_shared<std::shared_ptr<void>>(std::move(completion_guard));
      [cmd addCompletedHandler:^(id<MTLCommandBuffer> completed_buffer) {
        (void)completed_buffer;
        *held_frame = core::FrameRef{};
        *held_sub = core::FrameRef{};
        guard_box->reset();
      }];
    }
    [cmd presentDrawable:drawable];
    [cmd commit];
    return {};
  }
}

}  // namespace yacut::platform::apple
