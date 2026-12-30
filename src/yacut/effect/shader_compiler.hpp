// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 内置运行期 GLSL -> SPIR-V 1.3 -> 安全门禁 -> std140 反射 -> MSL 2.3 编译器。
// - 静态集成裁剪版 Khronos glslang 与 SPIRV-Cross（本头文件零第三方头与符号泄漏）；
// - 支持 Full GLSL 450 与 AI 极简 Body-Only（`vec4 effect_main(vec2 uv)`）双语法输入，
//   并输出精确回映至用户源码行的结构化编译诊断；
// - 严格对齐 tools/pack_yafx.py 的四道跨平台门禁：SPIR-V 1.3 (Vulkan 1.1 Core)、
//   OpCapability 白名单、零 OpExtension、UBO <= 16 KB (16B 尾对齐)、纹理槽 <= 8、
//   以及 MSL 2.3 1:1 资源槽位映射（--msl-decoration-binding + entry_point 重命名）。

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "yacut/core/error.hpp"
#include "yacut/effect/effect_manifest.hpp"

namespace yacut::effect {

enum class GlslSourceSyntax : std::uint8_t {
  full_glsl_450 = 0,
  body_only = 1,
};

struct ShaderCompileDiagnostic {
  std::string shader_name;
  int line = 0;
  int column = 0;
  std::string message;

  bool operator==(const ShaderCompileDiagnostic&) const noexcept = default;
};

struct ShaderCompileRequest {
  std::string_view glsl_source;
  std::string shader_name = "entry_shader";
  std::string entry_point = "frag_main";
  EffectKind effect_kind = EffectKind::filter;
  bool has_script = false;
  // 单文件 .frag 独立语法/门禁检查模式：允许未提供 params[] / textures[] 元数据时反射任意合法字段与槽位。
  bool standalone_shader_check = false;
  std::span<const EffectParamDecl> params;
  // nullptr 表示 manifest 未显式声明 textures[]（由编译器按反射自动推导）；
  // 非空指针表示 manifest 显式声明了 textures[]（校验实际采样槽位存在且名称一致）。
  const std::vector<EffectTextureSlot>* declared_textures = nullptr;
  // 可选显式 uniform -> param 映射表（键为 GLSL uniform 字段名，值为草稿参数名；空串表示不绑定参数）。
  const std::unordered_map<std::string, std::string>* uniform_map = nullptr;
};

struct CompiledGlslShader {
  GlslSourceSyntax syntax = GlslSourceSyntax::full_glsl_450;
  std::vector<std::byte> vulkan_spv;
  std::string metal_msl;
  std::string entry_point = "frag_main";
  UniformBufferLayout uniform_buffer;
  std::vector<EffectTextureSlot> textures;
};

// 检测 GLSL 源码模式：跳过前导 BOM / 空白 / 单行与多行注释后以 `#version` 开头则为 Full GLSL 450，
// 否则按 Body-Only（`vec4 effect_main(vec2 uv)`）模板模式拼接编译。
GlslSourceSyntax detect_glsl_source_syntax(std::string_view glsl_source) noexcept;

// 编译单份明文 GLSL 片段着色器，产出 SPIR-V 1.3、MSL 2.3 与反射出的 std140 UBO / 纹理布局。
// 失败时绝不抛异常，返回 ErrorCode 并在 diagnostics（若非空）中追加精确行号诊断。
core::Expected<CompiledGlslShader> compile_glsl_shader(
    const ShaderCompileRequest& request,
    std::vector<ShaderCompileDiagnostic>* diagnostics = nullptr);

}  // namespace yacut::effect
