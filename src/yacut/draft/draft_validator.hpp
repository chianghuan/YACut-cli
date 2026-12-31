// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Draft v1 字段级校验器（纯 C++20，零 FFmpeg 依赖，nlohmann/json.hpp 隔离在 .cpp 中）。
//
// 提供面向开发者与 AI Agent 的结构化 JSON Pointer 诊断报告：
// - JSON 语法错误定位（含解析错误详情）；
// - L3 画布与素材路径/色彩管理校验（可选资源根文件系统可达性检查）；
// - L2 轨道/片段/特效/转场拓扑不变量与 ID 唯一性校验；
// - L1 参数类型、裁剪比例、混合模式、关键帧单调性与有限数校验；
// - 串联 parse_draft() 并去重透出底层解析器告警。

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/export.hpp"

namespace yacut::draft {

enum class ValidationSeverity : std::uint8_t { info = 0, warning, error };

struct ValidationIssue {
  ValidationSeverity severity = ValidationSeverity::error;
  std::string path;
  std::string code;
  std::string message;
  std::string hint;
};

struct YACUT_API ValidationReport {
  std::vector<ValidationIssue> issues;

  bool has_errors() const noexcept;
  bool has_warnings() const noexcept;
  bool ok() const noexcept { return !has_errors(); }
};

struct ValidationOptions {
  std::string resource_root;
  bool check_asset_files = false;
  bool require_bundled_fonts = false;
  // 已在宿主 EffectPackageRegistry 注册的逻辑特效包 ID 列表；
  // transitions[].asset / clips[].effects[].asset 若既未在 assets{} 声明又不在此列表中，
  // 将直接报 UNKNOWN_EFFECT_ASSET error，避免运行期静默降级。
  std::vector<std::string> registered_effect_packages;
};

YACUT_API ValidationReport validate_draft_json(std::string_view json_text,
                                               const ValidationOptions& options = {});

}  // namespace yacut::draft
