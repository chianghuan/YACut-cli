// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 跨平台零拷贝外部显存句柄描述（HAL 纯数据头，禁止包含任何 OS / GPU SDK 头文件）。
//
// 用于将硬件解码器产出的平台显存对象以 TextureKind::platform_buffer 形态直接传入渲染器：
// - Windows D3D11VA -> Vulkan：经 IDXGIResource1::CreateSharedHandle 导出的 NT 句柄（void*）；
// - Linux VA-API -> Vulkan：经 av_hwframe_map(AV_PIX_FMT_DRM_PRIME) 导出的 DMA-BUF fd 组。
//
// 生命周期约定：native_owner 持有底层硬件帧/纹理及句柄关闭 RAII，随 FrameRef 引用计数存活到
// GPU 采样完成，消费者严禁直接关闭原始句柄（Vulkan fd 导入需自行 dup）。

#include <array>
#include <cstdint>
#include <memory>

#include "yacut/hal/renderer.hpp"

namespace yacut::hal {

inline constexpr std::uint32_t kExternalPlatformBufferMagic = 0x59414358U;  // 'YACX'

enum class ExternalMemoryHandleKind : std::uint32_t {
  none = 0,
  win32_nt_handle = 1,  // Windows D3D11 共享纹理 NT HANDLE（VK_KHR_external_memory_win32）
  linux_dma_buf = 2,    // Linux DRM_PRIME DMA-BUF fd（VK_EXT_external_memory_dma_buf）
};

struct ExternalPlatformBufferBox {
  std::uint32_t magic = kExternalPlatformBufferMagic;
  ExternalMemoryHandleKind kind = ExternalMemoryHandleKind::none;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  PixelFormat format = PixelFormat::nv12;  // nv12 / p010

  // Windows D3D11 NT shared handle（HANDLE -> void*，避免污染 HAL 头文件）
  void* win32_nt_handle = nullptr;
  std::uint32_t subresource_index = 0;
  std::uint64_t allocation_size = 0;

  // Linux DRM_PRIME / DMA-BUF 描述（最多 4 object / 4 plane）
  std::uint32_t object_count = 0;
  std::array<int, 4> object_fds{-1, -1, -1, -1};
  std::array<std::uint64_t, 4> object_sizes{0, 0, 0, 0};
  std::array<std::uint64_t, 4> object_modifiers{0, 0, 0, 0};
  std::uint32_t plane_count = 0;
  std::array<std::uint32_t, 4> plane_object_index{0, 0, 0, 0};
  std::array<std::uint32_t, 4> plane_offset{0, 0, 0, 0};
  std::array<std::uint32_t, 4> plane_pitch{0, 0, 0, 0};

  // 保活底层硬件资源（ID3D11Texture2D + CloseHandle / AVFrame DRM_PRIME）。
  std::shared_ptr<const void> native_owner;
};

}  // namespace yacut::hal
