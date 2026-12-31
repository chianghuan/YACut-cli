// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 跨 CPU / Vulkan / Metal 共享 3D LUT 数据结构与标准 .cube 文件解析器：
// - BakedColorLut3D 既承载 OCIO v2 烘焙后的 ACES 2.0 IDT/ODT（配合 ACEScct Log Shaper），
//   也承载外部导入的 .cube 创意/校准 3D LUT；
// - 内存布局统一为 RGBA float32（R 最快、G 次之、B 最慢），可直接上传 GPU 3D 纹理或做 CPU 三线性插值。

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/core/error.hpp"
#include "yacut/core/video_types.hpp"
#include "yacut/export.hpp"

namespace yacut::core {

enum class ColorShaperMode : std::uint8_t {
  none = 0,     // 线性/归一化域 [domain_min, domain_max] 直接映射至 [0, 1]
  acescct = 1,  // 输入先经 ACEScct 对数整形再查表（面向线性 HDR/ACEScg 工作空间，覆盖 ~18 档动态范围）
};

// Look 3D LUT 输入/输出编码空间（builtin: "color_grade" 使用）。
enum class LookLutSpace : std::uint8_t {
  srgb = 0,     // sRGB 传递函数 [0, 1]（默认，兼容常规 .cube 与 shot-match 拟合 LUT）
  bt709 = 1,    // Rec.709 传递函数 [0, 1]
  acescct = 2,  // ACEScct Log 编码 [0, 1]（支持 HDR > 1.0 线性高光）
  linear = 3,   // 线性工作空间直接索引 [domain_min, domain_max]
};

YACUT_API std::optional<LookLutSpace> parse_look_lut_space(std::string_view name) noexcept;
YACUT_API std::string_view look_lut_space_name(LookLutSpace space) noexcept;

struct YACUT_API BakedColorLut3D {
  std::uint32_t edge_size = 0;  // 常见为 33 或 65（N x N x N 格点）
  ColorShaperMode shaper = ColorShaperMode::none;
  std::array<float, 3> domain_min{0.0F, 0.0F, 0.0F};
  std::array<float, 3> domain_max{1.0F, 1.0F, 1.0F};
  // RGBA float32 纹理体素：共 edge_size^3 * 4 个 float；索引为 ((b * N + g) * N + r) * 4。
  std::vector<float> rgba;
  std::uint64_t hash = 0;
  std::string description;

  bool valid() const noexcept {
    if (edge_size < 2U || edge_size > 129U) {
      return false;
    }
    const std::size_t expected =
        static_cast<std::size_t>(edge_size) * edge_size * edge_size * 4U;
    return rgba.size() == expected;
  }

  // 计算内容指纹（供 Vulkan / Metal 3D 纹理缓存按 hash 复用，避免重复上传）。
  void compute_hash() noexcept;

  // CPU 精确三线性插值求值（供无 GPU 路径、软渲染兜底与单测对账）。
  std::array<float, 3> evaluate(float r, float g, float b) const noexcept;
};

// 解析标准 Adobe / Iridas .cube 3D LUT 文本（支持 TITLE / LUT_3D_SIZE / DOMAIN_MIN / DOMAIN_MAX）。
YACUT_API Expected<BakedColorLut3D> parse_cube_lut_text(std::string_view text);

// 从本地路径读取并解析 .cube 3D LUT 文件。
YACUT_API Expected<BakedColorLut3D> load_cube_lut_file(std::string_view path);

// 将外部厂商 IDT .cube 3D LUT 预烘焙为输出至目标线性工作空间的 BakedColorLut3D：
// - output_transfer == TransferFunction::linear 时不做 EOTF 转换；
// - output_transfer 为 sdr/srgb/pq/hlg（或 unspecified 时默认 sdr）时补转线性光；
// - output_primaries != working_primaries 时应用 Bradford 3x3 色域矩阵转换至 working_primaries。
YACUT_API BakedColorLut3D bake_idt_cube_lut(const BakedColorLut3D& raw_lut,
                                            TransferFunction output_transfer,
                                            ColorPrimaries output_primaries,
                                            ColorPrimaries working_primaries);

// 将外部 Look .cube 3D LUT 预烘焙为输出至目标线性工作空间的 BakedColorLut3D：
// - 保留原 LUT 的输入格点间距（input_space: srgb / bt709 / acescct / linear）与 domain_min/max；
// - 将所有输出体素按 input_space 逆传递函数预转至线性光，使 GPU/CPU 仅需 1 次输入 shaper +
//   1 次硬件 3D 查表即可直接得到线性工作空间 RGB。
YACUT_API BakedColorLut3D bake_look_cube_lut(const BakedColorLut3D& raw_lut,
                                             LookLutSpace input_space,
                                             ColorPrimaries working_primaries);

// CPU 侧按 LookLutSpace 对预烘焙 Look 3D LUT 执行单像素 shaper + 域归一化 + 三线性插值求值。
YACUT_API std::array<float, 3> evaluate_look_lut(const BakedColorLut3D& baked_lut,
                                                 LookLutSpace input_space, float r, float g,
                                                 float b) noexcept;

}  // namespace yacut::core
