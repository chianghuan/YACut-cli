// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/ios/ios_video_surface.hpp"

#import <CoreGraphics/CGColorSpace.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CATransaction.h>
#import <UIKit/UIKit.h>
#import <dispatch/dispatch.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>

#include "yacut/platform/apple/metal_gpu_context.hpp"
#include "yacut/platform/apple/metal_layer_presenter.hpp"

namespace yacut::platform::ios {
namespace {

float query_screen_edr_headroom() noexcept {
  @autoreleasepool {
    if (@available(iOS 16.0, *)) {
      UIScreen* screen = [UIScreen mainScreen];
      if (screen != nil) {
        const CGFloat cur = screen.currentEDRHeadroom;
        const CGFloat pot = screen.potentialEDRHeadroom;
        return static_cast<float>(std::max<CGFloat>(1.0, std::max(cur, pot)));
      }
    }
    return 1.0F;
  }
}

}  // namespace

struct IosVideoSurface::Impl {
  mutable std::mutex state_mutex;
  // 串行化 present 提交与后台门控切换，保证 set_backgrounded(true) 返回后零新 Metal 提交。
  std::mutex submit_mutex;

  CAMetalLayer* layer = nil;
  std::shared_ptr<apple::MetalLayerPresenter> presenter;
  std::shared_ptr<const core::BakedColorLut3D> output_color_lut;
  std::shared_ptr<hal::IRenderer> attached_renderer;
  apple::MetalGpuContext* metal_ctx = nullptr;
  id<MTLTexture> cpu_upload_tex = nil;

  std::uint32_t width = 1;
  std::uint32_t height = 1;
  std::uint64_t layer_binding_gen = 0;
  core::FillMode fill_mode = core::FillMode::aspect_fit;
  bool enable_hdr_edr = true;
  bool has_explicit_headroom = false;
  float explicit_headroom = 1.0F;
  std::atomic<float> cached_edr_headroom{1.0F};
  bool use_metal = false;
  core::PresentRect last_rect{};
  std::uint64_t presented = 0;

  std::atomic<bool> backgrounded{false};
  std::atomic<bool> explicit_background_set{false};
  id<NSObject> resign_observer = nil;
  id<NSObject> bg_observer = nil;
  id<NSObject> active_observer = nil;

  void remove_observers() noexcept {
    @autoreleasepool {
      NSNotificationCenter* nc = [NSNotificationCenter defaultCenter];
      if (resign_observer != nil) {
        [nc removeObserver:resign_observer];
        resign_observer = nil;
      }
      if (bg_observer != nil) {
        [nc removeObserver:bg_observer];
        bg_observer = nil;
      }
      if (active_observer != nil) {
        [nc removeObserver:active_observer];
        active_observer = nil;
      }
    }
  }

  static void configure_layer_main_thread(const std::shared_ptr<Impl>& impl,
                                          CAMetalLayer* target_layer,
                                          std::uint64_t expected_binding_gen,
                                          bool full_init) noexcept {
    if (!impl || target_layer == nil) {
      return;
    }
    @autoreleasepool {
      std::uint32_t w = 1;
      std::uint32_t h = 1;
      std::shared_ptr<apple::MetalLayerPresenter> pres;
      {
        std::lock_guard<std::mutex> lock(impl->state_mutex);
        if (impl->layer != target_layer || impl->layer_binding_gen != expected_binding_gen) {
          return;
        }
        w = std::max<std::uint32_t>(1U, impl->width);
        h = std::max<std::uint32_t>(1U, impl->height);
        pres = impl->presenter;
      }

      [CATransaction begin];
      [CATransaction setDisableActions:YES];
      if (full_init) {
        if (target_layer.device == nil) {
          if (id<MTLDevice> default_dev = MTLCreateSystemDefaultDevice()) {
            target_layer.device = default_dev;
          }
        }
        target_layer.framebufferOnly = YES;
        if (pres == nullptr || !pres->hdr_edr_active()) {
          target_layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
          if (CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB)) {
            target_layer.colorspace = srgb;
            CGColorSpaceRelease(srgb);
          }
        }
      }
      target_layer.drawableSize = CGSizeMake(static_cast<CGFloat>(w), static_cast<CGFloat>(h));
      [CATransaction commit];
    }
  }

  static void schedule_layer_config_on_main(const std::shared_ptr<Impl>& impl,
                                            CAMetalLayer* target_layer,
                                            std::uint64_t expected_binding_gen,
                                            bool full_init) noexcept {
    if (!impl || target_layer == nil) {
      return;
    }
    if ([NSThread isMainThread]) {
      configure_layer_main_thread(impl, target_layer, expected_binding_gen, full_init);
      return;
    }
    std::weak_ptr<Impl> weak_impl = impl;
    dispatch_async(dispatch_get_main_queue(), ^{
      if (auto locked = weak_impl.lock()) {
        configure_layer_main_thread(locked, target_layer, expected_binding_gen, full_init);
      }
    });
  }

  static void refresh_screen_state_main_thread(const std::shared_ptr<Impl>& impl,
                                               bool check_initial_background) noexcept {
    if (!impl) {
      return;
    }
    @autoreleasepool {
      if (check_initial_background &&
          !impl->explicit_background_set.load(std::memory_order_acquire)) {
        const bool already_bg =
            ([UIApplication sharedApplication].applicationState == UIApplicationStateBackground);
        if (already_bg) {
          impl->backgrounded.store(true, std::memory_order_release);
        }
      }
      const float headroom = query_screen_edr_headroom();
      impl->cached_edr_headroom.store(headroom, std::memory_order_release);

      std::shared_ptr<apple::MetalLayerPresenter> pres;
      bool refresh_edr = false;
      {
        std::lock_guard<std::mutex> lock(impl->state_mutex);
        pres = impl->presenter;
        refresh_edr = impl->enable_hdr_edr && !impl->has_explicit_headroom;
      }
      if (pres != nullptr && refresh_edr) {
        pres->set_display_edr_headroom(headroom);
      }
    }
  }

  static void schedule_screen_state_refresh_on_main(
      const std::shared_ptr<Impl>& impl, bool check_initial_background = false) noexcept {
    if (!impl) {
      return;
    }
    if ([NSThread isMainThread]) {
      refresh_screen_state_main_thread(impl, check_initial_background);
      return;
    }
    std::weak_ptr<Impl> weak_impl = impl;
    dispatch_async(dispatch_get_main_queue(), ^{
      if (auto locked = weak_impl.lock()) {
        refresh_screen_state_main_thread(locked, check_initial_background);
      }
    });
  }
};

IosVideoSurface::IosVideoSurface(IosSurfaceConfig config) : impl_(std::make_shared<Impl>()) {
  @autoreleasepool {
    impl_->width = std::max<std::uint32_t>(1U, config.width);
    impl_->height = std::max<std::uint32_t>(1U, config.height);
    impl_->fill_mode = config.fill_mode;
    impl_->enable_hdr_edr = config.enable_hdr_edr;
    impl_->layer = (__bridge CAMetalLayer*)config.ca_metal_layer;
    impl_->layer_binding_gen = 1U;

    if (impl_->layer != nil) {
      // 先于 presenter 投递基础层配置到主队列（FIFO 串行队列保证先完成初始化再应用 EDR/Device）。
      Impl::schedule_layer_config_on_main(impl_, impl_->layer, impl_->layer_binding_gen,
                                          /*full_init=*/true);
      apple::MetalLayerPresenterOptions opts{};
      opts.enable_hdr_edr = config.enable_hdr_edr;
      impl_->presenter = std::make_shared<apple::MetalLayerPresenter>(config.ca_metal_layer, opts);
      impl_->presenter->set_drawable_size(impl_->width, impl_->height);
    }

    Impl::schedule_screen_state_refresh_on_main(impl_, /*check_initial_background=*/true);

    // 监听 App 前后台切换：退到后台时立即阻断 Metal 提交，防止 iOS 后台访问 GPU 触发 SIGKILL；
    // 仅在真正进入后台（DidEnterBackground）阻断，避免系统相册/权限弹窗（WillResignActive）导致丢帧。
    std::weak_ptr<Impl> weak_impl = impl_;
    NSNotificationCenter* nc = [NSNotificationCenter defaultCenter];
    impl_->bg_observer = [nc addObserverForName:UIApplicationDidEnterBackgroundNotification
                                         object:nil
                                          queue:nil
                                     usingBlock:^(NSNotification* /*note*/) {
                                       auto locked = weak_impl.lock();
                                       if (!locked) {
                                         return;
                                       }
                                       locked->backgrounded.store(true, std::memory_order_release);
                                       std::lock_guard<std::mutex> slock(locked->submit_mutex);
                                       std::lock_guard<std::mutex> lock(locked->state_mutex);
                                       locked->cpu_upload_tex = nil;
                                     }];
    impl_->resign_observer = [nc addObserverForName:UIApplicationWillEnterForegroundNotification
                                             object:nil
                                              queue:nil
                                         usingBlock:^(NSNotification* /*note*/) {
                                           auto locked = weak_impl.lock();
                                           if (!locked) {
                                             return;
                                           }
                                           locked->backgrounded.store(false, std::memory_order_release);
                                           Impl::schedule_screen_state_refresh_on_main(locked);
                                         }];
    impl_->active_observer = [nc addObserverForName:UIApplicationDidBecomeActiveNotification
                                             object:nil
                                              queue:nil
                                         usingBlock:^(NSNotification* /*note*/) {
                                           auto locked = weak_impl.lock();
                                           if (!locked) {
                                             return;
                                           }
                                           locked->backgrounded.store(false, std::memory_order_release);
                                           Impl::schedule_screen_state_refresh_on_main(locked);
                                         }];
  }
}

IosVideoSurface::~IosVideoSurface() {
  impl_->remove_observers();
  detach_renderer();
  CAMetalLayer* detached_layer = nil;
  {
    std::lock_guard<std::mutex> slock(impl_->submit_mutex);
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    ++impl_->layer_binding_gen;
    if (impl_->presenter != nullptr) {
      impl_->presenter->detach();
      impl_->presenter.reset();
    }
    impl_->cpu_upload_tex = nil;
    detached_layer = impl_->layer;
    impl_->layer = nil;
  }
  if (detached_layer != nil && ![NSThread isMainThread]) {
    dispatch_async(dispatch_get_main_queue(), ^{
      (void)detached_layer;
    });
  }
}

void IosVideoSurface::set_drawable_size(std::uint32_t width_px, std::uint32_t height_px) noexcept {
  const std::uint32_t w = std::max<std::uint32_t>(1U, width_px);
  const std::uint32_t h = std::max<std::uint32_t>(1U, height_px);
  CAMetalLayer* ml = nil;
  std::uint64_t binding_gen = 0;
  std::shared_ptr<apple::MetalLayerPresenter> pres;
  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    impl_->width = w;
    impl_->height = h;
    ml = impl_->layer;
    binding_gen = impl_->layer_binding_gen;
    pres = impl_->presenter;
  }
  if (pres != nullptr) {
    pres->set_drawable_size(w, h);
  }
  if (ml != nil) {
    Impl::schedule_layer_config_on_main(impl_, ml, binding_gen, /*full_init=*/false);
  }
}

void IosVideoSurface::set_display_edr_headroom(float headroom) noexcept {
  std::shared_ptr<apple::MetalLayerPresenter> pres;
  const float clamped = std::max(1.0F, headroom);
  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    impl_->has_explicit_headroom = true;
    impl_->explicit_headroom = clamped;
    pres = impl_->presenter;
  }
  if (pres != nullptr) {
    pres->set_display_edr_headroom(clamped);
  }
}

void IosVideoSurface::set_backgrounded(bool backgrounded) noexcept {
  impl_->explicit_background_set.store(true, std::memory_order_release);
  impl_->backgrounded.store(backgrounded, std::memory_order_release);
  if (backgrounded) {
    // 同步等待正在进行中的 present 退出并释放临时上传纹理，确保返回后不再发起任何新的 Metal 提交。
    std::lock_guard<std::mutex> slock(impl_->submit_mutex);
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    impl_->cpu_upload_tex = nil;
  } else {
    Impl::schedule_screen_state_refresh_on_main(impl_);
  }
}

bool IosVideoSurface::is_backgrounded() const noexcept {
  return impl_->backgrounded.load(std::memory_order_acquire);
}

void IosVideoSurface::replace_layer(void* ca_metal_layer, std::uint32_t width_px,
                                    std::uint32_t height_px) noexcept {
  @autoreleasepool {
    CAMetalLayer* old_layer = nil;
    {
      std::lock_guard<std::mutex> slock(impl_->submit_mutex);
      std::shared_ptr<apple::MetalLayerPresenter> old_presenter;
      CAMetalLayer* new_layer = (__bridge CAMetalLayer*)ca_metal_layer;
      std::uint32_t w = 1;
      std::uint32_t h = 1;
      bool enable_hdr_edr = true;
      std::uint64_t new_binding_gen = 0;
      const void* bound_device = nullptr;
      {
        std::lock_guard<std::mutex> lock(impl_->state_mutex);
        old_presenter = std::move(impl_->presenter);
        old_layer = impl_->layer;
        impl_->layer = new_layer;
        ++impl_->layer_binding_gen;
        new_binding_gen = impl_->layer_binding_gen;
        impl_->cpu_upload_tex = nil;
        if (width_px > 0U) {
          impl_->width = width_px;
        }
        if (height_px > 0U) {
          impl_->height = height_px;
        }
        w = std::max<std::uint32_t>(1U, impl_->width);
        h = std::max<std::uint32_t>(1U, impl_->height);
        enable_hdr_edr = impl_->enable_hdr_edr;
        if (impl_->metal_ctx != nullptr && impl_->metal_ctx->valid()) {
          bound_device = impl_->metal_ctx->native_device();
        }
      }
      if (old_presenter != nullptr) {
        old_presenter->detach();
      }
      if (new_layer != nil) {
        // 先于 presenter 将基础层配置投递至主线程（主线程调用则同步就地完成，后台线程则异步 FIFO 投递），
        // 严格遵守 CAMetalLayer 主线程修改约束且不与主队列死锁。
        Impl::schedule_layer_config_on_main(impl_, new_layer, new_binding_gen, /*full_init=*/true);

        apple::MetalLayerPresenterOptions opts{};
        opts.enable_hdr_edr = enable_hdr_edr;
        auto pres = std::make_shared<apple::MetalLayerPresenter>(ca_metal_layer, opts);
        if (bound_device != nullptr) {
          pres->set_device(bound_device);
        }
        bool need_resize_sync = false;
        {
          std::lock_guard<std::mutex> lock(impl_->state_mutex);
          const std::uint32_t latest_w = std::max<std::uint32_t>(1U, impl_->width);
          const std::uint32_t latest_h = std::max<std::uint32_t>(1U, impl_->height);
          pres->set_drawable_size(latest_w, latest_h);
          if (impl_->has_explicit_headroom) {
            pres->set_display_edr_headroom(impl_->explicit_headroom);
          } else if (enable_hdr_edr) {
            pres->set_display_edr_headroom(
                impl_->cached_edr_headroom.load(std::memory_order_acquire));
          }
          if (impl_->output_color_lut != nullptr) {
            pres->set_output_color_lut(impl_->output_color_lut);
          }
          impl_->presenter = std::move(pres);
          need_resize_sync = (latest_w != w || latest_h != h);
        }
        if (need_resize_sync) {
          Impl::schedule_layer_config_on_main(impl_, new_layer, new_binding_gen, /*full_init=*/false);
        }
      }
    }
    if (old_layer != nil && ![NSThread isMainThread]) {
      dispatch_async(dispatch_get_main_queue(), ^{
        (void)old_layer;
      });
    }
  }
}

void IosVideoSurface::detach_layer() noexcept { replace_layer(nullptr, 0U, 0U); }

bool IosVideoSurface::valid() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  return impl_->layer != nil && impl_->presenter != nullptr;
}

bool IosVideoSurface::using_metal() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  return impl_->use_metal && impl_->presenter != nullptr;
}

bool IosVideoSurface::hdr_edr_active() const noexcept {
  std::shared_ptr<apple::MetalLayerPresenter> pres;
  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    pres = impl_->presenter;
  }
  return pres != nullptr && pres->hdr_edr_active();
}

float IosVideoSurface::display_edr_headroom() const noexcept {
  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    if (!impl_->enable_hdr_edr) {
      return 1.0F;
    }
    if (impl_->has_explicit_headroom) {
      return impl_->explicit_headroom;
    }
  }
  if ([NSThread isMainThread]) {
    const float headroom = query_screen_edr_headroom();
    impl_->cached_edr_headroom.store(headroom, std::memory_order_release);
    return headroom;
  }
  return impl_->cached_edr_headroom.load(std::memory_order_acquire);
}

core::PresentRect IosVideoSurface::last_rect() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  return impl_->last_rect;
}

std::uint64_t IosVideoSurface::presented() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  return impl_->presented;
}

hal::SurfaceInfo IosVideoSurface::info() const {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  return hal::SurfaceInfo{impl_->width, impl_->height};
}

void IosVideoSurface::set_fill_mode(core::FillMode mode) noexcept {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  impl_->fill_mode = mode;
}

core::FillMode IosVideoSurface::fill_mode() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  return impl_->fill_mode;
}

hal::ColorInfo IosVideoSurface::display_color_space() const noexcept {
  std::shared_ptr<apple::MetalLayerPresenter> pres;
  bool metal = false;
  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    pres = impl_->presenter;
    metal = impl_->use_metal;
  }
  if (metal && pres != nullptr) {
    return pres->display_color_space();
  }
  return hal::VideoSurface::display_color_space();
}

void IosVideoSurface::set_output_color_lut(
    std::shared_ptr<const core::BakedColorLut3D> lut) noexcept {
  std::shared_ptr<apple::MetalLayerPresenter> pres;
  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    impl_->output_color_lut = lut;
    pres = impl_->presenter;
  }
  if (pres != nullptr) {
    pres->set_output_color_lut(std::move(lut));
  }
}

bool IosVideoSurface::attach_renderer(std::shared_ptr<hal::IRenderer> renderer) {
  if (!renderer) {
    detach_renderer();
    return false;
  }
  auto* ctx = dynamic_cast<apple::MetalGpuContext*>(&renderer->context());
  if (ctx == nullptr || !ctx->valid() || ctx->native_command_queue() == nullptr) {
    detach_renderer();
    return false;
  }
  std::shared_ptr<hal::IRenderer> prev;
  std::shared_ptr<apple::MetalLayerPresenter> pres;
  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    if (impl_->presenter == nullptr) {
      return false;
    }
    prev = std::move(impl_->attached_renderer);
    impl_->attached_renderer = std::move(renderer);
    impl_->metal_ctx = ctx;
    impl_->use_metal = true;
    pres = impl_->presenter;
  }
  if (pres != nullptr) {
    pres->set_device(ctx->native_device());
  }
  return true;
}

void IosVideoSurface::detach_renderer() noexcept {
  set_output_color_lut(nullptr);
  std::shared_ptr<hal::IRenderer> released;
  {
    std::lock_guard<std::mutex> slock(impl_->submit_mutex);
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    impl_->use_metal = false;
    impl_->metal_ctx = nullptr;
    impl_->cpu_upload_tex = nil;
    released = std::move(impl_->attached_renderer);
  }
}

core::Status IosVideoSurface::present(const core::VideoToken& token, const core::FrameRef& frame) {
  return present_with_subtitle(token, frame, nullptr);
}

core::Status IosVideoSurface::present_with_subtitle(
    const core::VideoToken& /*token*/, const core::FrameRef& frame,
    const hal::SubtitleOverlayDesc* subtitle_overlay) {
  if (impl_->backgrounded.load(std::memory_order_acquire)) {
    return {};
  }

  const auto* texture = frame.as<hal::GpuTexture>();
  if (texture == nullptr || texture->native_texture == nullptr || texture->width == 0U ||
      texture->height == 0U) {
    return core::ErrorCode::invalid_argument;
  }

  std::lock_guard<std::mutex> slock(impl_->submit_mutex);
  if (impl_->backgrounded.load(std::memory_order_acquire)) {
    return {};
  }

  std::shared_ptr<apple::MetalLayerPresenter> pres;
  std::shared_ptr<hal::IRenderer> renderer_guard;
  apple::MetalGpuContext* metal_ctx = nullptr;
  std::uint32_t vp_w = 1;
  std::uint32_t vp_h = 1;
  core::FillMode mode = core::FillMode::aspect_fit;
  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    if (impl_->presenter == nullptr || impl_->layer == nil) {
      return core::ErrorCode::surface_lost;
    }
    pres = impl_->presenter;
    vp_w = impl_->width;
    vp_h = impl_->height;
    mode = impl_->fill_mode;
    if (impl_->use_metal && impl_->metal_ctx != nullptr && impl_->attached_renderer != nullptr) {
      renderer_guard = impl_->attached_renderer;
      metal_ctx = impl_->metal_ctx;
    }
  }

  if (metal_ctx == nullptr) {
    return core::ErrorCode::not_ready;
  }

  const core::PresentMapping mapping =
      core::compute_present_mapping(texture->width, texture->height, vp_w, vp_h, mode);
  const core::PresentRect& rect = mapping.dst;
  if (rect.width == 0U || rect.height == 0U || mapping.src.width == 0U ||
      mapping.src.height == 0U) {
    return core::ErrorCode::invalid_argument;
  }

  pres->set_drawable_size(vp_w, vp_h);
  pres->set_display_edr_headroom(display_edr_headroom());

  core::Status submitted{};
  if (texture->kind == hal::TextureKind::native_texture) {
    metal_ctx->flush_active_batch();
    submitted = pres->present_texture(
        texture->native_texture, metal_ctx->native_command_queue(), frame, rect.x, rect.y,
        rect.width, rect.height, metal_ctx->track_command_completion(), texture->color,
        subtitle_overlay);
  } else if (texture->kind == hal::TextureKind::cpu_buffer &&
             (texture->format == hal::PixelFormat::bgra8 ||
              texture->format == hal::PixelFormat::rgba8)) {
    @autoreleasepool {
      id<MTLDevice> dev = (__bridge id<MTLDevice>)metal_ctx->native_device();
      if (dev == nil) {
        return core::ErrorCode::not_ready;
      }
      const MTLPixelFormat mtl_fmt = (texture->format == hal::PixelFormat::rgba8)
                                         ? MTLPixelFormatRGBA8Unorm
                                         : MTLPixelFormatBGRA8Unorm;
      if (impl_->cpu_upload_tex == nil || impl_->cpu_upload_tex.width != texture->width ||
          impl_->cpu_upload_tex.height != texture->height ||
          impl_->cpu_upload_tex.pixelFormat != mtl_fmt) {
        MTLTextureDescriptor* desc =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:mtl_fmt
                                                               width:texture->width
                                                              height:texture->height
                                                           mipmapped:NO];
        desc.usage = MTLTextureUsageShaderRead;
        desc.storageMode = MTLStorageModeShared;
        impl_->cpu_upload_tex = [dev newTextureWithDescriptor:desc];
      }
      if (impl_->cpu_upload_tex == nil) {
        return core::ErrorCode::render_failed;
      }
      [impl_->cpu_upload_tex
          replaceRegion:MTLRegionMake2D(0, 0, texture->width, texture->height)
            mipmapLevel:0
              withBytes:texture->native_texture
            bytesPerRow:static_cast<NSUInteger>(texture->width) * 4U];
      submitted = pres->present_texture(
          (__bridge const void*)impl_->cpu_upload_tex, metal_ctx->native_command_queue(), frame,
          rect.x, rect.y, rect.width, rect.height, metal_ctx->track_command_completion(),
          texture->color, subtitle_overlay);
    }
  } else {
    return core::ErrorCode::unsupported_format;
  }

  if (submitted.ok()) {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    impl_->last_rect = rect;
    ++impl_->presented;
  }
  return submitted;
}

}  // namespace yacut::platform::ios
