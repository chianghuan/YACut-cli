// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/windows/windows_backends.hpp"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <windows.h>

#include <memory>
#include <mutex>
#include <string>

#include "yacut/config.hpp"
#include "yacut/hal/audio_decoder.hpp"
#include "yacut/hal/audio_encoder.hpp"
#include "yacut/hal/external_platform_buffer.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/hal/video_decoder.hpp"
#include "yacut/hal/video_encoder.hpp"
#if YACUT_HAS_D3D11VA_DECODER
#include "yacut/ffmpeg/d3d11va_video_decoder.hpp"
#include "yacut/ffmpeg/hw_video_encoder.hpp"
#endif
#if YACUT_HAS_VULKAN
#include "yacut/platform/vulkan/vulkan_renderer.hpp"
#endif
#include "yacut/platform/windows/mf_audio_decoder.hpp"
#include "yacut/platform/windows/mf_audio_encoder.hpp"
#include "yacut/platform/windows/wic_image_decoder.hpp"
#include "yacut/platform/windows/wic_image_encoder.hpp"

namespace yacut::platform::windows {

std::function<std::shared_ptr<hal::ExternalPlatformBufferBox>(std::uint32_t, std::uint32_t,
                                                              hal::PixelFormat)>
make_d3d11_export_surface_allocator() {
  struct D3D11DeviceHolder {
    std::mutex mutex;
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;

    ~D3D11DeviceHolder() {
      if (context != nullptr) context->Release();
      if (device != nullptr) device->Release();
    }

    ID3D11Device* ensure_device() noexcept {
      if (device != nullptr) {
        return device;
      }
      const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
      D3D_FEATURE_LEVEL out_level{};
      const HRESULT hr =
          D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                            D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2, D3D11_SDK_VERSION,
                            &device, &out_level, &context);
      if (FAILED(hr) || device == nullptr) {
        if (context != nullptr) {
          context->Release();
          context = nullptr;
        }
        if (device != nullptr) {
          device->Release();
          device = nullptr;
        }
        return nullptr;
      }
      return device;
    }
  };

  auto holder = std::make_shared<D3D11DeviceHolder>();
  return [holder = std::move(holder)](std::uint32_t width, std::uint32_t height,
                                      hal::PixelFormat format)
             -> std::shared_ptr<hal::ExternalPlatformBufferBox> {
    if (width == 0 || height == 0 ||
        (format != hal::PixelFormat::nv12 && format != hal::PixelFormat::p010)) {
      return nullptr;
    }
    std::lock_guard<std::mutex> lock(holder->mutex);
    ID3D11Device* dev = holder->ensure_device();
    if (dev == nullptr) {
      return nullptr;
    }

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = (format == hal::PixelFormat::p010) ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

    ID3D11Texture2D* tex = nullptr;
    if (FAILED(dev->CreateTexture2D(&desc, nullptr, &tex)) || tex == nullptr) {
      return nullptr;
    }

    IDXGIResource1* dxgi_res = nullptr;
    if (FAILED(tex->QueryInterface(__uuidof(IDXGIResource1),
                                   reinterpret_cast<void**>(&dxgi_res))) ||
        dxgi_res == nullptr) {
      tex->Release();
      return nullptr;
    }

    HANDLE nt_handle = nullptr;
    const HRESULT hr = dxgi_res->CreateSharedHandle(
        nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &nt_handle);
    dxgi_res->Release();
    if (FAILED(hr) || nt_handle == nullptr) {
      tex->Release();
      return nullptr;
    }
    if (holder->context != nullptr) {
      holder->context->Flush();
    }

    struct SharedTexOwner {
      std::shared_ptr<D3D11DeviceHolder> dev_holder;
      ID3D11Texture2D* tex = nullptr;
      HANDLE nt_handle = nullptr;
      SharedTexOwner(std::shared_ptr<D3D11DeviceHolder> d, ID3D11Texture2D* t, HANDLE h)
          : dev_holder(std::move(d)), tex(t), nt_handle(h) {}
      SharedTexOwner(const SharedTexOwner&) = delete;
      SharedTexOwner& operator=(const SharedTexOwner&) = delete;
      ~SharedTexOwner() {
        if (nt_handle != nullptr) CloseHandle(nt_handle);
        if (tex != nullptr) tex->Release();
      }
    };
    auto owner = std::make_shared<SharedTexOwner>(holder, tex, nt_handle);

    auto box = std::make_shared<hal::ExternalPlatformBufferBox>();
    box->kind = hal::ExternalMemoryHandleKind::win32_nt_handle;
    box->width = width;
    box->height = height;
    box->format = format;
    box->win32_nt_handle = static_cast<void*>(nt_handle);
    box->subresource_index = 0;
    box->native_owner = std::move(owner);
    return box;
  };
}

core::Status register_windows_backends(core::BackendRegistry& registry) {
  using core::BackendKind;
  using Result = core::Expected<std::unique_ptr<core::Backend>>;

  if (const core::Status s = registry.register_backend(
          BackendKind::image_decoder, std::string(kWicImageDecoderName),
          []() -> Result { return Result(std::make_unique<WicImageDecoder>()); });
      !s.ok()) {
    return s;
  }
  if (const core::Status s = registry.register_backend(
          BackendKind::image_encoder, std::string(kWicImageEncoderName),
          []() -> Result { return Result(std::make_unique<WicImageEncoder>()); });
      !s.ok()) {
    return s;
  }
  if (const core::Status s = registry.register_backend(
          BackendKind::audio_decoder, std::string(kWindowsMfAudioDecoderName), []() -> Result {
            return Result(std::make_unique<hal::AudioDecoderBackend>(
                std::string(kWindowsMfAudioDecoderName), std::make_unique<MfAudioDecoder>()));
          });
      !s.ok()) {
    return s;
  }
  if (const core::Status s = registry.register_backend(
          BackendKind::audio_encoder, std::string(kWindowsMfAudioEncoderName), []() -> Result {
            return Result(std::make_unique<hal::AudioEncoderBackend>(
                std::string(kWindowsMfAudioEncoderName), std::make_unique<MfAudioEncoder>()));
          });
      !s.ok()) {
    return s;
  }

#if YACUT_HAS_D3D11VA_DECODER
  if (ffmpeg::probe_d3d11va_capabilities().available) {
    if (const core::Status s = registry.register_backend(
            BackendKind::decoder, std::string(ffmpeg::kD3D11VAVideoDecoderName), []() -> Result {
              return Result(std::make_unique<hal::VideoDecoderBackend>(
                  std::string(ffmpeg::kD3D11VAVideoDecoderName),
                  std::make_unique<ffmpeg::FFmpegD3D11VAVideoDecoder>()));
            });
        !s.ok()) {
      return s;
    }
  }
  if (const core::Status s = registry.register_backend(
          BackendKind::encoder, std::string(ffmpeg::kFFmpegHwVideoEncoderName), []() -> Result {
            return Result(std::make_unique<hal::VideoEncoderBackend>(
                std::string(ffmpeg::kFFmpegHwVideoEncoderName),
                std::make_unique<ffmpeg::FFmpegHwVideoEncoder>()));
          });
      !s.ok()) {
    return s;
  }
#endif

#if YACUT_HAS_VULKAN
  if (const core::Status s = registry.register_backend(
          BackendKind::renderer, std::string(vulkan::kVulkanRendererName), []() -> Result {
            // 乐观协商 Win32 Surface / SwapChain 扩展：有显示服务时一次建好即支持后续热挂窗口；
            // 无头/无显示服务环境自动降级为纯离屏 Vulkan 计算与渲染设备。
            vulkan::VulkanContextOptions opts;
            opts.optional_instance_extensions = {
                "VK_KHR_surface", "VK_KHR_win32_surface", "VK_EXT_swapchain_colorspace"};
            opts.enable_swapchain = true;
            opts.external_export_allocator = make_d3d11_export_surface_allocator();
            auto renderer = std::make_shared<vulkan::VulkanRenderer>(std::move(opts));
            if (!renderer->valid()) {
              return core::ErrorCode::backend_creation_failed;
            }
            return Result(std::make_unique<hal::RendererBackend>(
                std::string(vulkan::kVulkanRendererName), std::move(renderer)));
          });
      !s.ok()) {
    return s;
  }
#endif
  return {};
}

}  // namespace yacut::platform::windows
