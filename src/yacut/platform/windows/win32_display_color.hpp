// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Windows 显示器色彩管理检测与色域/ICC 3D LUT 映射工具（仅 platform/windows 使用）：
// - 检测目标显示器是否已开启 Win11 ACM（自动色彩管理）或 HDR（Advanced Color）；
//   若 DWM 已接管色彩管理则返回直通（matrix.enabled = false, lut3d.size = 0），避免二次压色；
// - 否则优先通过 Windows 原生 WCS/ICM（mscms）将 sRGB → 显示器完整 ICC（含矩阵、TRC/Gamma
//   曲线及校色 3D LUT）一次性烘焙为 33×33×33 的 RGBA16_UNORM 3D LUT 纹理；
// - 若系统未绑定非 sRGB ICC，兜底读取 IDXGIOutput6 原生三原色坐标并烘焙 3D LUT / 3×3 矩阵。
//
// 本头文件不暴露 <windows.h> 或 Vulkan 头文件。

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "yacut/export.hpp"

namespace yacut::platform::windows {

struct DisplayColorMatrix3x3 {
  bool enabled = false;
  bool advanced_color_active = false;
  std::array<float, 4> row0{1.0F, 0.0F, 0.0F, 0.0F};
  std::array<float, 4> row1{0.0F, 1.0F, 0.0F, 0.0F};
  std::array<float, 4> row2{0.0F, 0.0F, 1.0F, 0.0F};
};

// 烘焙后的 sRGB → 目标显示器 3D LUT（尺寸通常为 33×33×33，布局为 [b][g][r] RGBA16_UNORM）。
struct DisplayColorLut3D {
  static constexpr std::uint32_t kDefaultSize = 33;
  std::uint32_t size = 0;
  std::uint64_t generation = 0;
  std::shared_ptr<const std::vector<std::uint16_t>> rgba16_unorm;

  bool valid() const noexcept {
    return size >= 2 && rgba16_unorm != nullptr &&
           rgba16_unorm->size() ==
               static_cast<std::size_t>(size) * size * size * 4U;
  }
};

struct DisplayColorProfile {
  DisplayColorMatrix3x3 matrix;
  DisplayColorLut3D lut3d;
};

// 查询窗口句柄（HWND，不透明指针）所在显示器的完整色彩配置（优先完整 ICC 3D LUT，兜底 EDID 矩阵）。
YACUT_API DisplayColorProfile query_window_display_color_profile(void* hwnd) noexcept;

// 查询窗口句柄（HWND，不透明指针）所在显示器的 sRGB → Display 线性光 3×3 矩阵。
YACUT_API DisplayColorMatrix3x3 query_window_display_color(void* hwnd) noexcept;

// 从原始 ICC Profile 字节流解析 rXYZ / gXYZ / bXYZ 并计算 sRGB → Display 3×3 矩阵（供单测与内部调用）。
YACUT_API DisplayColorMatrix3x3 compute_display_color_from_icc(const std::uint8_t* icc_data,
                                                               std::size_t icc_size) noexcept;

// 从显示器 CIE xy 原生三原色与白点计算 sRGB → Display 3×3 矩阵（供单测与 DXGI 兜底调用）。
YACUT_API DisplayColorMatrix3x3 compute_display_color_from_primaries(double rx, double ry,
                                                                     double gx, double gy,
                                                                     double bx, double by,
                                                                     double wx, double wy) noexcept;

// 从原始 ICC 字节流通过 Windows WCS/ICM 烘焙完整 sRGB → Display 3D LUT（含 TRC 与校色 LUT）。
YACUT_API DisplayColorLut3D bake_display_lut3d_from_icc(
    const std::uint8_t* icc_data, std::size_t icc_size,
    std::uint32_t size = DisplayColorLut3D::kDefaultSize) noexcept;

// 从线性光 3×3 矩阵烘焙 sRGB → Display 3D LUT（供 DXGI EDID 兜底与单测使用）。
YACUT_API DisplayColorLut3D bake_display_lut3d_from_matrix(
    const DisplayColorMatrix3x3& matrix,
    std::uint32_t size = DisplayColorLut3D::kDefaultSize) noexcept;

}  // namespace yacut::platform::windows
