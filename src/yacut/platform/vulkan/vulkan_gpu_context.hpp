// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 跨平台 Vulkan GPU 上下文（Windows / Linux / Android / 鸿蒙共用；Apple 使用 Metal）：
// - 持有 VkInstance / VkPhysicalDevice / VkDevice / Graphics VkQueue；
// - 拥有独立专属 1 线程 GPU 编码/提交执行器（与通用 CPU pool 物理隔离）；
// - 按 (TextureKind, PixelFormat, width, height) 池化管理 VkImage / VkImageView / 显存与回读缓冲；
// - 零 OS SDK 头文件、零 <vulkan/vulkan.h>，可被纯 C++ 编译单元包含。

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "yacut/core/executor/serial_executor.hpp"
#include "yacut/export.hpp"
#include "yacut/hal/renderer.hpp"

namespace yacut::hal {
struct ExternalPlatformBufferBox;
}

namespace yacut::platform::vulkan {

struct VulkanContextOptions {
  // 平台壳按需传入的实例扩展名（如 Windows 传 VK_KHR_surface / VK_KHR_win32_surface）。
  std::vector<std::string> required_instance_extensions;
  std::vector<std::string> optional_instance_extensions;
  // 需要呈现到窗口 SwapChain 时开启（请求 VK_KHR_swapchain 设备扩展）。
  bool enable_swapchain = false;
  // 可选外部导出纹理分配器（Windows 由 platform/windows 注入共享 D3D11 NV12/P010 纹理与 NT Handle，
  // 供 Vulkan Compute 零拷贝写入并直送硬件编码器，保持本目录零 OS SDK 头文件依赖）。
  using ExternalExportSurfaceAllocator =
      std::function<std::shared_ptr<hal::ExternalPlatformBufferBox>(
          std::uint32_t width, std::uint32_t height, hal::PixelFormat format)>;
  ExternalExportSurfaceAllocator external_export_allocator;
};

class YACUT_API VulkanGpuContext final : public hal::IGpuContext {
 public:
  explicit VulkanGpuContext(VulkanContextOptions options = {});
  ~VulkanGpuContext() override;

  VulkanGpuContext(const VulkanGpuContext&) = delete;
  VulkanGpuContext& operator=(const VulkanGpuContext&) = delete;

  bool valid() const noexcept;
  bool device_lost() const noexcept;
  void mark_device_lost() noexcept;
  bool swapchain_supported() const noexcept;
  bool swapchain_colorspace_supported() const noexcept;
  bool hdr_metadata_supported() const noexcept;

  core::SerialExecutor& executor() noexcept override;
  core::FrameBufferPool& texture_pool(const hal::TextureDescriptor& descriptor) override;
  core::Expected<hal::ImportedTexture> import_texture(
      const hal::ExternalTexture& external) override;
  bool supports_platform_buffer_import() const noexcept override;

  // 阻塞等待帧的 GPU 提交完成（呈现 / 回读等必须读到最终像素的路径）。
  bool wait_cpu(core::FrameSync sync) override;

  // 跨线程安全像素回读：支持 native_texture（经独立 staging ring）与 cpu_buffer 透传。
  core::Status readback(const core::FrameRef& frame,
                        const hal::ReadbackTarget& target) override;

  // 零拷贝硬件导出直通：在 GPU 侧将渲染纹理转码写入共享 D3D11（Windows）或 DMA-BUF（Linux）
  // 2-plane NV12/P010 纹理，支持可选 ODT 3D LUT，返回 kind == platform_buffer 供硬编零拷贝直吞。
  core::Expected<core::FrameRef> export_platform_buffer(
      const core::FrameRef& frame, hal::PixelFormat format, const hal::ColorInfo& output_color,
      const std::shared_ptr<const core::BakedColorLut3D>& output_color_lut = nullptr,
      const hal::SubtitleOverlayDesc* subtitle_overlay = nullptr) override;

  // 停播排空后调用：等待 GPU 空闲并释放纹理池及上游 FrameRef owner。
  void clear_pools() noexcept;

  // 轻量内存裁剪：安全释放空闲纹理池缓冲与空闲 staging 缓冲（不破坏在途帧引用与已加载管线）。
  void trim_caches() noexcept;

  // 供平台窗口壳（如 Win32 / X11 / Android）创建 VkSurfaceKHR 时读取不透明 VkInstance 句柄。
  void* native_instance() const noexcept;
  void* native_physical_device() const noexcept;
  void* native_device() const noexcept;
  std::uint32_t graphics_queue_family() const noexcept;

  // 是否为软件 Vulkan 实现（lavapipe / llvmpipe，即 VK_PHYSICAL_DEVICE_TYPE_CPU）。
  // 软件设备在 RGBA16F → BGRA8 回读链路上会把 HDR 量化到 8-bit，上层据此放宽精度断言。
  bool is_software_device() const noexcept;

  // 供同层 VulkanRenderer / VulkanSwapchain 访问内部状态（不对外暴露 Vulkan 头文件）。
  struct Impl;
  Impl* impl() noexcept { return impl_.get(); }
  const Impl* impl() const noexcept { return impl_.get(); }

 private:
  std::unique_ptr<Impl> impl_;
};

// 通过动态加载的 Vulkan Runtime 解析实例级函数指针（供平台窗口壳创建/销毁 VkSurfaceKHR，
// 保持本头文件零 <vulkan/vulkan.h> 与零 vulkan-1.dll / libvulkan.so.1 静态依赖）。
using VulkanProcAddr = void (*)();
YACUT_API VulkanProcAddr get_instance_proc_addr(void* instance, const char* name) noexcept;

}  // namespace yacut::platform::vulkan
