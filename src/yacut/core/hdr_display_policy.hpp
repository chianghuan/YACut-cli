// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 跨平台 HDR 监视器直通预览策略（Metal EDR + Vulkan HDR10/scRGB SwapChain 共享 SSOT）：
// - 无平台/图形 SDK 依赖（零 Vulkan / Metal / AppKit 头文件），可在全部平台单测覆盖；
// - 统一约定：引擎内部线性 HDR 工作空间（rgba16f + bt2020）以 1.0 == 203 nits（ITU-R BT.2408）；
//   * macOS Metal EDR（ExtendedLinear*）同样以 1.0 == SDR 参考白，线性值直接直通；
//   * Vulkan HDR10（A2B10G10R10_UNORM + VK_COLOR_SPACE_HDR10_ST2084_EXT）乘以 203.0 后经 ST.2084 PQ 输出；
//   * Vulkan scRGB（R16G16B16A16_SFLOAT + VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT）按 1.0 == 80 nits，
//     线性值乘以 203.0 / 80.0 = 2.5375 后输出（色域转 BT.709/sRGB 原色，允许负值表达广色域）。

#include <cstdint>
#include <span>

#include "yacut/core/color_math.hpp"
#include "yacut/hal/media_info.hpp"
#include "yacut/hal/renderer.hpp"

namespace yacut::core {

enum class HdrDisplayMode : std::uint8_t {
  sdr = 0,              // 标准 SDR（BGRA8/RGBA8 + sRGB），超 1.0 高光自动走 BT.2390 软滚降
  hdr10_pq = 1,         // Vulkan HDR10（A2B10G10R10_UNORM + ST.2084 PQ + BT.2020）
  extended_linear = 2,  // Metal EDR（RGBA16F + ExtendedLinear*）或 Vulkan scRGB（RGBA16F + Extended sRGB Linear）
};

// 与 Vulkan VkFormat / VkColorSpaceKHR 数值严格一致（摘自 Vulkan 1.3 规范），便于跨平台零头文件单测。
inline constexpr std::uint32_t kVkFormatR8G8B8A8Unorm = 37U;
inline constexpr std::uint32_t kVkFormatB8G8R8A8Unorm = 44U;
inline constexpr std::uint32_t kVkFormatA2B10G10R10UnormPack32 = 64U;
inline constexpr std::uint32_t kVkFormatR16G16B16A16Sfloat = 97U;

inline constexpr std::uint32_t kVkColorSpaceSrgbNonlinearKhr = 0U;
inline constexpr std::uint32_t kVkColorSpaceExtendedSrgbLinearExt = 1000104002U;
inline constexpr std::uint32_t kVkColorSpaceHdr10St2084Ext = 1000104008U;

// Windows scRGB 规范：1.0 == 80 nits，而引擎线性工作空间 1.0 == 203 nits。
inline constexpr float kScRgbLinearScaleFrom203Nits =
    color_math::kSdrReferenceWhiteNits / 80.0F;

struct VulkanSurfaceFormatCandidate {
  std::uint32_t format = 0;
  std::uint32_t color_space = 0;
};

struct VulkanSwapchainFormatChoice {
  std::uint32_t format = kVkFormatB8G8R8A8Unorm;
  std::uint32_t color_space = kVkColorSpaceSrgbNonlinearKhr;
  HdrDisplayMode mode = HdrDisplayMode::sdr;
  bool valid = false;
};

// 判断一帧合成输出是否携带宽色域或 HDR 线性动态范围，值得激活 HDR 监视器直通。
inline bool frame_prefers_hdr_passthrough(hal::PixelFormat pixel_format,
                                          const hal::ColorInfo& color) noexcept {
  if (pixel_format != hal::PixelFormat::rgba16f && pixel_format != hal::PixelFormat::rgb10a2) {
    return false;
  }
  return color.primaries == hal::ColorPrimaries::bt2020 ||
         color.primaries == hal::ColorPrimaries::display_p3 ||
         color.transfer == hal::TransferFunction::pq ||
         color.transfer == hal::TransferFunction::hlg ||
         color.bit_depth == hal::BitDepth::bit10 ||
         color.bit_depth == hal::BitDepth::bit12;
}

// Vulkan SwapChain 表面格式协商：
// - 开启 prefer_hdr 且支持 VK_EXT_swapchain_colorspace 时：
//   1. 优先 A2B10G10R10_UNORM_PACK32 + HDR10_ST2084_EXT（绝对亮度 PQ，Win/Linux 语义完全一致）；
//   2. 其次 R16G16B16A16_SFLOAT + EXTENDED_SRGB_LINEAR_EXT（scRGB 浮点线性直通）；
//   3. 均不可用时平滑回落至 SDR B8G8R8A8_UNORM / R8G8B8A8_UNORM + SRGB_NONLINEAR_KHR。
inline VulkanSwapchainFormatChoice select_vulkan_swapchain_format(
    std::span<const VulkanSurfaceFormatCandidate> candidates, bool prefer_hdr,
    bool swapchain_colorspace_supported) noexcept {
  VulkanSwapchainFormatChoice out{};
  if (candidates.empty()) {
    return out;
  }

  if (prefer_hdr && swapchain_colorspace_supported) {
    for (const auto& c : candidates) {
      if (c.format == kVkFormatA2B10G10R10UnormPack32 &&
          c.color_space == kVkColorSpaceHdr10St2084Ext) {
        out.format = c.format;
        out.color_space = c.color_space;
        out.mode = HdrDisplayMode::hdr10_pq;
        out.valid = true;
        return out;
      }
    }
    for (const auto& c : candidates) {
      if (c.format == kVkFormatR16G16B16A16Sfloat &&
          c.color_space == kVkColorSpaceExtendedSrgbLinearExt) {
        out.format = c.format;
        out.color_space = c.color_space;
        out.mode = HdrDisplayMode::extended_linear;
        out.valid = true;
        return out;
      }
    }
  }

  // SDR 回落：优先 BGRA8_UNORM + sRGB，其次 RGBA8_UNORM + sRGB，最后首项兜底。
  out.format = candidates[0].format;
  out.color_space = candidates[0].color_space;
  out.mode = HdrDisplayMode::sdr;
  out.valid = true;
  for (const auto& c : candidates) {
    if (c.format == kVkFormatB8G8R8A8Unorm && c.color_space == kVkColorSpaceSrgbNonlinearKhr) {
      out.format = c.format;
      out.color_space = c.color_space;
      return out;
    }
    if (c.format == kVkFormatR8G8B8A8Unorm && c.color_space == kVkColorSpaceSrgbNonlinearKhr) {
      out.format = c.format;
      out.color_space = c.color_space;
    }
  }
  return out;
}

// 确定目标显示模式对应的目标色域原色（用于计算工作空间 → 显示器 3×3 线性矩阵）。
inline hal::ColorPrimaries target_primaries_for_hdr_mode(HdrDisplayMode mode,
                                                         hal::ColorPrimaries src_primaries) noexcept {
  switch (mode) {
    case HdrDisplayMode::hdr10_pq:
      return hal::ColorPrimaries::bt2020;
    case HdrDisplayMode::extended_linear:
      // Metal EDR 直接按源色域匹配 ExtendedLinear* 色彩空间；Vulkan scRGB 固定为 BT.709 原色。
      return color_math::effective_primaries(src_primaries);
    case HdrDisplayMode::sdr:
      return hal::ColorPrimaries::bt709;
  }
  return hal::ColorPrimaries::bt709;
}

// 打包 Vulkan PresentPC::color_flags：
// bit 0: src_is_linear（rgba16f 线性输入）
// bits 1..2: dst_mode（0=SDR sRGB, 1=HDR10 ST.2084 PQ, 2=Extended Linear scRGB）
inline constexpr std::uint32_t pack_vulkan_present_color_flags(bool src_is_linear,
                                                               HdrDisplayMode dst_mode) noexcept {
  return (src_is_linear ? 1U : 0U) | (static_cast<std::uint32_t>(dst_mode) << 1U);
}

}  // namespace yacut::core
