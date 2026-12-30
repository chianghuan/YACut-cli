// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 动态特效参数求值器抽象（IEffectParamEvaluator）与 Phase 1 无脚本直通实现
// （DirectUniformEvaluator）。
// 输出 EffectEvalPlan { std::vector<PassDispatch> }，无缝承接 Phase 4 Lua 5.4 脚本与
// Phase 5 Multi-Pass 声明式编排。

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "yacut/core/animation/anim_track.hpp"
#include "yacut/core/error.hpp"
#include "yacut/effect/effect_manifest.hpp"
#include "yacut/effect/effect_package.hpp"

namespace yacut::effect {

// 单次特效求值允许调度的最大 Pass 数量上限（Phase 5 Multi-Pass 显存安全红线，跨 evaluator 与
// TransitionOp 共享同一事实源）。
inline constexpr std::size_t kMaxPassesPerEffect = 16U;

// 按 Pass 缩放比例计算实际渲染目标维度（四舍五入且保底 >= 1），
// 由 LuaEffectParamEvaluator、TransitionOp 与基准测试共用单一事实源（SSOT）。
inline std::uint32_t scale_pass_dimension(std::uint32_t dim, float scale) noexcept {
  if (dim == 0U) {
    return 0U;
  }
  const double scaled = static_cast<double>(dim) * static_cast<double>(scale);
  if (!(scaled > 0.0)) {
    return 1U;
  }
  constexpr double kMaxDim = static_cast<double>(std::numeric_limits<std::uint32_t>::max());
  if (scaled >= kMaxDim - 0.5) {
    return std::numeric_limits<std::uint32_t>::max();
  }
  const auto rounded = static_cast<std::uint32_t>(std::llround(scaled));
  return rounded < 1U ? 1U : rounded;
}

struct SystemUniforms {
  float progress = 0.0F;
  float duration_sec = 0.0F;
  float width = 0.0F;
  float height = 0.0F;

  float aspect() const noexcept { return height > 0.0F ? (width / height) : 1.0F; }
};

struct NamedEvaluatedArg {
  std::string name;
  core::EvaluatedValue value = 0.0;
};

using EvaluatedArgs = std::vector<NamedEvaluatedArg>;

struct PassTextureBinding {
  std::uint32_t binding = 0;
  std::string name;
  TextureSource source = TextureSource::input_a;
  std::string resource_ref;  // package_asset 时为相对路径，prev_pass/builtin 时为目标名
  SamplerFilter filter = SamplerFilter::linear;
  SamplerAddress address = SamplerAddress::clamp_to_edge;
};

enum class PassKind : std::uint8_t {
  custom_shader = 0,
  vector_canvas = 1,
};

struct PassDispatch {
  PassKind kind = PassKind::custom_shader;
  std::string shader_name;  // kind == custom_shader 时有效；为空表示使用 package.entry_shader
  // kind == vector_canvas 时有效：持有 yacut::vector::VectorScene::opaque_payload()，
  // 严守 0 上游 GPU 纹理输入（textures 恒为空）！
  std::shared_ptr<const void> vector_scene;
  float vector_source_width = 0.0F;
  float vector_source_height = 0.0F;

  float scale = 1.0F;       // Phase 5 Multi-Pass 临时 RT 缩放比例
  std::string output = "final";
  std::vector<PassTextureBinding> textures;
  std::vector<std::byte> uniform_bytes;
};

struct PortExport {
  std::string port_name;   // 对应 manifest.outputs[i]，如 "final"、"mask"
  std::string source_ref;  // 合法值："final" | "rt_<name>" | "input_a" | "input_b"

  bool operator==(const PortExport&) const noexcept = default;
};

struct EffectEvalPlan {
  std::vector<PassDispatch> passes;
  // 与 package.manifest.outputs 一一对齐（长度 == manifest.outputs.size()）；
  // 单输出包缺省为 { PortExport{"final", "final"} }。
  std::vector<PortExport> exports;
  std::vector<std::string> warnings;
};

class IEffectParamEvaluator {
 public:
  virtual ~IEffectParamEvaluator() = default;

  virtual core::Expected<EffectEvalPlan> evaluate(const EffectPackage& package,
                                                  const SystemUniforms& sys,
                                                  const EvaluatedArgs& args,
                                                  bool working_color_is_linear) const = 0;
};

// MVP 默认直通求值器（零 Lua 开销）：
// - 自动注入 system uniforms（u_progress / u_duration_sec / u_resolution / u_aspect）；
// - 按 field.param（缺省为 field.name）映射 args，缺失或类型不匹配时回退 manifest 默认值并记录 warning；
// - 自动转换 f64->f32、i64->i32/u32、color_rgba->vec4（working_color_is_linear 为真时对 RGB 执行 srgb_to_linear）；
// - 严格按 std140 偏移打包字节流。
class DirectUniformEvaluator final : public IEffectParamEvaluator {
 public:
  core::Expected<EffectEvalPlan> evaluate(const EffectPackage& package,
                                          const SystemUniforms& sys,
                                          const EvaluatedArgs& args,
                                          bool working_color_is_linear) const override;
};

}  // namespace yacut::effect
