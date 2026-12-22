// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/android/android_video_surface.hpp"

#include <android/native_window.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "yacut/config.hpp"
#include "yacut/platform/common/present_blit.hpp"

#if YACUT_HAS_VULKAN
#include "yacut/platform/vulkan/vulkan_gpu_context.hpp"
#include "yacut/platform/vulkan/vulkan_swapchain.hpp"
#endif

namespace yacut::platform::android {
namespace {

void resolve_window_dimensions(ANativeWindow* window, std::uint32_t requested_w,
                               std::uint32_t requested_h, std::uint32_t& out_w,
                               std::uint32_t& out_h) noexcept {
  std::uint32_t w = requested_w;
  std::uint32_t h = requested_h;
  if (window != nullptr) {
    if (w == 0U) {
      const std::int32_t nw = ANativeWindow_getWidth(window);
      if (nw > 0) {
        w = static_cast<std::uint32_t>(nw);
      }
    }
    if (h == 0U) {
      const std::int32_t nh = ANativeWindow_getHeight(window);
      if (nh > 0) {
        h = static_cast<std::uint32_t>(nh);
      }
    }
  }
  out_w = std::max<std::uint32_t>(1U, w);
  out_h = std::max<std::uint32_t>(1U, h);
}

}  // namespace

struct AndroidVideoSurface::Impl {
  mutable std::mutex state_mutex;
  // 串行化 present 提交与 replace_window / detach_window / set_backgrounded，
  // 保证 SurfaceHolder.surfaceDestroyed 返回前在途 GPU/CPU 帧提交已全部结束。
  std::mutex submit_mutex;

  ANativeWindow* window = nullptr;
  std::uint32_t width = 1;
  std::uint32_t height = 1;
  core::FillMode fill_mode = core::FillMode::aspect_fit;
  bool prefer_vulkan = true;
  bool enable_hdr = false;
  bool cpu_geometry_configured = false;

  std::shared_ptr<hal::IRenderer> attached_renderer;
  std::shared_ptr<const core::BakedColorLut3D> output_color_lut;

#if YACUT_HAS_VULKAN
  vulkan::VulkanGpuContext* vk_ctx = nullptr;
  std::uint64_t vk_surface = 0;
  std::unique_ptr<vulkan::VulkanSwapchain> vk_swapchain;
#endif
  bool use_vulkan = false;

  std::vector<std::uint8_t> cpu_readback_buf;
  std::vector<std::uint8_t> cpu_scaled_rgba;

  core::PresentRect last_rect{};
  std::uint64_t presented = 0;
  std::atomic<bool> backgrounded{false};

  void destroy_vulkan_surface_locked() noexcept {
#if YACUT_HAS_VULKAN
    if (vk_swapchain != nullptr) {
      vk_swapchain->destroy();
      vk_swapchain.reset();
    }
    if (vk_surface != 0U && vk_ctx != nullptr) {
      vulkan::destroy_surface(*vk_ctx, vk_surface);
      vk_surface = 0U;
    }
#endif
    use_vulkan = false;
  }

  bool try_create_vulkan_swapchain_locked() noexcept {
#if YACUT_HAS_VULKAN
    destroy_vulkan_surface_locked();
    if (!prefer_vulkan || window == nullptr || vk_ctx == nullptr || !vk_ctx->valid() ||
        !vk_ctx->swapchain_supported() || vk_ctx->device_lost()) {
      return false;
    }
    // 禁止对已绑定 CPU producer 的同一 ANativeWindow 切入 Vulkan（需新窗口才能重新绑定）。
    if (cpu_geometry_configured) {
      return false;
    }
    const std::uint64_t surf = vulkan::create_android_surface(*vk_ctx, window);
    if (surf == 0U) {
      return false;
    }
    vulkan::VulkanSwapchainOptions opts{};
    opts.prefer_hdr_output = enable_hdr;
    auto swapchain = std::make_unique<vulkan::VulkanSwapchain>(*vk_ctx, surf, opts);
    if (!swapchain->valid()) {
      swapchain->destroy();
      swapchain.reset();
      vulkan::destroy_surface(*vk_ctx, surf);
      return false;
    }
    if (output_color_lut != nullptr) {
      swapchain->set_output_color_lut(output_color_lut);
    }
    vk_surface = surf;
    vk_swapchain = std::move(swapchain);
    use_vulkan = true;
    return true;
#else
    return false;
#endif
  }

  core::Status present_cpu_rgba_locked(const std::uint8_t* source, std::uint32_t src_w,
                                       std::uint32_t src_h, bool src_is_rgba, std::uint32_t vp_w,
                                       std::uint32_t vp_h, core::FillMode mode,
                                       const core::PresentMapping& mapping) {
    if (window == nullptr) {
      return core::ErrorCode::surface_lost;
    }
    bool need_set_geometry = false;
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      need_set_geometry = !cpu_geometry_configured;
    }
    if (need_set_geometry) {
      if (ANativeWindow_setBuffersGeometry(window, static_cast<std::int32_t>(vp_w),
                                           static_cast<std::int32_t>(vp_h),
                                           WINDOW_FORMAT_RGBA_8888) != 0) {
        return core::ErrorCode::surface_lost;
      }
      std::lock_guard<std::mutex> lock(state_mutex);
      // 仅当未在并发 set_drawable_size() 中变更尺寸时标记已配置，避免覆盖新尺寸重配需求。
      if (width == vp_w && height == vp_h) {
        cpu_geometry_configured = true;
      }
    }

    ANativeWindow_Buffer buffer{};
    if (ANativeWindow_lock(window, &buffer, nullptr) != 0) {
      return core::ErrorCode::surface_lost;
    }
    if (buffer.bits == nullptr || buffer.width <= 0 || buffer.height <= 0 ||
        buffer.stride < buffer.width) {
      static_cast<void>(ANativeWindow_unlockAndPost(window));
      return core::ErrorCode::surface_lost;
    }

    const auto buf_w = static_cast<std::uint32_t>(buffer.width);
    const auto buf_h = static_cast<std::uint32_t>(buffer.height);
    const auto buf_stride = static_cast<std::size_t>(buffer.stride);
    const core::PresentMapping eff_mapping =
        (buf_w == vp_w && buf_h == vp_h)
            ? mapping
            : core::compute_present_mapping(src_w, src_h, buf_w, buf_h, mode);

    // common::blit_present_bgra 仅做通道 R/B 交换与黑边填充（0xFF000000 在 RGBA8 下同为不透明黑）：
    // - 源为 bgra8 -> swap_red_blue = true  -> 输出 RGBA8；
    // - 源为 rgba8 -> swap_red_blue = false -> 原样保持 RGBA8。
    const bool swap_rb = !src_is_rgba;
    const bool used_scaled = common::blit_present_bgra(source, src_w, src_h, swap_rb, buf_w, buf_h,
                                                       eff_mapping, cpu_scaled_rgba);
    const std::uint8_t* rgba_src = used_scaled ? cpu_scaled_rgba.data() : source;
    const std::size_t row_bytes = static_cast<std::size_t>(buf_w) * 4U;
    const std::size_t dst_stride_bytes = buf_stride * 4U;
    auto* dst = static_cast<std::uint8_t*>(buffer.bits);
    if (dst_stride_bytes == row_bytes) {
      std::memcpy(dst, rgba_src, row_bytes * buf_h);
    } else {
      for (std::uint32_t y = 0; y < buf_h; ++y) {
        std::memcpy(dst + static_cast<std::size_t>(y) * dst_stride_bytes,
                    rgba_src + static_cast<std::size_t>(y) * row_bytes, row_bytes);
      }
    }

    if (ANativeWindow_unlockAndPost(window) != 0) {
      return core::ErrorCode::surface_lost;
    }
    return {};
  }
};

AndroidVideoSurface::AndroidVideoSurface(AndroidSurfaceConfig config)
    : impl_(std::make_unique<Impl>()) {
  impl_->fill_mode = config.fill_mode;
  impl_->prefer_vulkan = config.prefer_vulkan;
  impl_->enable_hdr = config.enable_hdr;
  if (config.native_window != nullptr) {
    ANativeWindow_acquire(config.native_window);
    impl_->window = config.native_window;
  }
  resolve_window_dimensions(impl_->window, config.width, config.height, impl_->width,
                            impl_->height);
}

AndroidVideoSurface::~AndroidVideoSurface() {
  detach_renderer();
  std::lock_guard<std::mutex> slock(impl_->submit_mutex);
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  impl_->destroy_vulkan_surface_locked();
  if (impl_->window != nullptr) {
    ANativeWindow_release(impl_->window);
    impl_->window = nullptr;
  }
  impl_->cpu_geometry_configured = false;
}

void AndroidVideoSurface::set_drawable_size(std::uint32_t width_px,
                                            std::uint32_t height_px) noexcept {
  const std::uint32_t w = std::max<std::uint32_t>(1U, width_px);
  const std::uint32_t h = std::max<std::uint32_t>(1U, height_px);
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  if (impl_->width != w || impl_->height != h) {
    impl_->width = w;
    impl_->height = h;
    // 仅在 CPU 路径且非 Vulkan 状态下标记需刷新 buffer geometry；Vulkan 由 SwapChain 自动重建。
    if (!impl_->use_vulkan) {
      impl_->cpu_geometry_configured = false;
    }
  }
}

void AndroidVideoSurface::set_backgrounded(bool backgrounded) noexcept {
  impl_->backgrounded.store(backgrounded, std::memory_order_release);
  if (backgrounded) {
    // 同步排空在途 present，保证返回后不再向 Vulkan 或 ANativeWindow 提交新帧。
    std::lock_guard<std::mutex> slock(impl_->submit_mutex);
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
#if YACUT_HAS_VULKAN
    if (impl_->vk_swapchain != nullptr) {
      impl_->vk_swapchain->release_cached_frame();
    }
#endif
  }
}

bool AndroidVideoSurface::is_backgrounded() const noexcept {
  return impl_->backgrounded.load(std::memory_order_acquire);
}

void AndroidVideoSurface::replace_window(ANativeWindow* new_window, std::uint32_t width_px,
                                         std::uint32_t height_px) noexcept {
  // 严格持有 submit_mutex：确保 SurfaceHolder.surfaceDestroyed 返回前绝无在途 GPU/CPU 提交。
  std::lock_guard<std::mutex> slock(impl_->submit_mutex);
  ANativeWindow* old_window = nullptr;
  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    impl_->destroy_vulkan_surface_locked();
    old_window = impl_->window;
    impl_->window = nullptr;
    impl_->cpu_geometry_configured = false;

    if (new_window != nullptr) {
      ANativeWindow_acquire(new_window);
      impl_->window = new_window;
      resolve_window_dimensions(impl_->window, width_px, height_px, impl_->width, impl_->height);
      static_cast<void>(impl_->try_create_vulkan_swapchain_locked());
    } else {
      if (width_px > 0U) {
        impl_->width = width_px;
      }
      if (height_px > 0U) {
        impl_->height = height_px;
      }
    }
  }
  if (old_window != nullptr) {
    ANativeWindow_release(old_window);
  }
}

void AndroidVideoSurface::detach_window() noexcept { replace_window(nullptr, 0U, 0U); }

bool AndroidVideoSurface::valid() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  return impl_->window != nullptr;
}

bool AndroidVideoSurface::using_vulkan() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
#if YACUT_HAS_VULKAN
  return impl_->use_vulkan && impl_->vk_swapchain != nullptr && impl_->vk_swapchain->valid();
#else
  return false;
#endif
}

bool AndroidVideoSurface::hdr_passthrough_active() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
#if YACUT_HAS_VULKAN
  return impl_->use_vulkan && impl_->vk_swapchain != nullptr &&
         impl_->vk_swapchain->hdr_passthrough_active();
#else
  return false;
#endif
}

core::PresentRect AndroidVideoSurface::last_rect() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  return impl_->last_rect;
}

std::uint64_t AndroidVideoSurface::presented() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  return impl_->presented;
}

hal::SurfaceInfo AndroidVideoSurface::info() const {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  return hal::SurfaceInfo{impl_->width, impl_->height};
}

void AndroidVideoSurface::set_fill_mode(core::FillMode mode) noexcept {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  impl_->fill_mode = mode;
}

core::FillMode AndroidVideoSurface::fill_mode() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  return impl_->fill_mode;
}

hal::ColorInfo AndroidVideoSurface::display_color_space() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
#if YACUT_HAS_VULKAN
  if (impl_->use_vulkan && impl_->vk_swapchain != nullptr) {
    const core::HdrDisplayMode mode = impl_->vk_swapchain->active_display_mode();
    if (mode == core::HdrDisplayMode::hdr10_pq) {
      return hal::ColorInfo{hal::ColorPrimaries::bt2020, hal::TransferFunction::pq,
                            hal::MatrixCoefficients::identity, hal::ColorRange::full,
                            hal::BitDepth::bit10};
    }
    if (mode == core::HdrDisplayMode::extended_linear) {
      return hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::linear,
                            hal::MatrixCoefficients::identity, hal::ColorRange::full,
                            hal::BitDepth::float16};
    }
  }
#endif
  return hal::VideoSurface::display_color_space();
}

void AndroidVideoSurface::set_output_color_lut(
    std::shared_ptr<const core::BakedColorLut3D> lut) noexcept {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  impl_->output_color_lut = lut;
#if YACUT_HAS_VULKAN
  if (impl_->vk_swapchain != nullptr) {
    impl_->vk_swapchain->set_output_color_lut(std::move(lut));
  }
#endif
}

bool AndroidVideoSurface::attach_renderer(std::shared_ptr<hal::IRenderer> renderer) {
#if YACUT_HAS_VULKAN
  if (!renderer) {
    detach_renderer();
    return false;
  }
  auto* vk_ctx = dynamic_cast<vulkan::VulkanGpuContext*>(&renderer->context());
  if (vk_ctx == nullptr || !vk_ctx->valid() || !vk_ctx->swapchain_supported()) {
    detach_renderer();
    return false;
  }

  std::shared_ptr<hal::IRenderer> prev_renderer;
  bool attached_vk = false;
  {
    std::lock_guard<std::mutex> slock(impl_->submit_mutex);
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    if (!impl_->prefer_vulkan) {
      return false;
    }
    impl_->destroy_vulkan_surface_locked();
    prev_renderer = std::move(impl_->attached_renderer);
    impl_->attached_renderer = std::move(renderer);
    impl_->vk_ctx = vk_ctx;
    attached_vk = impl_->try_create_vulkan_swapchain_locked();
  }
  return attached_vk;
#else
  (void)renderer;
  return false;
#endif
}

void AndroidVideoSurface::detach_renderer() noexcept {
  set_output_color_lut(nullptr);
  std::shared_ptr<hal::IRenderer> released;
  {
    std::lock_guard<std::mutex> slock(impl_->submit_mutex);
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    impl_->destroy_vulkan_surface_locked();
#if YACUT_HAS_VULKAN
    impl_->vk_ctx = nullptr;
#endif
    released = std::move(impl_->attached_renderer);
  }
}

core::Status AndroidVideoSurface::present(const core::VideoToken& token,
                                          const core::FrameRef& frame) {
  return present_with_subtitle(token, frame, nullptr);
}

core::Status AndroidVideoSurface::present_with_subtitle(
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

  std::uint32_t vp_w = 1;
  std::uint32_t vp_h = 1;
  core::FillMode mode = core::FillMode::aspect_fit;
  bool use_vk = false;
  std::shared_ptr<hal::IRenderer> renderer_guard;
#if YACUT_HAS_VULKAN
  vulkan::VulkanGpuContext* vk_ctx = nullptr;
  vulkan::VulkanSwapchain* vk_swapchain = nullptr;
#endif
  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    if (impl_->window == nullptr) {
      return core::ErrorCode::surface_lost;
    }
    vp_w = impl_->width;
    vp_h = impl_->height;
    mode = impl_->fill_mode;
    renderer_guard = impl_->attached_renderer;
#if YACUT_HAS_VULKAN
    if (impl_->use_vulkan && impl_->vk_swapchain != nullptr && impl_->vk_swapchain->valid() &&
        impl_->vk_ctx != nullptr) {
      use_vk = true;
      vk_ctx = impl_->vk_ctx;
      vk_swapchain = impl_->vk_swapchain.get();
    }
#endif
  }

  const core::PresentMapping mapping =
      core::compute_present_mapping(texture->width, texture->height, vp_w, vp_h, mode);
  const core::PresentRect& rect = mapping.dst;
  if (rect.width == 0U || rect.height == 0U || mapping.src.width == 0U ||
      mapping.src.height == 0U) {
    return core::ErrorCode::invalid_argument;
  }

  core::Status submitted{};
#if YACUT_HAS_VULKAN
  if (use_vk && vk_swapchain != nullptr && vk_ctx != nullptr) {
    if (vk_ctx->device_lost()) {
      return core::ErrorCode::device_lost;
    }
    const vulkan::DisplayColorTransform identity_color{};
    if (texture->kind == hal::TextureKind::native_texture) {
      submitted = vk_swapchain->present(frame, vp_w, vp_h, rect.x, rect.y, rect.width, rect.height,
                                        identity_color, nullptr, subtitle_overlay);
    } else if (texture->kind == hal::TextureKind::cpu_buffer &&
               (texture->format == hal::PixelFormat::bgra8 ||
                texture->format == hal::PixelFormat::rgba8)) {
      hal::ExternalTexture ext{};
      ext.kind = hal::TextureKind::cpu_buffer;
      ext.format = texture->format;
      ext.width = texture->width;
      ext.height = texture->height;
      ext.native_handle = texture->native_texture;
      ext.color = texture->color;
      ext.owner = frame;
      auto imported = vk_ctx->import_texture(ext);
      if (!imported) {
        return imported.error();
      }
      submitted = vk_swapchain->present(imported.value().frame, vp_w, vp_h, rect.x, rect.y,
                                        rect.width, rect.height, identity_color, nullptr,
                                        subtitle_overlay);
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
#endif

  // CPU ANativeWindow_lock / unlockAndPost 自动兜底路径：
  if (texture->kind == hal::TextureKind::cpu_buffer &&
      (texture->format == hal::PixelFormat::bgra8 || texture->format == hal::PixelFormat::rgba8)) {
    submitted = impl_->present_cpu_rgba_locked(
        static_cast<const std::uint8_t*>(texture->native_texture), texture->width, texture->height,
        texture->format == hal::PixelFormat::rgba8, vp_w, vp_h, mode, mapping);
  } else if (texture->kind == hal::TextureKind::native_texture && renderer_guard != nullptr) {
    // 极端兜底：渲染器输出 GPU 纹理但当前窗口 SwapChain 不可用时，经 IGpuContext::readback 回读后 CPU 上屏。
    const std::size_t rb_bytes =
        static_cast<std::size_t>(texture->width) * static_cast<std::size_t>(texture->height) * 4U;
    if (impl_->cpu_readback_buf.size() != rb_bytes) {
      impl_->cpu_readback_buf.resize(rb_bytes);
    }
    hal::ReadbackTarget rb{};
    rb.data = impl_->cpu_readback_buf.data();
    rb.stride = static_cast<std::size_t>(texture->width) * 4U;
    rb.width = texture->width;
    rb.height = texture->height;
    rb.format = hal::PixelFormat::rgba8;
    {
      std::lock_guard<std::mutex> lock(impl_->state_mutex);
      rb.color_lut = impl_->output_color_lut;
    }
    const core::Status rb_st = renderer_guard->context().readback(frame, rb);
    if (!rb_st.ok()) {
      return rb_st;
    }
    submitted = impl_->present_cpu_rgba_locked(impl_->cpu_readback_buf.data(), texture->width,
                                               texture->height, /*src_is_rgba=*/true, vp_w, vp_h,
                                               mode, mapping);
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

}  // namespace yacut::platform::android
