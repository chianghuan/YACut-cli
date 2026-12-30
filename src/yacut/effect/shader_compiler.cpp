// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/effect/shader_compiler.hpp"

#include <SPIRV/GlslangToSpv.h>
#include <SPIRV/Logger.h>
#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>
#include <spirv_msl.hpp>
#include <spirv_parser.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "yacut/effect/spirv_validator.hpp"

namespace yacut::effect {
namespace {

using core::AnimValueType;
using core::ErrorCode;

bool is_ident_start(char ch) noexcept {
  const auto u = static_cast<unsigned char>(ch);
  return std::isalpha(u) != 0 || ch == '_';
}

bool is_ident_char(char ch) noexcept {
  const auto u = static_cast<unsigned char>(ch);
  return std::isalnum(u) != 0 || ch == '_';
}

bool is_valid_glsl_identifier(std::string_view name) noexcept {
  if (name.empty() || !is_ident_start(name.front())) {
    return false;
  }
  for (const char ch : name) {
    if (!is_ident_char(ch)) {
      return false;
    }
  }
  return true;
}

bool is_system_uniform_name(std::string_view name) noexcept {
  return name == "u_progress" || name == "u_duration_sec" || name == "u_resolution" ||
         name == "u_aspect";
}

// 词法级扫描（跳过注释与字符串字面量），判断源码中是否出现了指定标识符 Token。
bool contains_identifier_token(std::string_view src, std::string_view ident) noexcept {
  if (ident.empty()) {
    return false;
  }
  std::size_t i = 0U;
  while (i < src.size()) {
    const char c = src[i];
    if (c == '/' && i + 1U < src.size()) {
      if (src[i + 1U] == '/') {
        i += 2U;
        while (i < src.size() && src[i] != '\n') {
          ++i;
        }
        continue;
      }
      if (src[i + 1U] == '*') {
        i += 2U;
        while (i + 1U < src.size() && !(src[i] == '*' && src[i + 1U] == '/')) {
          ++i;
        }
        i = (i + 1U < src.size()) ? (i + 2U) : src.size();
        continue;
      }
    }
    if (is_ident_start(c)) {
      const std::size_t start = i;
      ++i;
      while (i < src.size() && is_ident_char(src[i])) {
        ++i;
      }
      if (src.substr(start, i - start) == ident) {
        return true;
      }
      continue;
    }
    ++i;
  }
  return false;
}

std::optional<std::string_view> param_type_to_glsl(AnimValueType type) noexcept {
  switch (type) {
    case AnimValueType::f64:
      return "float";
    case AnimValueType::i64:
      return "int";
    case AnimValueType::boolean:
      return "bool";
    case AnimValueType::vec2:
      return "vec2";
    case AnimValueType::vec3:
      return "vec3";
    case AnimValueType::vec4:
    case AnimValueType::color_rgba:
      return "vec4";
    case AnimValueType::big_number:
    case AnimValueType::string:
      return std::nullopt;
  }
  return std::nullopt;
}

int count_user_source_lines(std::string_view src) noexcept {
  if (src.empty()) {
    return 1;
  }
  std::string_view trimmed = src;
  if (trimmed.back() == '\n') {
    trimmed.remove_suffix(1U);
  }
  int lines = 1;
  for (const char ch : trimmed) {
    if (ch == '\n') {
      ++lines;
    }
  }
  return lines;
}

void push_diagnostic(std::vector<ShaderCompileDiagnostic>* diagnostics,
                     const std::string& shader_name, int line, int column, std::string message) {
  if (diagnostics == nullptr) {
    return;
  }
  diagnostics->push_back(ShaderCompileDiagnostic{
      .shader_name = shader_name,
      .line = line,
      .column = column,
      .message = std::move(message),
  });
}

std::string_view trim_ascii(std::string_view sv) noexcept {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r')) {
    sv.remove_prefix(1U);
  }
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r')) {
    sv.remove_suffix(1U);
  }
  return sv;
}

std::optional<int> parse_positive_int(std::string_view sv) noexcept {
  if (sv.empty()) {
    return std::nullopt;
  }
  int val = 0;
  const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
  if (ec != std::errc{} || ptr != sv.data() + sv.size() || val < 0) {
    return std::nullopt;
  }
  return val;
}

// 解析 glslang InfoLog（开启 EShMsgDisplayErrorColumn 后格式为 `ERROR: 0:<line>:<col>: <msg>`），
// 并在 Body-Only 模式下将越入末尾 main() 包装壳的行号回映夹紧至用户源码末行。
void extract_glslang_diagnostics(std::string_view info_log, const std::string& shader_name,
                                 bool is_body_only, int user_line_count,
                                 std::vector<ShaderCompileDiagnostic>* diagnostics) {
  if (diagnostics == nullptr) {
    return;
  }
  const std::size_t before = diagnostics->size();

  std::size_t pos = 0U;
  while (pos < info_log.size()) {
    const std::size_t eol = info_log.find('\n', pos);
    const std::string_view raw_line =
        (eol == std::string_view::npos) ? info_log.substr(pos) : info_log.substr(pos, eol - pos);
    pos = (eol == std::string_view::npos) ? info_log.size() : (eol + 1U);

    std::string_view line = trim_ascii(raw_line);
    if (line.empty()) {
      continue;
    }

    static constexpr std::string_view kErrPrefix = "ERROR:";
    static constexpr std::string_view kIntErrPrefix = "INTERNAL ERROR:";
    static constexpr std::string_view kUnimplPrefix = "UNIMPLEMENTED:";
    if (line.starts_with(kErrPrefix)) {
      line = trim_ascii(line.substr(kErrPrefix.size()));
    } else if (line.starts_with(kIntErrPrefix)) {
      line = trim_ascii(line.substr(kIntErrPrefix.size()));
    } else if (line.starts_with(kUnimplPrefix)) {
      line = trim_ascii(line.substr(kUnimplPrefix.size()));
    } else {
      continue;
    }

    // 跳过总结计数行（如 "1 compilation errors.  No code generated."）。
    if (line.find("compilation errors.") != std::string_view::npos) {
      continue;
    }

    int err_line = 0;
    int err_col = 0;
    std::string_view msg = line;

    // 匹配 `<src_id>:<line>:<col>: <msg>` 或 `<src_id>:<line>: <msg>`
    const std::size_t c1 = line.find(':');
    if (c1 != std::string_view::npos) {
      const std::size_t c2 = line.find(':', c1 + 1U);
      if (c2 != std::string_view::npos) {
        if (const auto parsed_l = parse_positive_int(line.substr(c1 + 1U, c2 - c1 - 1U))) {
          err_line = *parsed_l;
          const std::size_t c3 = line.find(':', c2 + 1U);
          if (c3 != std::string_view::npos) {
            if (const auto parsed_c = parse_positive_int(line.substr(c2 + 1U, c3 - c2 - 1U))) {
              err_col = *parsed_c;
              msg = trim_ascii(line.substr(c3 + 1U));
            } else {
              msg = trim_ascii(line.substr(c2 + 1U));
            }
          } else {
            msg = trim_ascii(line.substr(c2 + 1U));
          }
        }
      }
    }

    if (is_body_only && err_line > 0) {
      if (err_line > user_line_count) {
        err_line = user_line_count;
      }
    }

    push_diagnostic(diagnostics, shader_name, err_line, err_col, std::string(msg));
  }

  if (diagnostics->size() == before) {
    const std::string_view fallback = trim_ascii(info_log);
    push_diagnostic(diagnostics, shader_name, is_body_only ? 1 : 0, 0,
                    fallback.empty() ? std::string("GLSL compilation failed")
                                     : std::string(fallback));
  }
}

core::Expected<std::string> build_body_only_glsl_source(const ShaderCompileRequest& req,
                                                        std::string* out_err) {
  std::string out;
  out.reserve(req.glsl_source.size() + 768U);
  out += "#version 450\n";
  out += "layout(location = 0) in vec2 v_uv;\n";
  out += "layout(location = 0) out vec4 out_color;\n";
  out += "layout(set = 0, binding = 0, std140) uniform Params {\n";
  out += "  float u_progress;\n";
  out += "  float u_duration_sec;\n";
  out += "  vec2 u_resolution;\n";
  out += "  float u_aspect;\n";

  std::unordered_set<std::string> declared_ubo_fields = {
      "u_progress",
      "u_duration_sec",
      "u_resolution",
      "u_aspect",
  };

  for (const EffectParamDecl& param : req.params) {
    if (!is_valid_glsl_identifier(param.name)) {
      if (out_err != nullptr) {
        *out_err = "Invalid GLSL identifier for param '" + param.name + "'";
      }
      return ErrorCode::invalid_argument;
    }
    const auto glsl_ty = param_type_to_glsl(param.type);
    if (!glsl_ty.has_value()) {
      // 非 GPU Uniform 标量/向量类型（如 string / bignumber，供 Lua 脚本使用）在 UBO 头中跳过。
      continue;
    }
    if (is_system_uniform_name(param.name)) {
      continue;
    }

    std::string field_name;
    if (param.name.starts_with("u_")) {
      field_name = param.name;
    } else {
      const std::string prefixed = "u_" + param.name;
      if (!contains_identifier_token(req.glsl_source, prefixed) &&
          contains_identifier_token(req.glsl_source, param.name)) {
        field_name = param.name;
      } else {
        field_name = prefixed;
      }
    }

    if (declared_ubo_fields.insert(field_name).second) {
      out += "  ";
      out += *glsl_ty;
      out += ' ';
      out += field_name;
      out += ";\n";
    }
  }
  out += "};\n";

  if (req.declared_textures != nullptr) {
    std::vector<const EffectTextureSlot*> sorted_slots;
    sorted_slots.reserve(req.declared_textures->size());
    for (const EffectTextureSlot& slot : *req.declared_textures) {
      if (!is_valid_glsl_identifier(slot.name)) {
        if (out_err != nullptr) {
          *out_err = "Invalid GLSL identifier for texture '" + slot.name + "'";
        }
        return ErrorCode::invalid_argument;
      }
      sorted_slots.push_back(&slot);
    }
    std::sort(sorted_slots.begin(), sorted_slots.end(),
              [](const EffectTextureSlot* a, const EffectTextureSlot* b) {
                return a->binding < b->binding;
              });
    for (const EffectTextureSlot* slot : sorted_slots) {
      out += "layout(set = 0, binding = " + std::to_string(slot->binding) +
             ") uniform sampler2D " + slot->name + ";\n";
    }
  } else {
    if (req.effect_kind == EffectKind::filter) {
      const bool uses_tex_a = contains_identifier_token(req.glsl_source, "u_tex_a") &&
                              !contains_identifier_token(req.glsl_source, "u_input");
      out += "layout(set = 0, binding = 1) uniform sampler2D ";
      out += uses_tex_a ? "u_tex_a" : "u_input";
      out += ";\n";
    } else if (req.effect_kind == EffectKind::transition) {
      const bool uses_u_input = contains_identifier_token(req.glsl_source, "u_input") &&
                                !contains_identifier_token(req.glsl_source, "u_tex_a");
      out += "layout(set = 0, binding = 1) uniform sampler2D ";
      out += uses_u_input ? "u_input" : "u_tex_a";
      out += ";\n";
      out += "layout(set = 0, binding = 2) uniform sampler2D u_tex_b;\n";
    }
  }

  out += "#line 1\n";
  out.append(req.glsl_source.data(), req.glsl_source.size());
  if (out.empty() || out.back() != '\n') {
    out.push_back('\n');
  }
  out += "void main() { out_color = effect_main(v_uv); }\n";
  return out;
}

// 进程级 glslang 生命周期与前端编译串行锁：
// - 确保 glslang::InitializeProcess() 与程序退出期 glslang::FinalizeProcess() 成对执行（ASan/LSan 零泄漏）；
// - 串行化 glslang AST/符号表池构建，保证多线程并发加载不同明文包时 TSan 100% 零竞态。
class GlslangProcessGuard {
 public:
  GlslangProcessGuard() { initialized_ = glslang::InitializeProcess(); }
  ~GlslangProcessGuard() {
    if (initialized_) {
      glslang::FinalizeProcess();
    }
  }
  GlslangProcessGuard(const GlslangProcessGuard&) = delete;
  GlslangProcessGuard& operator=(const GlslangProcessGuard&) = delete;

  bool ok() const noexcept { return initialized_; }

 private:
  bool initialized_ = false;
};

std::mutex& glslang_compile_mutex() noexcept {
  static std::mutex mu;
  return mu;
}

bool ensure_glslang_initialized_locked() {
  static GlslangProcessGuard guard;
  return guard.ok();
}

std::optional<UniformFieldType> map_spirv_member_type(const spirv_cross::SPIRType& type) noexcept {
  if (type.columns == 1U) {
    switch (type.basetype) {
      case spirv_cross::SPIRType::Float:
        switch (type.vecsize) {
          case 1U:
            return UniformFieldType::f32;
          case 2U:
            return UniformFieldType::vec2;
          case 3U:
            return UniformFieldType::vec3;
          case 4U:
            return UniformFieldType::vec4;
          default:
            return std::nullopt;
        }
      case spirv_cross::SPIRType::Int:
        switch (type.vecsize) {
          case 1U:
            return UniformFieldType::i32;
          case 2U:
            return UniformFieldType::ivec2;
          case 3U:
            return UniformFieldType::ivec3;
          case 4U:
            return UniformFieldType::ivec4;
          default:
            return std::nullopt;
        }
      case spirv_cross::SPIRType::UInt:
        switch (type.vecsize) {
          case 1U:
            return UniformFieldType::u32;
          case 2U:
            return UniformFieldType::uvec2;
          case 3U:
            return UniformFieldType::uvec3;
          case 4U:
            return UniformFieldType::uvec4;
          default:
            return std::nullopt;
        }
      case spirv_cross::SPIRType::Boolean:
        if (type.vecsize == 1U) {
          return UniformFieldType::boolean;
        }
        return std::nullopt;
      default:
        return std::nullopt;
    }
  }

  if (type.basetype == spirv_cross::SPIRType::Float && type.columns == type.vecsize) {
    switch (type.columns) {
      case 2U:
        return UniformFieldType::mat2;
      case 3U:
        return UniformFieldType::mat3;
      case 4U:
        return UniformFieldType::mat4;
      default:
        return std::nullopt;
    }
  }
  return std::nullopt;
}

}  // namespace

GlslSourceSyntax detect_glsl_source_syntax(std::string_view glsl_source) noexcept {
  std::size_t i = 0U;
  // Skip UTF-8 BOM if present.
  if (glsl_source.size() >= 3U && static_cast<unsigned char>(glsl_source[0]) == 0xEFU &&
      static_cast<unsigned char>(glsl_source[1]) == 0xBBU &&
      static_cast<unsigned char>(glsl_source[2]) == 0xBFU) {
    i = 3U;
  }

  while (i < glsl_source.size()) {
    const unsigned char uch = static_cast<unsigned char>(glsl_source[i]);
    if (std::isspace(uch) != 0) {
      ++i;
      continue;
    }
    if (glsl_source[i] == '/' && i + 1U < glsl_source.size()) {
      if (glsl_source[i + 1U] == '/') {
        i += 2U;
        while (i < glsl_source.size() && glsl_source[i] != '\n') {
          ++i;
        }
        continue;
      }
      if (glsl_source[i + 1U] == '*') {
        i += 2U;
        while (i + 1U < glsl_source.size() &&
               !(glsl_source[i] == '*' && glsl_source[i + 1U] == '/')) {
          ++i;
        }
        if (i + 1U >= glsl_source.size()) {
          return GlslSourceSyntax::body_only;
        }
        i += 2U;
        continue;
      }
    }
    break;
  }

  if (i >= glsl_source.size() || glsl_source[i] != '#') {
    return GlslSourceSyntax::body_only;
  }
  ++i;
  while (i < glsl_source.size() && (glsl_source[i] == ' ' || glsl_source[i] == '\t')) {
    ++i;
  }
  static constexpr std::string_view kVersionKw = "version";
  if (glsl_source.substr(i).starts_with(kVersionKw)) {
    const std::size_t after = i + kVersionKw.size();
    if (after == glsl_source.size() || !is_ident_char(glsl_source[after])) {
      return GlslSourceSyntax::full_glsl_450;
    }
  }
  return GlslSourceSyntax::body_only;
}

core::Expected<CompiledGlslShader> compile_glsl_shader(
    const ShaderCompileRequest& request, std::vector<ShaderCompileDiagnostic>* diagnostics) {
  if (request.glsl_source.empty()) {
    push_diagnostic(diagnostics, request.shader_name, 0, 0, "GLSL shader source is empty");
    return ErrorCode::invalid_argument;
  }

  const std::string entry_point =
      request.entry_point.empty() ? std::string("frag_main") : request.entry_point;
  if (!is_valid_glsl_identifier(entry_point) || entry_point == "main") {
    push_diagnostic(diagnostics, request.shader_name, 0, 0,
                    "Invalid Metal entry_point '" + entry_point +
                        "' (must be a valid identifier other than 'main')");
    return ErrorCode::invalid_argument;
  }

  const GlslSourceSyntax syntax = detect_glsl_source_syntax(request.glsl_source);
  const bool is_body_only = (syntax == GlslSourceSyntax::body_only);
  const int user_line_count = count_user_source_lines(request.glsl_source);

  std::string expanded_storage;
  std::string_view effective_glsl = request.glsl_source;
  if (is_body_only) {
    std::string tmpl_err;
    auto expanded = build_body_only_glsl_source(request, &tmpl_err);
    if (!expanded) {
      push_diagnostic(diagnostics, request.shader_name, 0, 0, std::move(tmpl_err));
      return expanded.error();
    }
    expanded_storage = std::move(expanded.value());
    effective_glsl = expanded_storage;
  }

  // ---- Stage 1: glslang GLSL 450 -> SPIR-V 1.3 (Vulkan 1.1) ----------------
  std::vector<unsigned int> spv_words;
  {
    std::lock_guard<std::mutex> lock(glslang_compile_mutex());
    if (!ensure_glslang_initialized_locked()) {
      push_diagnostic(diagnostics, request.shader_name, 0, 0,
                      "Failed to initialize glslang compiler process");
      return ErrorCode::not_ready;
    }

    glslang::TShader shader(EShLangFragment);
    const char* src_ptr = effective_glsl.data();
    const int src_len = static_cast<int>(effective_glsl.size());
    shader.setStringsWithLengths(&src_ptr, &src_len, 1);
    shader.setEnvInput(glslang::EShSourceGlsl, EShLangFragment, glslang::EShClientVulkan, 450);
    shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_1);
    shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_3);

    const auto messages = static_cast<EShMessages>(EShMsgSpvRules | EShMsgVulkanRules |
                                                   EShMsgDisplayErrorColumn);
    if (!shader.parse(GetDefaultResources(), 450, ENoProfile, /*forceDefaultVersionAndProfile=*/false,
                      /*forwardCompatible=*/false, messages)) {
      extract_glslang_diagnostics(shader.getInfoLog(), request.shader_name, is_body_only,
                                  user_line_count, diagnostics);
      return ErrorCode::invalid_argument;
    }

    glslang::TProgram program;
    program.addShader(&shader);
    if (!program.link(messages)) {
      extract_glslang_diagnostics(program.getInfoLog(), request.shader_name, is_body_only,
                                  user_line_count, diagnostics);
      return ErrorCode::invalid_argument;
    }

    const glslang::TIntermediate* intermediate = program.getIntermediate(EShLangFragment);
    if (intermediate == nullptr) {
      push_diagnostic(diagnostics, request.shader_name, 0, 0,
                      "glslang failed to produce fragment intermediate IR");
      return ErrorCode::invalid_argument;
    }

    spv::SpvBuildLogger logger;
    glslang::SpvOptions spv_opts;
    spv_opts.generateDebugInfo = false;
    spv_opts.stripDebugInfo = false;
    spv_opts.disableOptimizer = true;
    spv_opts.optimizeSize = false;
    spv_opts.disassemble = false;
    spv_opts.validate = false;
    glslang::GlslangToSpv(*intermediate, spv_words, &logger, &spv_opts);
  }

  if (spv_words.empty()) {
    push_diagnostic(diagnostics, request.shader_name, 0, 0,
                    "glslang produced empty SPIR-V binary");
    return ErrorCode::invalid_argument;
  }

  CompiledGlslShader result;
  result.syntax = syntax;
  result.entry_point = entry_point;
  result.vulkan_spv.resize(spv_words.size() * sizeof(std::uint32_t));
  // SPIR-V words are little-endian 32-bit unsigned integers.
  for (std::size_t idx = 0U; idx < spv_words.size(); ++idx) {
    const std::uint32_t w = static_cast<std::uint32_t>(spv_words[idx]);
    result.vulkan_spv[idx * 4U + 0U] = static_cast<std::byte>(w & 0xFFU);
    result.vulkan_spv[idx * 4U + 1U] = static_cast<std::byte>((w >> 8U) & 0xFFU);
    result.vulkan_spv[idx * 4U + 2U] = static_cast<std::byte>((w >> 16U) & 0xFFU);
    result.vulkan_spv[idx * 4U + 3U] = static_cast<std::byte>((w >> 24U) & 0xFFU);
  }

  // ---- Stage 2: SPIR-V Binary Security Gate --------------------------------
  {
    std::string gate_err;
    const core::Status gate = validate_spirv_binary(result.vulkan_spv, 0U, 0U, &gate_err);
    if (!gate.ok()) {
      push_diagnostic(diagnostics, request.shader_name, 0, 0, std::move(gate_err));
      return gate.error();
    }
  }

  // ---- Stage 3: SPIRV-Cross Reflection & MSL 2.3 Transpilation -------------
  try {
    spirv_cross::Parser parser(reinterpret_cast<const std::uint32_t*>(spv_words.data()),
                               spv_words.size());
    parser.parse();

    spirv_cross::CompilerMSL msl(std::move(parser.get_parsed_ir()));

    // 3a. Verify fragment entry point `void main()`
    bool has_frag_main = false;
    for (const auto& ep : msl.get_entry_points_and_stages()) {
      if (ep.name == "main" && ep.execution_model == spv::ExecutionModelFragment) {
        has_frag_main = true;
        break;
      }
    }
    if (!has_frag_main) {
      push_diagnostic(diagnostics, request.shader_name, 0, 0,
                      "Shader must declare fragment entry point 'void main()'");
      return ErrorCode::invalid_argument;
    }

    const spirv_cross::ShaderResources all_res = msl.get_shader_resources();
    const auto active_vars = msl.get_active_interface_variables();
    const spirv_cross::ShaderResources active_res = msl.get_shader_resources(active_vars);

    // Reject unsupported Vulkan/Metal resource categories (SSBOs, storage images, push constants, etc.)
    if (!all_res.storage_buffers.empty() || !all_res.storage_images.empty() ||
        !all_res.push_constant_buffers.empty() || !all_res.subpass_inputs.empty() ||
        !all_res.atomic_counters.empty() || !all_res.acceleration_structures.empty() ||
        !all_res.separate_images.empty() || !all_res.separate_samplers.empty()) {
      push_diagnostic(
          diagnostics, request.shader_name, 0, 0,
          "Disallowed shader resource type (only binding=0 std140 UBO and combined sampler2D textures are permitted)");
      return ErrorCode::unsupported_format;
    }

    // 3b. Validate Full-screen Triangle stage I/O contract (location 0 in vec2, location 0 out vec4)
    for (const auto& inp : all_res.stage_inputs) {
      const std::uint32_t loc =
          msl.has_decoration(inp.id, spv::DecorationLocation)
              ? msl.get_decoration(inp.id, spv::DecorationLocation)
              : std::numeric_limits<std::uint32_t>::max();
      const auto& t = msl.get_type(inp.type_id);
      if (loc != 0U || t.basetype != spirv_cross::SPIRType::Float || t.vecsize != 2U ||
          t.columns != 1U || !t.array.empty()) {
        push_diagnostic(diagnostics, request.shader_name, 0, 0,
                        "Fragment shader may only consume location 0 vec2 input (v_uv)");
        return ErrorCode::invalid_argument;
      }
    }

    bool has_loc0_vec4_out = false;
    for (const auto& out_var : all_res.stage_outputs) {
      const std::uint32_t loc =
          msl.has_decoration(out_var.id, spv::DecorationLocation)
              ? msl.get_decoration(out_var.id, spv::DecorationLocation)
              : std::numeric_limits<std::uint32_t>::max();
      const auto& t = msl.get_type(out_var.type_id);
      if (loc == 0U && t.basetype == spirv_cross::SPIRType::Float && t.vecsize == 4U &&
          t.columns == 1U && t.array.empty()) {
        has_loc0_vec4_out = true;
      } else {
        push_diagnostic(diagnostics, request.shader_name, 0, 0,
                        "Fragment shader outputs other than location 0 vec4 are disallowed");
        return ErrorCode::invalid_argument;
      }
    }
    if (!has_loc0_vec4_out) {
      push_diagnostic(diagnostics, request.shader_name, 0, 0,
                      "Fragment shader must declare location 0 vec4 output");
      return ErrorCode::invalid_argument;
    }

    // 3c. Reflect std140 UBO (at most 1 UBO at set=0, binding=0; size_bytes aligned up to 16B)
    if (all_res.uniform_buffers.size() > 1U) {
      push_diagnostic(diagnostics, request.shader_name, 0, 0,
                      "Shader declares " + std::to_string(all_res.uniform_buffers.size()) +
                          " UBOs; at most 1 UBO at binding 0 is allowed");
      return ErrorCode::invalid_argument;
    }

    std::unordered_set<std::string> param_names;
    param_names.reserve(request.params.size());
    for (const EffectParamDecl& p : request.params) {
      param_names.insert(p.name);
    }

    if (!all_res.uniform_buffers.empty()) {
      const auto& ubo_res = all_res.uniform_buffers[0];
      const std::uint32_t ubo_set =
          msl.has_decoration(ubo_res.id, spv::DecorationDescriptorSet)
              ? msl.get_decoration(ubo_res.id, spv::DecorationDescriptorSet)
              : 0U;
      const std::uint32_t ubo_binding =
          msl.has_decoration(ubo_res.id, spv::DecorationBinding)
              ? msl.get_decoration(ubo_res.id, spv::DecorationBinding)
              : 0U;
      if (ubo_set != 0U || ubo_binding != 0U) {
        push_diagnostic(diagnostics, request.shader_name, 0, 0,
                        "UBO must use layout(set = 0, binding = 0, std140), got set=" +
                            std::to_string(ubo_set) + ", binding=" + std::to_string(ubo_binding));
        return ErrorCode::invalid_argument;
      }

      const auto& ubo_struct = msl.get_type(ubo_res.base_type_id);
      const std::size_t raw_size = msl.get_declared_struct_size(ubo_struct);
      const std::size_t aligned_size = (raw_size > 0U) ? ((raw_size + 15U) & ~std::size_t{15U}) : 0U;
      if (aligned_size == 0U || aligned_size > kMaxUboSizeBytes) {
        push_diagnostic(diagnostics, request.shader_name, 0, 0,
                        "UBO aligned size " + std::to_string(aligned_size) +
                            " bytes exceeds maximum allowed " + std::to_string(kMaxUboSizeBytes));
        return ErrorCode::unsupported_format;
      }

      result.uniform_buffer.binding = ubo_binding;
      result.uniform_buffer.size_bytes = static_cast<std::uint32_t>(aligned_size);
      const auto member_count = static_cast<std::uint32_t>(ubo_struct.member_types.size());
      result.uniform_buffer.fields.reserve(member_count);

      for (std::uint32_t i = 0U; i < member_count; ++i) {
        std::string m_name = msl.get_member_name(ubo_res.base_type_id, i);
        if (m_name.empty()) {
          m_name = "_m" + std::to_string(i);
        }
        const std::uint32_t m_offset = msl.type_struct_member_offset(ubo_struct, i);
        const spirv_cross::TypeID member_type_id = ubo_struct.member_types[i];
        const auto& member_type = msl.get_type(member_type_id);

        const auto mapped_ftype = map_spirv_member_type(member_type);
        if (!mapped_ftype.has_value()) {
          push_diagnostic(diagnostics, request.shader_name, 0, 0,
                          "Unsupported UBO field type for '" + m_name + "'");
          return ErrorCode::unsupported_format;
        }

        std::uint64_t m_size = uniform_field_std140_size(*mapped_ftype);
        if (member_type.columns > 1U &&
            msl.has_member_decoration(ubo_res.base_type_id, i, spv::DecorationMatrixStride)) {
          const std::uint32_t mat_stride =
              msl.type_struct_member_matrix_stride(ubo_struct, i);
          m_size = static_cast<std::uint64_t>(mat_stride) * member_type.columns;
        }
        if (!member_type.array.empty()) {
          std::uint64_t total_elems = 1U;
          for (std::size_t d = 0U; d < member_type.array.size(); ++d) {
            const std::uint32_t dim = member_type.array[d];
            if (dim == 0U || total_elems > (kMaxUboSizeBytes / dim)) {
              push_diagnostic(diagnostics, request.shader_name, 0, 0,
                              "UBO array field '" + m_name + "' exceeds maximum UBO size");
              return ErrorCode::unsupported_format;
            }
            total_elems *= dim;
          }
          std::uint64_t arr_stride = m_size;
          if (msl.has_decoration(member_type_id, spv::DecorationArrayStride)) {
            arr_stride = msl.get_decoration(member_type_id, spv::DecorationArrayStride);
          }
          m_size = arr_stride * total_elems;
        }

        if (static_cast<std::uint64_t>(m_offset) + m_size > aligned_size) {
          push_diagnostic(diagnostics, request.shader_name, 0, 0,
                          "UBO field '" + m_name + "' exceeds UBO block size");
          return ErrorCode::invalid_argument;
        }

        UniformFieldLayout field;
        field.name = m_name;
        field.type = *mapped_ftype;
        field.offset = m_offset;
        field.size = static_cast<std::uint32_t>(m_size);

        if (is_system_uniform_name(m_name)) {
          field.is_system = true;
        } else {
          std::optional<std::string> mapped_param;
          bool explicit_unmapped = false;
          if (request.uniform_map != nullptr) {
            const auto um_it = request.uniform_map->find(m_name);
            if (um_it != request.uniform_map->end()) {
              if (um_it->second.empty()) {
                explicit_unmapped = true;
              } else {
                if (!param_names.contains(um_it->second)) {
                  push_diagnostic(diagnostics, request.shader_name, 0, 0,
                                  "uniform_map maps '" + m_name + "' -> '" + um_it->second +
                                      "', which is not declared in params[]");
                  return ErrorCode::invalid_argument;
                }
                mapped_param = um_it->second;
              }
            }
          }

          if (!explicit_unmapped && !mapped_param.has_value()) {
            if (param_names.contains(m_name)) {
              mapped_param = m_name;
            } else if (m_name.starts_with("u_") && param_names.contains(m_name.substr(2U))) {
              mapped_param = m_name.substr(2U);
            } else if (request.standalone_shader_check) {
              mapped_param = m_name.starts_with("u_") ? m_name.substr(2U) : m_name;
            } else if (!request.has_script) {
              push_diagnostic(diagnostics, request.shader_name, 0, 0,
                              "Scriptless shader UBO field '" + m_name +
                                  "' does not match any system uniform or declared param");
              return ErrorCode::invalid_argument;
            }
          }

          if (mapped_param.has_value()) {
            field.param = std::move(*mapped_param);
          }
        }

        result.uniform_buffer.fields.push_back(std::move(field));
      }

      std::sort(result.uniform_buffer.fields.begin(), result.uniform_buffer.fields.end(),
                [](const UniformFieldLayout& a, const UniformFieldLayout& b) {
                  return a.offset < b.offset;
                });
    }

    // 3d. Reflect & validate textures (<= 8 textures, set=0, binding >= 1, 2D sampled images)
    if (all_res.sampled_images.size() > kMaxTextureBindings) {
      push_diagnostic(diagnostics, request.shader_name, 0, 0,
                      "Shader uses " + std::to_string(all_res.sampled_images.size()) +
                          " textures, exceeding limit " + std::to_string(kMaxTextureBindings));
      return ErrorCode::unsupported_format;
    }

    auto validate_sampled_list =
        [&](const spirv_cross::SmallVector<spirv_cross::Resource>& list,
            std::unordered_map<std::uint32_t, std::string>& out_by_binding)
        -> std::optional<ErrorCode> {
      for (const auto& tex : list) {
        const std::string t_name =
            !tex.name.empty() ? tex.name : msl.get_fallback_name(tex.id);
        const auto& t_type = msl.get_type(tex.type_id);
        if (!t_type.array.empty() || t_type.image.dim != spv::Dim2D || t_type.image.depth ||
            t_type.image.arrayed || t_type.image.ms) {
          push_diagnostic(diagnostics, request.shader_name, 0, 0,
                          "Texture '" + t_name + "' must be a non-array 2D sampler2D");
          return ErrorCode::unsupported_format;
        }
        const std::uint32_t t_set =
            msl.has_decoration(tex.id, spv::DecorationDescriptorSet)
                ? msl.get_decoration(tex.id, spv::DecorationDescriptorSet)
                : 0U;
        const std::uint32_t t_binding =
            msl.has_decoration(tex.id, spv::DecorationBinding)
                ? msl.get_decoration(tex.id, spv::DecorationBinding)
                : 0U;
        if (t_set != 0U) {
          push_diagnostic(diagnostics, request.shader_name, 0, 0,
                          "Texture '" + t_name + "' must use set = 0 (got set = " +
                              std::to_string(t_set) + ")");
          return ErrorCode::invalid_argument;
        }
        if (t_binding < 1U) {
          push_diagnostic(diagnostics, request.shader_name, 0, 0,
                          "Texture '" + t_name +
                              "' must use binding >= 1 (binding 0 is reserved for UBO)");
          return ErrorCode::invalid_argument;
        }
        if (!out_by_binding.emplace(t_binding, t_name).second) {
          push_diagnostic(diagnostics, request.shader_name, 0, 0,
                          "Duplicate texture binding " + std::to_string(t_binding));
          return ErrorCode::invalid_argument;
        }
      }
      return std::nullopt;
    };

    std::unordered_map<std::uint32_t, std::string> all_tex_by_binding;
    if (const auto err = validate_sampled_list(all_res.sampled_images, all_tex_by_binding)) {
      return *err;
    }

    std::unordered_map<std::uint32_t, std::string> active_tex_by_binding;
    if (const auto err = validate_sampled_list(active_res.sampled_images, active_tex_by_binding)) {
      return *err;
    }

    if (request.declared_textures != nullptr) {
      if (request.declared_textures->size() > kMaxTextureBindings) {
        push_diagnostic(diagnostics, request.shader_name, 0, 0,
                        "Declared textures exceed limit " + std::to_string(kMaxTextureBindings));
        return ErrorCode::unsupported_format;
      }
      std::unordered_map<std::uint32_t, const EffectTextureSlot*> declared_by_binding;
      for (const EffectTextureSlot& slot : *request.declared_textures) {
        if (slot.binding == 0U || !declared_by_binding.emplace(slot.binding, &slot).second) {
          push_diagnostic(diagnostics, request.shader_name, 0, 0,
                          "Invalid or duplicate declared texture binding " +
                              std::to_string(slot.binding));
          return ErrorCode::invalid_argument;
        }
      }
      // 校验 Shader 实际声明/采样的每个 binding 在 manifest 声明表中存在且无名称冲突。
      for (const auto& [b, r_name] : all_tex_by_binding) {
        const auto d_it = declared_by_binding.find(b);
        if (d_it == declared_by_binding.end()) {
          push_diagnostic(diagnostics, request.shader_name, 0, 0,
                          "Shader samples undeclared texture binding " + std::to_string(b) +
                              " ('" + r_name + "')");
          return ErrorCode::invalid_argument;
        }
        if (d_it->second->name != r_name) {
          push_diagnostic(diagnostics, request.shader_name, 0, 0,
                          "Texture binding " + std::to_string(b) + " name mismatch: declared '" +
                              d_it->second->name + "', GLSL has '" + r_name + "'");
          return ErrorCode::invalid_argument;
        }
      }
      result.textures = *request.declared_textures;
    } else {
      // 极简包省略了 textures[]：按自动推导规则补齐（Body-Only 模式仅对实际采样的纹理生成绑定槽位，
      // Full GLSL 450 模式按显式声明的全部 sampled_images 生成槽位）。
      const auto& source_map = is_body_only ? active_tex_by_binding : all_tex_by_binding;
      result.textures.reserve(source_map.size());
      for (const auto& [b, r_name] : source_map) {
        EffectTextureSlot slot;
        slot.binding = b;
        slot.name = r_name;
        slot.filter = SamplerFilter::linear;
        slot.address = SamplerAddress::clamp_to_edge;

        if (r_name == "u_tex_b" || (request.effect_kind == EffectKind::transition && b == 2U)) {
          slot.source = TextureSource::input_b;
        } else if (b == 1U || r_name == "u_input" || r_name == "u_tex_a") {
          slot.source = TextureSource::input_a;
        } else if (r_name == "u_src" || r_name == "u_prev") {
          slot.source = TextureSource::prev_pass;
        } else if (request.standalone_shader_check) {
          slot.source = TextureSource::package_asset;
        } else {
          push_diagnostic(diagnostics, request.shader_name, 0, 0,
                          "Texture '" + r_name + "' at binding " + std::to_string(b) +
                              " cannot be auto-inferred; declare it explicitly in textures[]");
          return ErrorCode::invalid_argument;
        }
        result.textures.push_back(std::move(slot));
      }
      std::sort(result.textures.begin(), result.textures.end(),
                [](const EffectTextureSlot& a, const EffectTextureSlot& b) {
                  return a.binding < b.binding;
                });
    }

    // Re-validate SPIR-V + reflected resource quotas together.
    {
      std::string gate_err;
      const core::Status gate = validate_spirv_binary(
          result.vulkan_spv, result.uniform_buffer.size_bytes,
          static_cast<std::uint32_t>(result.textures.size()), &gate_err);
      if (!gate.ok()) {
        push_diagnostic(diagnostics, request.shader_name, 0, 0, std::move(gate_err));
        return gate.error();
      }
    }

    // 3e. Transpile to MSL 2.3 with 1:1 decoration bindings & renamed entry point
    auto msl_opts = msl.get_msl_options();
    msl_opts.msl_version = spirv_cross::CompilerMSL::Options::make_msl_version(2, 3);
    msl_opts.enable_decoration_binding = true;
    msl.set_msl_options(msl_opts);

    msl.rename_entry_point("main", entry_point, spv::ExecutionModelFragment);
    msl.set_entry_point(entry_point, spv::ExecutionModelFragment);

    result.metal_msl = msl.compile();

    // Verify MSL contract for active resources.
    if (result.metal_msl.find("fragment ") == std::string::npos ||
        result.metal_msl.find(" " + entry_point + "(") == std::string::npos) {
      push_diagnostic(diagnostics, request.shader_name, 0, 0,
                      "Generated MSL missing fragment entry point '" + entry_point + "'");
      return ErrorCode::unsupported_format;
    }
    if (!active_res.uniform_buffers.empty() &&
        result.metal_msl.find("[[buffer(0)]]") == std::string::npos) {
      push_diagnostic(diagnostics, request.shader_name, 0, 0,
                      "Generated MSL missing [[buffer(0)]] UBO binding");
      return ErrorCode::unsupported_format;
    }
    for (const auto& [b, r_name] : active_tex_by_binding) {
      const std::string tex_attr = "[[texture(" + std::to_string(b) + ")]]";
      const std::string smp_attr = "[[sampler(" + std::to_string(b) + ")]]";
      if (result.metal_msl.find(tex_attr) == std::string::npos ||
          result.metal_msl.find(smp_attr) == std::string::npos) {
        push_diagnostic(diagnostics, request.shader_name, 0, 0,
                        "Generated MSL missing 1:1 binding " + tex_attr + " / " + smp_attr +
                            " for '" + r_name + "'");
        return ErrorCode::unsupported_format;
      }
    }
  } catch (const spirv_cross::CompilerError& err) {
    push_diagnostic(diagnostics, request.shader_name, 0, 0,
                    std::string("SPIRV-Cross error: ") + err.what());
    return ErrorCode::unsupported_format;
  } catch (const std::exception& err) {
    push_diagnostic(diagnostics, request.shader_name, 0, 0,
                    std::string("Shader reflection/transpilation error: ") + err.what());
    return ErrorCode::unsupported_format;
  }

  return result;
}

}  // namespace yacut::effect
