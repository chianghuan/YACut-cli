// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 动态特效参数求值器抽象（IEffectParamEvaluator）与 Phase 1 无脚本直通实现
// （DirectUniformEvaluator）。
// 输出 EffectEvalPlan { std::vector<PassDispatch> }，无缝承接 Phase 4 Lua 5.4 脚本与
// Phase 5 Multi-Pass 声明式编排。

#include <cstddef>
#include <cstdint>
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

struct PassDispatch {
  std::string shader_name;  // 为空表示使用 package.entry_shader
  float scale = 1.0F;       // Phase 5 Multi-Pass 临时 RT 缩放比例
  std::string output = "final";
  std::vector<PassTextureBinding> textures;
  std::vector<std::byte> uniform_bytes;
};

struct EffectEvalPlan {
  std::vector<PassDispatch> passes;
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
