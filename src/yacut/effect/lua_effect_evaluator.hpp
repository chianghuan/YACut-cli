// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Phase 4 + Milestone 3/4: Lua 5.4 纯函数沙箱参数与双模矢量画布求值器（LuaEffectParamEvaluator）。
// - 无脚本特效包（!pkg.manifest.script.has_value()）直接零开销委派 DirectUniformEvaluator，
//   不触碰也不懒创建 lua_State；
// - 有脚本特效包在隔离的 Lua 5.4 沙箱中执行：
//   * 开放 base 安全子集、只读代理包装的 math / string / table / json，以及四大原生只读模块
//     svg.* / canvas.*（含 SkSL / Perlin Noise / HDR Gradients 内置画笔）/ anim.* / text.*；
//   * 彻底禁用 io/os/package/debug/dofile/loadfile/load/require/collectgarbage/raw*/getmetatable/
//     setmetatable/_G；
//   * 支持分级指令/内存配额（Uniform 滤镜/转场默认 10,000 指令 / 2 MiB，Generator / CanvasPass
//     默认 100,000 指令 / 8 MiB，自定义更严配额优先）；
//   * 原生支持 PassKind::vector_canvas（0 上游 GPU 纹理输入）与 outputs[] / exports{} 多端口导出。

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "yacut/effect/effect_evaluator.hpp"
#include "yacut/text/font_registry.hpp"

namespace yacut::effect {

struct LuaSandboxConfig {
  // 单次脚本求值允许执行的最大 Lua VM 指令数（默认 10000，触发 LUA_MASKCOUNT 强制中止）。
  std::uint32_t max_instructions = 10000U;
  // 单个 lua_State 的严格内存上限（字节，默认 2 MiB）。
  std::size_t max_memory_bytes = std::size_t{2} * 1024U * 1024U;
  // 当 manifest.kind == EffectKind::generator、包内无着色器或脚本调用 svg.*/canvas.* 时启用的扩展配额；
  // 若调用方显式定制了 max_instructions / max_memory_bytes，则以调用方显式配额为准。
  std::uint32_t canvas_max_instructions = 100000U;
  std::size_t canvas_max_memory_bytes = std::size_t{8} * 1024U * 1024U;
  // 每次成功求值后的增量 GC 步长（KiB）。
  int gc_step_size_kb = 8;
  // 单 VM 内缓存的最大已编译脚本数量。
  std::size_t max_cached_chunks = 64U;
  // 单求值器内缓存的最大静态 SVG / Canvas 子场景数量。
  std::size_t max_cached_vector_items = 64U;
};

class LuaEffectParamEvaluator final : public IEffectParamEvaluator {
 public:
  explicit LuaEffectParamEvaluator(LuaSandboxConfig config = {});
  ~LuaEffectParamEvaluator() override;

  LuaEffectParamEvaluator(const LuaEffectParamEvaluator&) = delete;
  LuaEffectParamEvaluator& operator=(const LuaEffectParamEvaluator&) = delete;
  LuaEffectParamEvaluator(LuaEffectParamEvaluator&&) noexcept;
  LuaEffectParamEvaluator& operator=(LuaEffectParamEvaluator&&) noexcept;

  core::Expected<EffectEvalPlan> evaluate(const EffectPackage& package,
                                          const SystemUniforms& sys,
                                          const EvaluatedArgs& args,
                                          bool working_color_is_linear) const override;

  // 可选注入工程字体快照（供 text.measure / text.break_lines / c:draw_text 使用；
  // 未注入时首次使用自动懒加载内置 Inter / Noto Sans SC 确定性默认字体快照）。
  void set_font_snapshot(text::FontRegistrySnapshot fonts);

  // 诊断/测试辅助：查询当前 VM 堆内存占用（未初始化时为 0）及最近一次错误信息。
  std::size_t current_memory_bytes() const noexcept;
  std::string last_error_message() const;

 private:
  struct Impl;
  DirectUniformEvaluator direct_fallback_;
  mutable std::unique_ptr<Impl> impl_;
};

}  // namespace yacut::effect
