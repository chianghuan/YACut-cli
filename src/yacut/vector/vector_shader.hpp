// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Pimpl 封装的一等公民内置程序化画笔（底层基于 SkRuntimeEffect SkSL + SkPerlinNoiseShader +
// SkGradientShader，公开头零 <Sk*.h> 暴露）：
// - 支持按 SkSL 源码 SHA-256 线程安全 LRU 编译缓存、Uniform/Child 自动反射校验；
// - 支持 Perlin Fractal / Turbulence 程序化噪波（可选无缝平铺尺寸）；
// - 支持保留 > 1.0 线性浮点 HDR 超白能量的 Linear / Radial / Sweep 三大渐变与局部 2D 矩阵派生。

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/core/error.hpp"
#include "yacut/export.hpp"

namespace yacut::vector {

// 支持 > 1.0 超白线性 HDR 浮点的 RGBA 颜色（Straight Alpha 输入，C++ 侧自动绑定 SkColor4f）。
struct VectorColor4f {
  float r = 0.0F;
  float g = 0.0F;
  float b = 0.0F;
  float a = 1.0F;
};

struct VectorGradientStop {
  float offset = 0.0F;
  VectorColor4f color{};
};

struct VectorLinearGradient {
  float x0 = 0.0F;
  float y0 = 0.0F;
  float x1 = 0.0F;
  float y1 = 0.0F;
  std::vector<VectorGradientStop> stops;
};

enum class VectorTileMode : std::uint8_t {
  clamp = 0,
  repeat = 1,
  mirror = 2,
  decal = 3,
};

enum class VectorNoiseKind : std::uint8_t {
  fractal = 0,     // SkShaders::MakeFractalNoise
  turbulence = 1,  // SkShaders::MakeTurbulence
};

struct VectorNoiseOptions {
  VectorNoiseKind kind = VectorNoiseKind::fractal;
  float freq_x = 0.02F;
  float freq_y = 0.02F;
  int octaves = 4;        // 自动 clamp 至 [1, 16]
  float seed = 0.0F;
  int tile_width = 0;     // > 0 && tile_height > 0 时启用无缝平铺 SkISize
  int tile_height = 0;
};

struct VectorRadialGradient {
  float cx = 0.0F;
  float cy = 0.0F;
  float radius = 1.0F;
  VectorTileMode tile_mode = VectorTileMode::clamp;
  bool colors_are_linear = true;
  std::vector<VectorGradientStop> stops;
};

struct VectorSweepGradient {
  float cx = 0.0F;
  float cy = 0.0F;
  float start_angle_deg = 0.0F;
  float end_angle_deg = 360.0F;
  VectorTileMode tile_mode = VectorTileMode::clamp;
  bool colors_are_linear = true;
  std::vector<VectorGradientStop> stops;
};

// SkSL Uniform 动态绑定值（自动对照 SkRuntimeEffect::Uniform 反射表按名校验与转换）。
struct VectorSkslUniformValue {
  std::string name;
  // 支持标量/向量/矩阵 float 数组（1, 2, 3, 4, 9, 16 或数组元素）与 int 数组；
  // 若对应 SkSL uniform 未标注 layout(color) 且 is_srgb_color == true，
  // 自动将 sRGB 转换至线性扩展空间（> 1.0 HDR 浮点值绝不 clamp！）。
  std::vector<float> floats;
  std::vector<std::int32_t> ints;
  bool is_int = false;
  bool is_srgb_color = false;
};

struct VectorSkslChildBinding;

class YACUT_API VectorShader {
 public:
  VectorShader() = default;
  ~VectorShader() = default;

  VectorShader(const VectorShader&) = default;
  VectorShader& operator=(const VectorShader&) = default;
  VectorShader(VectorShader&&) noexcept = default;
  VectorShader& operator=(VectorShader&&) noexcept = default;

  bool valid() const noexcept;

  // 1) SkSL 程序化画笔（SkRuntimeEffect::MakeForShader）：
  //    - 内置线程安全（std::mutex）按 SkSL 源码 SHA-256 索引的有界 LRU 编译缓存（上限 128 个）；
  //    - 按反射表自动匹配 uniforms 与嵌套 child shaders，缺失的数值 uniform 默认零初始化；
  //    - SkSL 语法错误或类型/维度不匹配时返回 ErrorCode::invalid_argument 并在 error_out 填入精确错误文本。
  static core::Expected<VectorShader> make_runtime_sksl(
      std::string_view sksl_source,
      std::span<const VectorSkslUniformValue> uniforms = {},
      std::span<const VectorSkslChildBinding> children = {},
      std::string* error_out = nullptr);

  // 2) Perlin 分形 / 湍流噪波画笔（SkShaders::MakeFractalNoise / MakeTurbulence）。
  static VectorShader make_noise(const VectorNoiseOptions& options);

  // 3) 支持 > 1.0 线性浮点 HDR 节点的三大渐变画笔。
  static VectorShader make_linear_gradient(const VectorLinearGradient& grad,
                                           VectorTileMode tile_mode = VectorTileMode::clamp,
                                           bool colors_are_linear = true);
  static VectorShader make_radial_gradient(const VectorRadialGradient& grad);
  static VectorShader make_sweep_gradient(const VectorSweepGradient& grad);

  // 返回附加局部 2D 变换（translate / rotate / scale）后的派生画笔（SkShader::makeWithLocalMatrix）。
  VectorShader with_local_transform(float tx, float ty, float sx, float sy,
                                    float rotate_deg) const;

  // 诊断/单测辅助：查询 SkSL 编译缓存统计（受同一缓存互斥锁保护）。
  static std::size_t runtime_sksl_cache_size() noexcept;
  static std::uint64_t runtime_sksl_compile_count() noexcept;
  static std::uint64_t runtime_sksl_cache_hit_count() noexcept;
  static void clear_runtime_sksl_cache() noexcept;

  struct Impl;
  const std::shared_ptr<const Impl>& impl() const noexcept { return impl_; }

 private:
  explicit VectorShader(std::shared_ptr<const Impl> impl) noexcept;
  std::shared_ptr<const Impl> impl_;
};

struct VectorSkslChildBinding {
  std::string name;
  VectorShader shader;
};

}  // namespace yacut::vector
