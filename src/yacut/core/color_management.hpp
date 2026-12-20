// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 显式输入/输出色彩管理契约（ACES 2.0 + OpenColorIO v2 桌面后端 + 内置轻量兜底后端）：
// - 桌面端（Windows / macOS / Linux）编译接入 BSD-3 OpenColorIO v2，内置 ACES 2.0 Studio/CG 配置
//   并支持加载外部 .ocio 配置文件；
// - 移动端（iOS / Android）不引入 OCIO 重依赖，走轻量 BuiltinColorBackend（Bradford CAT + .cube），
//   未来可无缝在此接口下接入移动端精简版 ACES 而不改动编辑器与 GPU 管线代码；
// - GPU 侧统一消费 BakedColorLut3D（ACEScct Log Shaper + 65³ 浮点 3D LUT），零动态着色器编译膨胀。

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/core/cube_lut.hpp"
#include "yacut/core/error.hpp"
#include "yacut/export.hpp"
#include "yacut/core/video_types.hpp"

namespace yacut::core {

struct ColorManagementConfig {
  // 是否启用显式色彩管理后端（WorkingColorSpace::aces_cg 或显式指定 ocio_config_path /
  // creative_lut_cube_path 时自动激活）。
  bool enabled = false;
  // 外部 .ocio 配置文件路径；为空时在桌面端默认使用 OCIO 内置 ACES 2.0 Studio/CG 配置。
  std::string ocio_config_path;
  // 可选指定 OCIO 内置配置名称（为空自动选择推荐的 ACES 2.0 Studio/CG 配置）。
  std::string ocio_builtin_config;
  // 可选工作色彩空间名称覆盖（为空时按 WorkingColorSpace 推导，如 "ACEScg"）。
  std::string working_color_space;
  // 可选输出 Display / View / Look 覆盖（为空时按目标 ColorInfo 自动匹配）。
  std::string display_name;
  std::string view_name;
  std::string look_name;
  // 可选外部 .cube 3D LUT 文件路径（叠加于输出显示/导出阶段）。
  std::string creative_lut_cube_path;
  // 烘焙 3D LUT 网格边长（默认 65³，配合 ACEScct Log Shaper 兼顾精度与显存占用）。
  std::uint32_t lut_edge_size = 65U;
};

class IColorManagementBackend {
 public:
  virtual ~IColorManagementBackend() = default;

  virtual std::string_view backend_name() const noexcept = 0;
  virtual std::string_view active_config_name() const noexcept = 0;
  virtual bool is_ocio() const noexcept = 0;

  // 烘焙输入变换（IDT：源素材色彩 -> 工作线性空间），结果按变换键内部缓存复用。
  // 返回 nullptr 表示无需 3D LUT（可由常规解析 EOTF + Bradford 3×3 矩阵直通）。
  virtual std::shared_ptr<const BakedColorLut3D> bake_input_lut(
      const ColorInfo& src_color, ColorPrimaries working_primaries,
      std::string_view src_space_override = {}) const = 0;

  // 烘焙输出变换（ODT / Display View + 可选 Look / .cube LUT：工作线性空间 -> 目标输出色彩）。
  // 返回 nullptr 表示无需 3D LUT。
  virtual std::shared_ptr<const BakedColorLut3D> bake_output_lut(
      ColorPrimaries working_primaries, const ColorInfo& dst_color,
      std::string_view display_override = {}, std::string_view view_override = {}) const = 0;

  // CPU 直算输入变换（rgb_triplets 长度须为 3 的倍数，就地修改），用于无 GPU / 单测对账。
  virtual Status apply_input_cpu(std::span<float> rgb_triplets, const ColorInfo& src_color,
                                 ColorPrimaries working_primaries,
                                 std::string_view src_space_override = {}) const = 0;

  // CPU 直算输出变换（rgb_triplets 长度须为 3 的倍数，就地修改），用于无 GPU / 单测对账。
  virtual Status apply_output_cpu(std::span<float> rgb_triplets,
                                  ColorPrimaries working_primaries,
                                  const ColorInfo& dst_color,
                                  std::string_view display_override = {},
                                  std::string_view view_override = {}) const = 0;

  virtual std::vector<std::string> color_spaces() const = 0;
  virtual std::vector<std::string> displays() const = 0;
  virtual std::vector<std::string> views(std::string_view display) const = 0;
};

// 查询当前构建是否启用了桌面 OpenColorIO v2 支持。
YACUT_API bool ocio_backend_available() noexcept;

// 按配置构建色彩管理后端：
// - 桌面端启用 OCIO 时优先构建 OcioColorBackend（若显式指定非法 ocio_config_path 则返回错误）；
// - 移动端或无 OCIO 构建时返回 BuiltinColorBackend（支持 Bradford CAT + 外部 .cube 3D LUT）。
YACUT_API Expected<std::unique_ptr<IColorManagementBackend>> create_color_management_backend(
    const ColorManagementConfig& config = {});

}  // namespace yacut::core
