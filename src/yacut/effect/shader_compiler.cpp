// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/effect/shader_compiler.hpp"

#if !defined(YACUT_HAS_SPIRV_CROSS_MSL)
#if defined(__APPLE__)
#define YACUT_HAS_SPIRV_CROSS_MSL 1
#else
#define YACUT_HAS_SPIRV_CROSS_MSL 0
#endif
#endif

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#include <SPIRV/GlslangToSpv.h>
#include <SPIRV/Logger.h>
#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>

#if YACUT_HAS_SPIRV_CROSS_MSL
#include <spirv_msl.hpp>
#include <spirv_parser.hpp>
#endif

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstring>
#if YACUT_HAS_SPIRV_CROSS_MSL
#include <exception>
#endif
#include <limits>
#include <mutex>
#include <optional>
#include <queue>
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
      if (std::string_view(src.data() + start, i - start) == ident) {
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
    default:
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
    const auto& slots = *req.declared_textures;
    std::vector<std::size_t> sorted_indices;
    sorted_indices.reserve(slots.size());
    for (std::size_t idx = 0U; idx < slots.size(); ++idx) {
      if (!is_valid_glsl_identifier(slots[idx].name)) {
        if (out_err != nullptr) {
          *out_err = "Invalid GLSL identifier for texture '" + slots[idx].name + "'";
        }
        return ErrorCode::invalid_argument;
      }
      sorted_indices.push_back(idx);
    }
    std::sort(sorted_indices.begin(), sorted_indices.end(),
              [&](std::size_t ia, std::size_t ib) {
                return slots[ia].binding < slots[ib].binding;
              });
    for (const std::size_t idx : sorted_indices) {
      const EffectTextureSlot& slot = slots[idx];
      out += "layout(set = 0, binding = " + std::to_string(slot.binding) +
             ") uniform sampler2D " + slot.name + ";\n";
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

namespace spv_reflect {

// Khronos SPIR-V 1.0..1.3 core opcodes & enums (dependency-free).
constexpr std::uint32_t kOpName = 5U;
constexpr std::uint32_t kOpMemberName = 6U;
constexpr std::uint32_t kOpEntryPoint = 15U;
constexpr std::uint32_t kOpTypeVoid = 19U;
constexpr std::uint32_t kOpTypeBool = 20U;
constexpr std::uint32_t kOpTypeInt = 21U;
constexpr std::uint32_t kOpTypeFloat = 22U;
constexpr std::uint32_t kOpTypeVector = 23U;
constexpr std::uint32_t kOpTypeMatrix = 24U;
constexpr std::uint32_t kOpTypeImage = 25U;
constexpr std::uint32_t kOpTypeSampler = 26U;
constexpr std::uint32_t kOpTypeSampledImage = 27U;
constexpr std::uint32_t kOpTypeArray = 28U;
constexpr std::uint32_t kOpTypeRuntimeArray = 29U;
constexpr std::uint32_t kOpTypeStruct = 30U;
constexpr std::uint32_t kOpTypePointer = 32U;
constexpr std::uint32_t kOpConstant = 43U;
constexpr std::uint32_t kOpSpecConstant = 50U;
constexpr std::uint32_t kOpFunction = 54U;
constexpr std::uint32_t kOpFunctionEnd = 56U;
constexpr std::uint32_t kOpFunctionCall = 57U;
constexpr std::uint32_t kOpVariable = 59U;
constexpr std::uint32_t kOpImageTexelPointer = 60U;
constexpr std::uint32_t kOpLoad = 61U;
constexpr std::uint32_t kOpCopyMemory = 63U;
constexpr std::uint32_t kOpCopyMemorySized = 64U;
constexpr std::uint32_t kOpAccessChain = 65U;
constexpr std::uint32_t kOpInBoundsAccessChain = 66U;
constexpr std::uint32_t kOpPtrAccessChain = 67U;
constexpr std::uint32_t kOpArrayLength = 68U;
constexpr std::uint32_t kOpInBoundsPtrAccessChain = 70U;
constexpr std::uint32_t kOpDecorate = 71U;
constexpr std::uint32_t kOpMemberDecorate = 72U;
constexpr std::uint32_t kOpGroupDecorate = 74U;
constexpr std::uint32_t kOpGroupMemberDecorate = 75U;
constexpr std::uint32_t kOpCopyObject = 83U;
constexpr std::uint32_t kOpSelect = 169U;
constexpr std::uint32_t kOpPhi = 245U;

constexpr std::uint32_t kExecModelFragment = 4U;

constexpr std::uint32_t kStorageUniformConstant = 0U;
constexpr std::uint32_t kStorageInput = 1U;
constexpr std::uint32_t kStorageUniform = 2U;
constexpr std::uint32_t kStorageOutput = 3U;
constexpr std::uint32_t kStoragePrivate = 6U;
constexpr std::uint32_t kStorageFunction = 7U;

constexpr std::uint32_t kDecBlock = 2U;
constexpr std::uint32_t kDecBufferBlock = 3U;
constexpr std::uint32_t kDecArrayStride = 6U;
constexpr std::uint32_t kDecMatrixStride = 7U;
constexpr std::uint32_t kDecBuiltIn = 11U;
constexpr std::uint32_t kDecLocation = 30U;
constexpr std::uint32_t kDecBinding = 33U;
constexpr std::uint32_t kDecDescriptorSet = 34U;
constexpr std::uint32_t kDecOffset = 35U;

constexpr std::uint32_t kDim2D = 1U;

enum class TypeKind : std::uint8_t {
  unknown = 0,
  void_ty,
  boolean,
  integer,
  floating,
  vector,
  matrix,
  image,
  sampler,
  sampled_image,
  array,
  runtime_array,
  structure,
  pointer,
};

struct SpvType {
  TypeKind kind = TypeKind::unknown;
  std::uint32_t width = 0U;
  std::uint32_t signedness = 0U;
  std::uint32_t elem_type_id = 0U;
  std::uint32_t count = 0U;
  std::uint32_t length_const_id = 0U;
  std::uint32_t storage_class = 0U;
  std::uint32_t dim = 0U;
  std::uint32_t depth = 0U;
  std::uint32_t arrayed = 0U;
  std::uint32_t ms = 0U;
  std::uint32_t sampled = 0U;
  std::vector<std::uint32_t> member_type_ids{};
};

struct IdDecorations {
  bool block = false;
  bool buffer_block = false;
  bool builtin = false;
  std::optional<std::uint32_t> location;
  std::optional<std::uint32_t> binding;
  std::optional<std::uint32_t> descriptor_set;
  std::optional<std::uint32_t> array_stride;

  void merge_from(const IdDecorations& src) {
    block = block || src.block;
    buffer_block = buffer_block || src.buffer_block;
    builtin = builtin || src.builtin;
    if (src.location.has_value()) location = src.location;
    if (src.binding.has_value()) binding = src.binding;
    if (src.descriptor_set.has_value()) descriptor_set = src.descriptor_set;
    if (src.array_stride.has_value()) array_stride = src.array_stride;
  }
};

struct MemberDecorations {
  bool builtin = false;
  std::optional<std::uint32_t> offset;
  std::optional<std::uint32_t> matrix_stride;

  void merge_from(const IdDecorations& src) {
    builtin = builtin || src.builtin;
  }
};

struct SpvVariable {
  std::uint32_t id = 0U;
  std::uint32_t ptr_type_id = 0U;
  std::uint32_t storage_class = 0U;
};

struct ParsedSpvModule {
  bool has_frag_main = false;
  std::uint32_t entry_func_id = 0U;
  std::unordered_map<std::uint32_t, std::string> names;
  std::unordered_map<std::uint64_t, std::string> member_names;
  std::unordered_map<std::uint32_t, IdDecorations> id_decs;
  std::unordered_map<std::uint64_t, MemberDecorations> member_decs;
  std::unordered_map<std::uint32_t, SpvType> types;
  std::unordered_map<std::uint32_t, std::uint32_t> u32_constants;
  std::vector<SpvVariable> module_vars;
  std::unordered_set<std::uint32_t> active_var_ids;
};

std::uint64_t make_member_key(std::uint32_t struct_id, std::uint32_t member_idx) noexcept {
  return (static_cast<std::uint64_t>(struct_id) << 32U) | static_cast<std::uint64_t>(member_idx);
}

std::string read_spv_literal_string(const std::vector<unsigned int>& words, std::size_t start_word,
                                    std::size_t end_word) {
  std::string out;
  if (start_word >= end_word) {
    return out;
  }
  out.reserve((end_word - start_word) * 4U);
  for (std::size_t w = start_word; w < end_word; ++w) {
    const auto val = static_cast<std::uint32_t>(words[w]);
    for (unsigned b = 0U; b < 4U; ++b) {
      const char ch = static_cast<char>((val >> (b * 8U)) & 0xFFU);
      if (ch == '\0') {
        return out;
      }
      out.push_back(ch);
    }
  }
  return out;
}

bool parse_spv_module(const std::vector<unsigned int>& words, ParsedSpvModule* out) {
  if (words.size() < 5U || out == nullptr) {
    return false;
  }

  std::unordered_map<std::uint32_t, std::unordered_set<std::uint32_t>> func_calls;
  std::unordered_map<std::uint32_t, std::unordered_set<std::uint32_t>> func_ref_ids;
  std::uint32_t current_func_id = 0U;

  std::size_t cursor = 5U;
  while (cursor < words.size()) {
    const auto header = static_cast<std::uint32_t>(words[cursor]);
    const std::uint32_t wc = header >> 16U;
    const std::uint32_t op = header & 0xFFFFU;
    if (wc == 0U || cursor + wc > words.size()) {
      return false;
    }

    const auto arg = [&](std::uint32_t idx) noexcept -> std::uint32_t {
      return static_cast<std::uint32_t>(words[cursor + idx]);
    };

    switch (op) {
      case kOpEntryPoint: {
        if (wc >= 4U) {
          const std::uint32_t exec_model = arg(1U);
          const std::uint32_t fn_id = arg(2U);
          const std::string ep_name = read_spv_literal_string(words, cursor + 3U, cursor + wc);
          if (exec_model == kExecModelFragment && ep_name == "main") {
            out->has_frag_main = true;
            out->entry_func_id = fn_id;
          }
        }
        break;
      }
      case kOpName: {
        if (wc >= 3U) {
          out->names[arg(1U)] = read_spv_literal_string(words, cursor + 2U, cursor + wc);
        }
        break;
      }
      case kOpMemberName: {
        if (wc >= 4U) {
          out->member_names[make_member_key(arg(1U), arg(2U))] =
              read_spv_literal_string(words, cursor + 3U, cursor + wc);
        }
        break;
      }
      case kOpDecorate: {
        if (wc >= 3U) {
          IdDecorations& dec = out->id_decs[arg(1U)];
          const std::uint32_t kind = arg(2U);
          if (kind == kDecBlock) {
            dec.block = true;
          } else if (kind == kDecBufferBlock) {
            dec.buffer_block = true;
          } else if (kind == kDecBuiltIn) {
            dec.builtin = true;
          } else if (kind == kDecLocation && wc >= 4U) {
            dec.location = arg(3U);
          } else if (kind == kDecBinding && wc >= 4U) {
            dec.binding = arg(3U);
          } else if (kind == kDecDescriptorSet && wc >= 4U) {
            dec.descriptor_set = arg(3U);
          } else if (kind == kDecArrayStride && wc >= 4U) {
            dec.array_stride = arg(3U);
          }
        }
        break;
      }
      case kOpMemberDecorate: {
        if (wc >= 4U) {
          MemberDecorations& mdec = out->member_decs[make_member_key(arg(1U), arg(2U))];
          const std::uint32_t kind = arg(3U);
          if (kind == kDecBuiltIn) {
            mdec.builtin = true;
          } else if (kind == kDecOffset && wc >= 5U) {
            mdec.offset = arg(4U);
          } else if (kind == kDecMatrixStride && wc >= 5U) {
            mdec.matrix_stride = arg(4U);
          }
        }
        break;
      }
      case kOpGroupDecorate: {
        if (wc >= 3U) {
          const auto grp_it = out->id_decs.find(arg(1U));
          if (grp_it != out->id_decs.end()) {
            const IdDecorations grp = grp_it->second;
            for (std::uint32_t i = 2U; i < wc; ++i) {
              out->id_decs[arg(i)].merge_from(grp);
            }
          }
        }
        break;
      }
      case kOpGroupMemberDecorate: {
        if (wc >= 4U) {
          const auto grp_it = out->id_decs.find(arg(1U));
          if (grp_it != out->id_decs.end()) {
            const IdDecorations grp = grp_it->second;
            for (std::uint32_t i = 2U; i + 1U < wc; i += 2U) {
              out->member_decs[make_member_key(arg(i), arg(i + 1U))].merge_from(grp);
            }
          }
        }
        break;
      }
      case kOpTypeVoid: {
        if (wc == 2U) {
          out->types[arg(1U)] = SpvType{.kind = TypeKind::void_ty};
        }
        break;
      }
      case kOpTypeBool: {
        if (wc == 2U) {
          out->types[arg(1U)] = SpvType{.kind = TypeKind::boolean};
        }
        break;
      }
      case kOpTypeInt: {
        if (wc == 4U) {
          out->types[arg(1U)] = SpvType{
              .kind = TypeKind::integer,
              .width = arg(2U),
              .signedness = arg(3U),
          };
        }
        break;
      }
      case kOpTypeFloat: {
        if (wc == 3U) {
          out->types[arg(1U)] = SpvType{
              .kind = TypeKind::floating,
              .width = arg(2U),
          };
        }
        break;
      }
      case kOpTypeVector: {
        if (wc == 4U) {
          out->types[arg(1U)] = SpvType{
              .kind = TypeKind::vector,
              .elem_type_id = arg(2U),
              .count = arg(3U),
          };
        }
        break;
      }
      case kOpTypeMatrix: {
        if (wc == 4U) {
          out->types[arg(1U)] = SpvType{
              .kind = TypeKind::matrix,
              .elem_type_id = arg(2U),
              .count = arg(3U),
          };
        }
        break;
      }
      case kOpTypeImage: {
        if (wc >= 9U) {
          out->types[arg(1U)] = SpvType{
              .kind = TypeKind::image,
              .elem_type_id = arg(2U),
              .dim = arg(3U),
              .depth = arg(4U),
              .arrayed = arg(5U),
              .ms = arg(6U),
              .sampled = arg(7U),
          };
        }
        break;
      }
      case kOpTypeSampler: {
        if (wc == 2U) {
          out->types[arg(1U)] = SpvType{.kind = TypeKind::sampler};
        }
        break;
      }
      case kOpTypeSampledImage: {
        if (wc == 3U) {
          out->types[arg(1U)] = SpvType{
              .kind = TypeKind::sampled_image,
              .elem_type_id = arg(2U),
          };
        }
        break;
      }
      case kOpTypeArray: {
        if (wc == 4U) {
          out->types[arg(1U)] = SpvType{
              .kind = TypeKind::array,
              .elem_type_id = arg(2U),
              .length_const_id = arg(3U),
          };
        }
        break;
      }
      case kOpTypeRuntimeArray: {
        if (wc == 3U) {
          out->types[arg(1U)] = SpvType{
              .kind = TypeKind::runtime_array,
              .elem_type_id = arg(2U),
          };
        }
        break;
      }
      case kOpTypeStruct: {
        if (wc >= 2U) {
          SpvType st;
          st.kind = TypeKind::structure;
          st.member_type_ids.reserve(wc - 2U);
          for (std::uint32_t i = 2U; i < wc; ++i) {
            st.member_type_ids.push_back(arg(i));
          }
          out->types[arg(1U)] = std::move(st);
        }
        break;
      }
      case kOpTypePointer: {
        if (wc == 4U) {
          out->types[arg(1U)] = SpvType{
              .kind = TypeKind::pointer,
              .elem_type_id = arg(3U),
              .storage_class = arg(2U),
          };
        }
        break;
      }
      case kOpConstant:
      case kOpSpecConstant: {
        if (wc == 4U) {
          const auto ty_it = out->types.find(arg(1U));
          if (ty_it != out->types.end() && ty_it->second.kind == TypeKind::integer &&
              ty_it->second.width == 32U) {
            out->u32_constants[arg(2U)] = arg(3U);
          }
        }
        break;
      }
      case kOpVariable: {
        if (wc >= 4U && current_func_id == 0U) {
          const std::uint32_t sc = arg(3U);
          if (sc != kStorageFunction) {
            out->module_vars.push_back(SpvVariable{
                .id = arg(2U),
                .ptr_type_id = arg(1U),
                .storage_class = sc,
            });
          }
        }
        break;
      }
      case kOpFunction: {
        if (wc >= 3U) {
          current_func_id = arg(2U);
        }
        break;
      }
      case kOpFunctionEnd: {
        current_func_id = 0U;
        break;
      }
      case kOpFunctionCall: {
        if (current_func_id != 0U && wc >= 4U) {
          func_calls[current_func_id].insert(arg(3U));
          auto& refs = func_ref_ids[current_func_id];
          for (std::uint32_t i = 4U; i < wc; ++i) {
            refs.insert(arg(i));
          }
        }
        break;
      }
      case kOpLoad:
      case kOpAccessChain:
      case kOpInBoundsAccessChain:
      case kOpPtrAccessChain:
      case kOpInBoundsPtrAccessChain:
      case kOpImageTexelPointer:
      case kOpArrayLength:
      case kOpCopyObject: {
        if (current_func_id != 0U && wc >= 4U) {
          func_ref_ids[current_func_id].insert(arg(3U));
        }
        break;
      }
      case kOpCopyMemory:
      case kOpCopyMemorySized: {
        if (current_func_id != 0U && wc >= 3U) {
          auto& refs = func_ref_ids[current_func_id];
          refs.insert(arg(1U));
          refs.insert(arg(2U));
        }
        break;
      }
      case kOpSelect: {
        if (current_func_id != 0U && wc >= 6U) {
          auto& refs = func_ref_ids[current_func_id];
          refs.insert(arg(4U));
          refs.insert(arg(5U));
        }
        break;
      }
      case kOpPhi: {
        if (current_func_id != 0U && wc >= 5U) {
          auto& refs = func_ref_ids[current_func_id];
          for (std::uint32_t i = 3U; i < wc; i += 2U) {
            refs.insert(arg(i));
          }
        }
        break;
      }
      default:
        break;
    }

    cursor += wc;
  }

  if (out->has_frag_main && out->entry_func_id != 0U) {
    std::unordered_set<std::uint32_t> module_var_set;
    module_var_set.reserve(out->module_vars.size());
    for (const SpvVariable& v : out->module_vars) {
      module_var_set.insert(v.id);
    }

    std::unordered_set<std::uint32_t> visited_funcs;
    std::queue<std::uint32_t> q;
    visited_funcs.insert(out->entry_func_id);
    q.push(out->entry_func_id);

    while (!q.empty()) {
      const std::uint32_t fn = q.front();
      q.pop();

      if (const auto ref_it = func_ref_ids.find(fn); ref_it != func_ref_ids.end()) {
        for (const std::uint32_t rid : ref_it->second) {
          if (module_var_set.contains(rid)) {
            out->active_var_ids.insert(rid);
          }
        }
      }
      if (const auto call_it = func_calls.find(fn); call_it != func_calls.end()) {
        for (const std::uint32_t callee : call_it->second) {
          if (visited_funcs.insert(callee).second) {
            q.push(callee);
          }
        }
      }
    }
  }

  return true;
}

const SpvType* find_type(const ParsedSpvModule& mod, std::uint32_t type_id) noexcept {
  const auto it = mod.types.find(type_id);
  return (it != mod.types.end()) ? &it->second : nullptr;
}

const IdDecorations* find_id_decs(const ParsedSpvModule& mod, std::uint32_t id) noexcept {
  const auto it = mod.id_decs.find(id);
  return (it != mod.id_decs.end()) ? &it->second : nullptr;
}

const MemberDecorations* find_member_decs(const ParsedSpvModule& mod, std::uint32_t struct_id,
                                          std::uint32_t member_idx) noexcept {
  const auto it = mod.member_decs.find(make_member_key(struct_id, member_idx));
  return (it != mod.member_decs.end()) ? &it->second : nullptr;
}

bool is_builtin_var(const ParsedSpvModule& mod, std::uint32_t var_id,
                    std::uint32_t pointee_type_id) noexcept {
  if (const IdDecorations* vdec = find_id_decs(mod, var_id); vdec != nullptr && vdec->builtin) {
    return true;
  }
  if (const IdDecorations* tdec = find_id_decs(mod, pointee_type_id);
      tdec != nullptr && tdec->builtin) {
    return true;
  }
  if (const SpvType* pt = find_type(mod, pointee_type_id);
      pt != nullptr && pt->kind == TypeKind::structure) {
    for (std::uint32_t i = 0U; i < static_cast<std::uint32_t>(pt->member_type_ids.size()); ++i) {
      if (const MemberDecorations* mdec = find_member_decs(mod, pointee_type_id, i);
          mdec != nullptr && mdec->builtin) {
        return true;
      }
    }
  }
  return false;
}

bool is_float_vec_n(const ParsedSpvModule& mod, std::uint32_t type_id,
                    std::uint32_t expected_n) noexcept {
  const SpvType* vec_ty = find_type(mod, type_id);
  if (vec_ty == nullptr || vec_ty->kind != TypeKind::vector || vec_ty->count != expected_n) {
    return false;
  }
  const SpvType* comp_ty = find_type(mod, vec_ty->elem_type_id);
  return comp_ty != nullptr && comp_ty->kind == TypeKind::floating && comp_ty->width == 32U;
}

std::optional<UniformFieldType> map_leaf_uniform_type(const ParsedSpvModule& mod,
                                                      std::uint32_t type_id) noexcept {
  const SpvType* ty = find_type(mod, type_id);
  if (ty == nullptr) {
    return std::nullopt;
  }
  switch (ty->kind) {
    case TypeKind::floating:
      return (ty->width == 32U) ? std::optional<UniformFieldType>(UniformFieldType::f32)
                                : std::nullopt;
    case TypeKind::integer:
      if (ty->width != 32U) {
        return std::nullopt;
      }
      return (ty->signedness != 0U) ? UniformFieldType::i32 : UniformFieldType::u32;
    case TypeKind::boolean:
      return UniformFieldType::boolean;
    case TypeKind::vector: {
      const SpvType* comp = find_type(mod, ty->elem_type_id);
      if (comp == nullptr) {
        return std::nullopt;
      }
      if (comp->kind == TypeKind::floating && comp->width == 32U) {
        switch (ty->count) {
          case 2U:
            return UniformFieldType::vec2;
          case 3U:
            return UniformFieldType::vec3;
          case 4U:
            return UniformFieldType::vec4;
          default:
            return std::nullopt;
        }
      }
      if (comp->kind == TypeKind::integer && comp->width == 32U) {
        if (comp->signedness != 0U) {
          switch (ty->count) {
            case 2U:
              return UniformFieldType::ivec2;
            case 3U:
              return UniformFieldType::ivec3;
            case 4U:
              return UniformFieldType::ivec4;
            default:
              return std::nullopt;
          }
        }
        switch (ty->count) {
          case 2U:
            return UniformFieldType::uvec2;
          case 3U:
            return UniformFieldType::uvec3;
          case 4U:
            return UniformFieldType::uvec4;
          default:
            return std::nullopt;
        }
      }
      return std::nullopt;
    }
    case TypeKind::matrix: {
      const SpvType* col_vec = find_type(mod, ty->elem_type_id);
      if (col_vec == nullptr || col_vec->kind != TypeKind::vector || col_vec->count != ty->count) {
        return std::nullopt;
      }
      const SpvType* comp = find_type(mod, col_vec->elem_type_id);
      if (comp == nullptr || comp->kind != TypeKind::floating || comp->width != 32U) {
        return std::nullopt;
      }
      switch (ty->count) {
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
    default:
      return std::nullopt;
  }
}

}  // namespace spv_reflect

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
  if (std::string_view(glsl_source.data() + i, glsl_source.size() - i).starts_with(kVersionKw)) {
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

  // ---- Stage 3a..3d: Dependency-Free SPIR-V 1.3 Binary Reflection -----------
  spv_reflect::ParsedSpvModule spv_mod;
  if (!spv_reflect::parse_spv_module(spv_words, &spv_mod)) {
    push_diagnostic(diagnostics, request.shader_name, 0, 0,
                    "Malformed SPIR-V module during shader reflection");
    return ErrorCode::unsupported_format;
  }

  // 3a. Verify fragment entry point `void main()`
  if (!spv_mod.has_frag_main) {
    push_diagnostic(diagnostics, request.shader_name, 0, 0,
                    "Shader must declare fragment entry point 'void main()'");
    return ErrorCode::invalid_argument;
  }

  std::vector<const spv_reflect::SpvVariable*> stage_inputs;
  std::vector<const spv_reflect::SpvVariable*> stage_outputs;
  std::vector<const spv_reflect::SpvVariable*> uniform_buffers;
  std::vector<const spv_reflect::SpvVariable*> sampled_images;

  for (const spv_reflect::SpvVariable& var : spv_mod.module_vars) {
    const spv_reflect::SpvType* ptr_ty = spv_reflect::find_type(spv_mod, var.ptr_type_id);
    if (ptr_ty == nullptr || ptr_ty->kind != spv_reflect::TypeKind::pointer) {
      push_diagnostic(diagnostics, request.shader_name, 0, 0,
                      "Malformed OpVariable pointer type in SPIR-V");
      return ErrorCode::unsupported_format;
    }
    const std::uint32_t pointee_id = ptr_ty->elem_type_id;
    const spv_reflect::SpvType* pointee_ty = spv_reflect::find_type(spv_mod, pointee_id);
    if (pointee_ty == nullptr) {
      push_diagnostic(diagnostics, request.shader_name, 0, 0,
                      "Missing pointee type in SPIR-V OpVariable");
      return ErrorCode::unsupported_format;
    }

    switch (var.storage_class) {
      case spv_reflect::kStoragePrivate:
      case spv_reflect::kStorageFunction:
        break;
      case spv_reflect::kStorageInput: {
        if (!spv_reflect::is_builtin_var(spv_mod, var.id, pointee_id)) {
          stage_inputs.push_back(&var);
        }
        break;
      }
      case spv_reflect::kStorageOutput: {
        if (!spv_reflect::is_builtin_var(spv_mod, var.id, pointee_id)) {
          stage_outputs.push_back(&var);
        }
        break;
      }
      case spv_reflect::kStorageUniform: {
        const spv_reflect::IdDecorations* sdec = spv_reflect::find_id_decs(spv_mod, pointee_id);
        if (pointee_ty->kind == spv_reflect::TypeKind::structure && sdec != nullptr &&
            sdec->block && !sdec->buffer_block) {
          uniform_buffers.push_back(&var);
        } else {
          push_diagnostic(
              diagnostics, request.shader_name, 0, 0,
              "Disallowed shader resource type (only binding=0 std140 UBO and combined sampler2D textures are permitted)");
          return ErrorCode::unsupported_format;
        }
        break;
      }
      case spv_reflect::kStorageUniformConstant: {
        std::uint32_t leaf_id = pointee_id;
        const spv_reflect::SpvType* leaf_ty = pointee_ty;
        while (leaf_ty != nullptr && (leaf_ty->kind == spv_reflect::TypeKind::array ||
                                      leaf_ty->kind == spv_reflect::TypeKind::runtime_array)) {
          leaf_id = leaf_ty->elem_type_id;
          leaf_ty = spv_reflect::find_type(spv_mod, leaf_id);
        }
        if (leaf_ty != nullptr && leaf_ty->kind == spv_reflect::TypeKind::sampled_image) {
          sampled_images.push_back(&var);
        } else {
          push_diagnostic(
              diagnostics, request.shader_name, 0, 0,
              "Disallowed shader resource type (only binding=0 std140 UBO and combined sampler2D textures are permitted)");
          return ErrorCode::unsupported_format;
        }
        break;
      }
      default: {
        // Reject SSBOs (StorageBuffer), PushConstant, AtomicCounter, StorageImage, Workgroup, etc.
        push_diagnostic(
            diagnostics, request.shader_name, 0, 0,
            "Disallowed shader resource type (only binding=0 std140 UBO and combined sampler2D textures are permitted)");
        return ErrorCode::unsupported_format;
      }
    }
  }

  // 3b. Validate Full-screen Triangle stage I/O contract (location 0 in vec2, location 0 out vec4)
  for (const spv_reflect::SpvVariable* inp : stage_inputs) {
    const spv_reflect::IdDecorations* vdec = spv_reflect::find_id_decs(spv_mod, inp->id);
    const std::uint32_t loc = (vdec != nullptr && vdec->location.has_value())
                                  ? *vdec->location
                                  : std::numeric_limits<std::uint32_t>::max();
    const spv_reflect::SpvType* ptr_ty = spv_reflect::find_type(spv_mod, inp->ptr_type_id);
    if (loc != 0U || ptr_ty == nullptr ||
        !spv_reflect::is_float_vec_n(spv_mod, ptr_ty->elem_type_id, 2U)) {
      push_diagnostic(diagnostics, request.shader_name, 0, 0,
                      "Fragment shader may only consume location 0 vec2 input (v_uv)");
      return ErrorCode::invalid_argument;
    }
  }

  bool has_loc0_vec4_out = false;
  for (const spv_reflect::SpvVariable* out_var : stage_outputs) {
    const spv_reflect::IdDecorations* vdec = spv_reflect::find_id_decs(spv_mod, out_var->id);
    const std::uint32_t loc = (vdec != nullptr && vdec->location.has_value())
                                  ? *vdec->location
                                  : std::numeric_limits<std::uint32_t>::max();
    const spv_reflect::SpvType* ptr_ty = spv_reflect::find_type(spv_mod, out_var->ptr_type_id);
    if (loc == 0U && ptr_ty != nullptr &&
        spv_reflect::is_float_vec_n(spv_mod, ptr_ty->elem_type_id, 4U)) {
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
  if (uniform_buffers.size() > 1U) {
    push_diagnostic(diagnostics, request.shader_name, 0, 0,
                    "Shader declares " + std::to_string(uniform_buffers.size()) +
                        " UBOs; at most 1 UBO at binding 0 is allowed");
    return ErrorCode::invalid_argument;
  }

  std::unordered_set<std::string> param_names;
  param_names.reserve(request.params.size());
  for (const EffectParamDecl& p : request.params) {
    param_names.insert(p.name);
  }

  if (!uniform_buffers.empty()) {
    const spv_reflect::SpvVariable* ubo_var = uniform_buffers[0];
    const spv_reflect::IdDecorations* ubo_dec = spv_reflect::find_id_decs(spv_mod, ubo_var->id);
    const std::uint32_t ubo_set =
        (ubo_dec != nullptr && ubo_dec->descriptor_set.has_value()) ? *ubo_dec->descriptor_set : 0U;
    const std::uint32_t ubo_binding =
        (ubo_dec != nullptr && ubo_dec->binding.has_value()) ? *ubo_dec->binding : 0U;
    if (ubo_set != 0U || ubo_binding != 0U) {
      push_diagnostic(diagnostics, request.shader_name, 0, 0,
                      "UBO must use layout(set = 0, binding = 0, std140), got set=" +
                          std::to_string(ubo_set) + ", binding=" + std::to_string(ubo_binding));
      return ErrorCode::invalid_argument;
    }

    const spv_reflect::SpvType* ubo_ptr_ty = spv_reflect::find_type(spv_mod, ubo_var->ptr_type_id);
    const std::uint32_t struct_id = (ubo_ptr_ty != nullptr) ? ubo_ptr_ty->elem_type_id : 0U;
    const spv_reflect::SpvType* ubo_struct = spv_reflect::find_type(spv_mod, struct_id);
    if (ubo_struct == nullptr || ubo_struct->member_type_ids.empty()) {
      push_diagnostic(diagnostics, request.shader_name, 0, 0, "UBO struct cannot be empty");
      return ErrorCode::unsupported_format;
    }

    const auto member_count = static_cast<std::uint32_t>(ubo_struct->member_type_ids.size());
    result.uniform_buffer.binding = ubo_binding;
    result.uniform_buffer.fields.reserve(member_count);
    std::uint64_t max_end_offset = 0U;

    for (std::uint32_t i = 0U; i < member_count; ++i) {
      std::string m_name;
      if (const auto mn_it = spv_mod.member_names.find(spv_reflect::make_member_key(struct_id, i));
          mn_it != spv_mod.member_names.end()) {
        m_name = mn_it->second;
      }
      if (m_name.empty()) {
        m_name = "_m" + std::to_string(i);
      }

      const spv_reflect::MemberDecorations* mdec =
          spv_reflect::find_member_decs(spv_mod, struct_id, i);
      if (mdec == nullptr || !mdec->offset.has_value()) {
        push_diagnostic(diagnostics, request.shader_name, 0, 0,
                        "UBO field '" + m_name + "' missing SPIR-V Offset decoration");
        return ErrorCode::invalid_argument;
      }
      const std::uint32_t m_offset = *mdec->offset;

      // Unwrap optional array dimensions while collecting strides and element counts.
      std::uint32_t cur_type_id = ubo_struct->member_type_ids[i];
      const spv_reflect::SpvType* cur_type = spv_reflect::find_type(spv_mod, cur_type_id);
      struct ArrayLevel {
        std::uint32_t len = 0U;
        std::optional<std::uint32_t> stride;
      };
      std::vector<ArrayLevel> array_levels;
      while (cur_type != nullptr && cur_type->kind == spv_reflect::TypeKind::array) {
        const auto len_it = spv_mod.u32_constants.find(cur_type->length_const_id);
        if (len_it == spv_mod.u32_constants.end() || len_it->second == 0U) {
          push_diagnostic(diagnostics, request.shader_name, 0, 0,
                          "UBO array field '" + m_name + "' has invalid array length");
          return ErrorCode::unsupported_format;
        }
        const spv_reflect::IdDecorations* adec = spv_reflect::find_id_decs(spv_mod, cur_type_id);
        array_levels.push_back(ArrayLevel{
            .len = len_it->second,
            .stride = (adec != nullptr) ? adec->array_stride : std::nullopt,
        });
        cur_type_id = cur_type->elem_type_id;
        cur_type = spv_reflect::find_type(spv_mod, cur_type_id);
      }

      const auto mapped_ftype = spv_reflect::map_leaf_uniform_type(spv_mod, cur_type_id);
      if (!mapped_ftype.has_value() || cur_type == nullptr) {
        push_diagnostic(diagnostics, request.shader_name, 0, 0,
                        "Unsupported UBO field type for '" + m_name + "'");
        return ErrorCode::unsupported_format;
      }

      std::uint64_t m_size = uniform_field_std140_size(*mapped_ftype);
      if (cur_type->kind == spv_reflect::TypeKind::matrix && mdec->matrix_stride.has_value()) {
        m_size = static_cast<std::uint64_t>(*mdec->matrix_stride) * cur_type->count;
      }

      // Compute nested array byte size from innermost to outermost dimension.
      for (auto it = array_levels.rbegin(); it != array_levels.rend(); ++it) {
        const std::uint64_t elem_stride = it->stride.has_value() ? *it->stride : m_size;
        if (elem_stride == 0U || it->len > (kMaxUboSizeBytes / elem_stride)) {
          push_diagnostic(diagnostics, request.shader_name, 0, 0,
                          "UBO array field '" + m_name + "' exceeds maximum UBO size");
          return ErrorCode::unsupported_format;
        }
        m_size = elem_stride * it->len;
      }

      const std::uint64_t end_offset = static_cast<std::uint64_t>(m_offset) + m_size;
      if (end_offset > max_end_offset) {
        max_end_offset = end_offset;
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

    const std::uint64_t aligned_size =
        (max_end_offset > 0U) ? ((max_end_offset + 15U) & ~std::uint64_t{15U}) : 0U;
    if (aligned_size == 0U || aligned_size > kMaxUboSizeBytes) {
      push_diagnostic(diagnostics, request.shader_name, 0, 0,
                      "UBO aligned size " + std::to_string(aligned_size) +
                          " bytes exceeds maximum allowed " + std::to_string(kMaxUboSizeBytes));
      return ErrorCode::unsupported_format;
    }
    result.uniform_buffer.size_bytes = static_cast<std::uint32_t>(aligned_size);

    std::sort(result.uniform_buffer.fields.begin(), result.uniform_buffer.fields.end(),
              [](const UniformFieldLayout& a, const UniformFieldLayout& b) {
                return a.offset < b.offset;
              });
  }

  // 3d. Reflect & validate textures (<= 8 textures, set=0, binding >= 1, 2D sampled images)
  if (sampled_images.size() > kMaxTextureBindings) {
    push_diagnostic(diagnostics, request.shader_name, 0, 0,
                    "Shader uses " + std::to_string(sampled_images.size()) +
                        " textures, exceeding limit " + std::to_string(kMaxTextureBindings));
    return ErrorCode::unsupported_format;
  }

  std::unordered_map<std::uint32_t, std::string> all_tex_by_binding;
  std::unordered_map<std::uint32_t, std::string> active_tex_by_binding;
  for (const spv_reflect::SpvVariable* tex : sampled_images) {
    std::string t_name;
    if (const auto n_it = spv_mod.names.find(tex->id);
        n_it != spv_mod.names.end() && !n_it->second.empty()) {
      t_name = n_it->second;
    } else {
      t_name = "_" + std::to_string(tex->id);
    }

    const spv_reflect::SpvType* ptr_ty = spv_reflect::find_type(spv_mod, tex->ptr_type_id);
    const spv_reflect::SpvType* si_ty =
        (ptr_ty != nullptr) ? spv_reflect::find_type(spv_mod, ptr_ty->elem_type_id) : nullptr;
    const spv_reflect::SpvType* img_ty =
        (si_ty != nullptr && si_ty->kind == spv_reflect::TypeKind::sampled_image)
            ? spv_reflect::find_type(spv_mod, si_ty->elem_type_id)
            : nullptr;
    if (img_ty == nullptr || img_ty->kind != spv_reflect::TypeKind::image ||
        img_ty->dim != spv_reflect::kDim2D || img_ty->depth != 0U || img_ty->arrayed != 0U ||
        img_ty->ms != 0U || img_ty->sampled != 1U) {
      push_diagnostic(diagnostics, request.shader_name, 0, 0,
                      "Texture '" + t_name + "' must be a non-array 2D sampler2D");
      return ErrorCode::unsupported_format;
    }

    const spv_reflect::IdDecorations* tdec = spv_reflect::find_id_decs(spv_mod, tex->id);
    const std::uint32_t t_set =
        (tdec != nullptr && tdec->descriptor_set.has_value()) ? *tdec->descriptor_set : 0U;
    const std::uint32_t t_binding =
        (tdec != nullptr && tdec->binding.has_value()) ? *tdec->binding : 0U;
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
    if (!all_tex_by_binding.emplace(t_binding, t_name).second) {
      push_diagnostic(diagnostics, request.shader_name, 0, 0,
                      "Duplicate texture binding " + std::to_string(t_binding));
      return ErrorCode::invalid_argument;
    }
    if (spv_mod.active_var_ids.contains(tex->id)) {
      active_tex_by_binding.emplace(t_binding, t_name);
    }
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

#if YACUT_HAS_SPIRV_CROSS_MSL
  // ---- Stage 3e: SPIRV-Cross MSL 2.3 Transpilation (Apple Metal / Cross-Pack) ----
  try {
    spirv_cross::Parser parser(reinterpret_cast<const std::uint32_t*>(spv_words.data()),
                               spv_words.size());
    parser.parse();

    spirv_cross::CompilerMSL msl(std::move(parser.get_parsed_ir()));
    const spirv_cross::ShaderResources active_res =
        msl.get_shader_resources(msl.get_active_interface_variables());

    auto msl_opts = msl.get_msl_options();
#if defined(__APPLE__) && defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE
    msl_opts.platform = spirv_cross::CompilerMSL::Options::iOS;
#else
    msl_opts.platform = spirv_cross::CompilerMSL::Options::macOS;
#endif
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
        std::string msg = "Generated MSL missing 1:1 binding ";
        msg += tex_attr;
        msg += " / ";
        msg += smp_attr;
        msg += " for '";
        msg += r_name;
        msg += '\'';
        push_diagnostic(diagnostics, request.shader_name, 0, 0, std::move(msg));
        return ErrorCode::unsupported_format;
      }
    }
  } catch (const spirv_cross::CompilerError& err) {
    push_diagnostic(diagnostics, request.shader_name, 0, 0,
                    std::string("SPIRV-Cross error: ") + err.what());
    return ErrorCode::unsupported_format;
  } catch (const std::exception& err) {
    push_diagnostic(diagnostics, request.shader_name, 0, 0,
                    std::string("Shader transpilation error: ") + err.what());
    return ErrorCode::unsupported_format;
  }
#endif

  return result;
}

}  // namespace yacut::effect
