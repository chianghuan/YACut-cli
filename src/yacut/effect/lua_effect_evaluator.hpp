// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Phase 4: Lua 5.4 纯函数沙箱参数求值器（LuaEffectParamEvaluator）。
// - 无脚本特效包（!pkg.manifest.script.has_value()）直接零开销委派 DirectUniformEvaluator，
//   不触碰也不懒创建 lua_State；
// - 有脚本特效包在隔离的 Lua 5.4 沙箱中执行：
//   * 仅开放 base 安全子集（assert/error/ipairs/next/pairs/pcall/select/tonumber/tostring/
//     type/xpcall）与只读代理包装的 math / string / table；彻底禁用 io/os/package/debug/
//     dofile/loadfile/load/require/collectgarbage/raw*/getmetatable/setmetatable/_G；
//   * LUA_MASKCOUNT 指令数上限拦截死循环（含防 pcall 吞错重武装）；
//   * 自定义 lua_Alloc 严格限制单 VM 堆内存上限（默认 2 MiB）拦截内存炸弹；
//   * 按 pkg.sha256（或源码指纹）缓存已编译 chunk，每次求值注入全新 _ENV 表，跨包与帧间
//     100% 纯函数隔离，帧末清空栈并执行增量 GC；
//   * 单 OpContext 独享独立实例（Player/Exporter/Grabber 无锁并发），内部以 mutex 兜底保护。

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "yacut/effect/effect_evaluator.hpp"

namespace yacut::effect {

struct LuaSandboxConfig {
  // 单次脚本求值允许执行的最大 Lua VM 指令数（默认 10000，触发 LUA_MASKCOUNT 强制中止）。
  std::uint32_t max_instructions = 10000U;
  // 单个 lua_State 的严格内存上限（字节，默认 2 MiB）。
  std::size_t max_memory_bytes = std::size_t{2} * 1024U * 1024U;
  // 每次成功求值后的增量 GC 步长（KiB）。
  int gc_step_size_kb = 4;
  // 单 VM 内缓存的最大已编译脚本数量。
  std::size_t max_cached_chunks = 64U;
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

  // 诊断/测试辅助：查询当前 VM 堆内存占用（未初始化时为 0）及最近一次错误信息。
  std::size_t current_memory_bytes() const noexcept;
  std::string last_error_message() const;

 private:
  struct Impl;
  DirectUniformEvaluator direct_fallback_;
  mutable std::unique_ptr<Impl> impl_;
};

}  // namespace yacut::effect
