// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/effect/effect_manifest.hpp"

#if !defined(__cpp_exceptions) && !defined(__EXCEPTIONS) && !defined(_CPPUNWIND)
#define JSON_NOEXCEPTION 1
#endif

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <unordered_set>
#include <utility>

#include "yacut/core/numeric_cast.hpp"
#include "yacut/effect/spirv_validator.hpp"

namespace yacut::effect {
namespace {

using core::AnimValueType;
using core::BigNumber;
using core::ColorRGBA;
using core::ErrorCode;
using core::EvaluatedValue;
using core::Vec2;
using core::Vec3;
using core::Vec4;
using nlohmann::json;

const json* find_field(const json& obj, const char* key) {
  if (!obj.is_object()) {
    return nullptr;
  }
  const auto it = obj.find(key);
  return it == obj.end() ? nullptr : &*it;
}

std::optional<std::uint32_t> read_u32(const json& obj, const char* key) {
  const json* v = find_field(obj, key);
  if (v == nullptr) {
    return std::nullopt;
  }
  if (v->is_number_unsigned()) {
    const auto raw = v->get<std::uint64_t>();
    if (raw > std::numeric_limits<std::uint32_t>::max()) {
      return std::nullopt;
    }
    return static_cast<std::uint32_t>(raw);
  }
  if (v->is_number_integer()) {
    const auto raw = v->get<std::int64_t>();
    if (raw < 0 || raw > static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max())) {
      return std::nullopt;
    }
    return static_cast<std::uint32_t>(raw);
  }
  return std::nullopt;
}

std::optional<double> read_number(const json& v) {
  if (v.is_number()) {
    return v.get<double>();
  }
  return std::nullopt;
}

std::optional<std::string> read_string(const json& obj, const char* key) {
  const json* v = find_field(obj, key);
  if (v == nullptr || !v->is_string()) {
    return std::nullopt;
  }
  return v->get<std::string>();
}

std::optional<EvaluatedValue> parse_default_value(const json& v, AnimValueType type) {
  switch (type) {
    case AnimValueType::f64: {
      const auto n = read_number(v);
      if (!n.has_value()) return std::nullopt;
      return EvaluatedValue{*n};
    }
    case AnimValueType::i64: {
      if (v.is_number_unsigned()) {
        const auto u = v.get<std::uint64_t>();
        if (u > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
          return std::nullopt;
        }
        return EvaluatedValue{static_cast<std::int64_t>(u)};
      }
      if (v.is_number_integer()) {
        return EvaluatedValue{v.get<std::int64_t>()};
      }
      return std::nullopt;
    }
    case AnimValueType::big_number: {
      if (v.is_string()) {
        const auto bn = BigNumber::from_string(v.get<std::string>());
        if (!bn.has_value()) return std::nullopt;
        return EvaluatedValue{*bn};
      }
      if (v.is_number_unsigned()) {
        const auto bn = BigNumber::from_string(std::to_string(v.get<std::uint64_t>()));
        if (!bn.has_value()) return std::nullopt;
        return EvaluatedValue{*bn};
      }
      if (v.is_number_integer()) {
        return EvaluatedValue{BigNumber::from_int64(v.get<std::int64_t>())};
      }
      return std::nullopt;
    }
    case AnimValueType::boolean: {
      if (!v.is_boolean()) return std::nullopt;
      return EvaluatedValue{v.get<bool>()};
    }
    case AnimValueType::vec2: {
      if (!v.is_array() || v.size() != 2U) return std::nullopt;
      const auto x = read_number(v[0]);
      const auto y = read_number(v[1]);
      if (!x || !y) return std::nullopt;
      return EvaluatedValue{Vec2{*x, *y}};
    }
    case AnimValueType::vec3: {
      if (!v.is_array() || v.size() != 3U) return std::nullopt;
      const auto x = read_number(v[0]);
      const auto y = read_number(v[1]);
      const auto z = read_number(v[2]);
      if (!x || !y || !z) return std::nullopt;
      return EvaluatedValue{Vec3{*x, *y, *z}};
    }
    case AnimValueType::vec4: {
      if (!v.is_array() || v.size() != 4U) return std::nullopt;
      const auto x = read_number(v[0]);
      const auto y = read_number(v[1]);
      const auto z = read_number(v[2]);
      const auto w = read_number(v[3]);
      if (!x || !y || !z || !w) return std::nullopt;
      return EvaluatedValue{Vec4{*x, *y, *z, *w}};
    }
    case AnimValueType::color_rgba: {
      if (!v.is_array() || v.size() != 4U) return std::nullopt;
      const auto r = read_number(v[0]);
      const auto g = read_number(v[1]);
      const auto b = read_number(v[2]);
      const auto a = read_number(v[3]);
      if (!r || !g || !b || !a) return std::nullopt;
      const auto rf = core::try_double_to_float(*r);
      const auto gf = core::try_double_to_float(*g);
      const auto bf = core::try_double_to_float(*b);
      const auto af = core::try_double_to_float(*a);
      if (!rf || !gf || !bf || !af) return std::nullopt;
      return EvaluatedValue{ColorRGBA{*rf, *gf, *bf, *af}};
    }
    case AnimValueType::string: {
      if (!v.is_string()) return std::nullopt;
      return EvaluatedValue{v.get<std::string>()};
    }
  }
  return std::nullopt;
}

core::Expected<UniformBufferLayout> parse_uniform_buffer_layout(const json& ubo_obj) {
  if (!ubo_obj.is_object()) {
    return ErrorCode::invalid_argument;
  }
  const auto binding = read_u32(ubo_obj, "binding");
  const auto size_bytes = read_u32(ubo_obj, "size_bytes");
  if (!size_bytes.has_value()) {
    return ErrorCode::invalid_argument;
  }
  if (*size_bytes > kMaxUboSizeBytes) {
    return ErrorCode::unsupported_format;
  }

  UniformBufferLayout ubo;
  ubo.binding = binding.value_or(0U);
  ubo.size_bytes = *size_bytes;

  if (const json* fields_arr = find_field(ubo_obj, "fields");
      fields_arr != nullptr && !fields_arr->is_null()) {
    if (!fields_arr->is_array()) {
      return ErrorCode::invalid_argument;
    }
    std::unordered_set<std::string> seen_field_names;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> field_ranges;
    field_ranges.reserve(fields_arr->size());
    ubo.fields.reserve(fields_arr->size());
    for (const json& f : *fields_arr) {
      if (!f.is_object()) {
        return ErrorCode::invalid_argument;
      }
      const auto fname = read_string(f, "name");
      const auto ftype_str = read_string(f, "type");
      const auto offset = read_u32(f, "offset");
      const auto size = read_u32(f, "size");
      if (!fname.has_value() || fname->empty() || !ftype_str.has_value() || !offset.has_value() ||
          !size.has_value()) {
        return ErrorCode::invalid_argument;
      }
      if (!seen_field_names.insert(*fname).second) {
        return ErrorCode::invalid_argument;
      }
      const auto ftype = parse_uniform_field_type(*ftype_str);
      if (!ftype.has_value()) {
        return ErrorCode::unsupported_format;
      }
      const std::uint32_t min_size = uniform_field_std140_size(*ftype);
      if (*size < min_size) {
        return ErrorCode::invalid_argument;
      }
      const std::uint64_t start = static_cast<std::uint64_t>(*offset);
      const std::uint64_t end = start + static_cast<std::uint64_t>(*size);
      if (end > static_cast<std::uint64_t>(ubo.size_bytes)) {
        return ErrorCode::invalid_argument;
      }
      field_ranges.emplace_back(start, end);

      UniformFieldLayout layout;
      layout.name = *fname;
      layout.type = *ftype;
      layout.offset = *offset;
      layout.size = *size;

      if (const json* sys = find_field(f, "system"); sys != nullptr && !sys->is_null()) {
        if (!sys->is_boolean()) return ErrorCode::invalid_argument;
        layout.is_system = sys->get<bool>();
      }
      if (const json* param = find_field(f, "param"); param != nullptr && !param->is_null()) {
        if (!param->is_string()) return ErrorCode::invalid_argument;
        layout.param = param->get<std::string>();
      }
      if (const json* cs = find_field(f, "color_space"); cs != nullptr && !cs->is_null()) {
        if (!cs->is_string()) return ErrorCode::invalid_argument;
        const auto parsed_cs = parse_uniform_color_space(cs->get<std::string>());
        if (!parsed_cs.has_value()) return ErrorCode::unsupported_format;
        layout.color_space = *parsed_cs;
      }

      ubo.fields.push_back(std::move(layout));
    }
    std::sort(field_ranges.begin(), field_ranges.end());
    for (std::size_t i = 1U; i < field_ranges.size(); ++i) {
      if (field_ranges[i].first < field_ranges[i - 1U].second) {
        return ErrorCode::invalid_argument;
      }
    }
  }

  return ubo;
}

core::Expected<std::vector<EffectTextureSlot>> parse_texture_slots(
    const json& tex_arr, const UniformBufferLayout* ubo) {
  if (!tex_arr.is_array()) {
    return ErrorCode::invalid_argument;
  }
  if (tex_arr.size() > kMaxTextureBindings) {
    return ErrorCode::unsupported_format;
  }
  std::unordered_set<std::uint32_t> seen_bindings;
  std::unordered_set<std::string> seen_names;
  std::vector<EffectTextureSlot> slots;
  slots.reserve(tex_arr.size());
  for (const json& item : tex_arr) {
    if (!item.is_object()) {
      return ErrorCode::invalid_argument;
    }
    const auto binding = read_u32(item, "binding");
    const auto tname = read_string(item, "name");
    const auto src_str = read_string(item, "source");
    if (!binding.has_value() || !tname.has_value() || tname->empty() || !src_str.has_value()) {
      return ErrorCode::invalid_argument;
    }
    if (*binding == 0U) {
      // Section 4.3 契约：binding 0 永久保留给 UBO，纹理绑定从 1 开始。
      return ErrorCode::invalid_argument;
    }
    if (!seen_bindings.insert(*binding).second) {
      return ErrorCode::invalid_argument;
    }
    if (!seen_names.insert(*tname).second) {
      return ErrorCode::invalid_argument;
    }
    if (ubo != nullptr && ubo->size_bytes > 0U && *binding == ubo->binding) {
      return ErrorCode::invalid_argument;
    }
    const auto src = parse_texture_source(*src_str);
    if (!src.has_value()) {
      return ErrorCode::unsupported_format;
    }

    EffectTextureSlot slot;
    slot.binding = *binding;
    slot.name = *tname;
    slot.source = *src;

    if (const json* path_val = find_field(item, "path");
        path_val != nullptr && !path_val->is_null()) {
      if (!path_val->is_string()) return ErrorCode::invalid_argument;
      slot.path = path_val->get<std::string>();
    }
    if (slot.source == TextureSource::package_asset) {
      if (!is_safe_relative_package_path(slot.path)) {
        return ErrorCode::invalid_argument;
      }
    }

    if (const json* cm = find_field(item, "color_mode"); cm != nullptr && !cm->is_null()) {
      if (!cm->is_string()) return ErrorCode::invalid_argument;
      const auto parsed_cm = parse_texture_color_mode(cm->get<std::string>());
      if (!parsed_cm.has_value()) return ErrorCode::unsupported_format;
      slot.color_mode = *parsed_cm;
    }
    if (const json* flt = find_field(item, "filter"); flt != nullptr && !flt->is_null()) {
      if (!flt->is_string()) return ErrorCode::invalid_argument;
      const auto parsed_flt = parse_sampler_filter(flt->get<std::string>());
      if (!parsed_flt.has_value()) return ErrorCode::unsupported_format;
      slot.filter = *parsed_flt;
    }
    if (const json* addr = find_field(item, "address"); addr != nullptr && !addr->is_null()) {
      if (!addr->is_string()) return ErrorCode::invalid_argument;
      const auto parsed_addr = parse_sampler_address(addr->get<std::string>());
      if (!parsed_addr.has_value()) return ErrorCode::unsupported_format;
      slot.address = *parsed_addr;
    }

    slots.push_back(std::move(slot));
  }
  return slots;
}

bool has_ubo_texture_binding_collision(const UniformBufferLayout& ubo,
                                       const std::vector<EffectTextureSlot>& slots) noexcept {
  if (ubo.size_bytes == 0U) {
    return false;
  }
  for (const EffectTextureSlot& slot : slots) {
    if (slot.binding == ubo.binding) {
      return true;
    }
  }
  return false;
}

core::Expected<EffectShaderEntry> parse_shader_entry(const json& obj) {
  if (!obj.is_object()) {
    return ErrorCode::invalid_argument;
  }
  EffectShaderEntry entry;
  auto read_opt_path = [&](const char* key, std::string& dst) -> bool {
    const json* field = find_field(obj, key);
    if (field == nullptr || field->is_null()) {
      return true;
    }
    if (!field->is_string()) {
      return false;
    }
    dst = field->get<std::string>();
    if (!dst.empty() && !is_safe_relative_package_path(dst)) {
      return false;
    }
    return true;
  };

  if (!read_opt_path("vulkan_spv", entry.vulkan_spv) ||
      !read_opt_path("metal_macos_lib", entry.metal_macos_lib) ||
      !read_opt_path("metal_ios_lib", entry.metal_ios_lib) ||
      !read_opt_path("metal_msl", entry.metal_msl)) {
    return ErrorCode::invalid_argument;
  }

  if (const json* ep = find_field(obj, "entry_point"); ep != nullptr && !ep->is_null()) {
    if (!ep->is_string() || ep->get<std::string>().empty()) {
      return ErrorCode::invalid_argument;
    }
    entry.entry_point = ep->get<std::string>();
  }

  if (const json* ubo_obj = find_field(obj, "uniform_buffer");
      ubo_obj != nullptr && !ubo_obj->is_null()) {
    auto parsed_ubo = parse_uniform_buffer_layout(*ubo_obj);
    if (!parsed_ubo) {
      return parsed_ubo.error();
    }
    entry.uniform_buffer = std::move(parsed_ubo.value());
  }

  if (const json* tex_arr = find_field(obj, "textures");
      tex_arr != nullptr && !tex_arr->is_null()) {
    const UniformBufferLayout* own_ubo =
        entry.uniform_buffer.has_value() ? &(*entry.uniform_buffer) : nullptr;
    auto parsed_tex = parse_texture_slots(*tex_arr, own_ubo);
    if (!parsed_tex) {
      return parsed_tex.error();
    }
    entry.textures = std::move(parsed_tex.value());
  }

  if (entry.empty()) {
    return ErrorCode::invalid_argument;
  }
  return entry;
}

}  // namespace

std::optional<EffectKind> parse_effect_kind(std::string_view name) noexcept {
  if (name == "transition") return EffectKind::transition;
  if (name == "filter") return EffectKind::filter;
  if (name == "generator") return EffectKind::generator;
  return std::nullopt;
}

std::optional<TextureSource> parse_texture_source(std::string_view name) noexcept {
  if (name == "input_a") return TextureSource::input_a;
  if (name == "input_b") return TextureSource::input_b;
  if (name == "package_asset") return TextureSource::package_asset;
  if (name == "prev_pass") return TextureSource::prev_pass;
  if (name == "builtin") return TextureSource::builtin;
  return std::nullopt;
}

std::optional<TextureColorMode> parse_texture_color_mode(std::string_view name) noexcept {
  if (name == "data") return TextureColorMode::data;
  if (name == "working_color") return TextureColorMode::working_color;
  return std::nullopt;
}

std::optional<SamplerFilter> parse_sampler_filter(std::string_view name) noexcept {
  if (name == "linear") return SamplerFilter::linear;
  if (name == "nearest") return SamplerFilter::nearest;
  return std::nullopt;
}

std::optional<SamplerAddress> parse_sampler_address(std::string_view name) noexcept {
  if (name == "clamp" || name == "clamp_to_edge") return SamplerAddress::clamp_to_edge;
  if (name == "repeat") return SamplerAddress::repeat;
  if (name == "mirrored_repeat" || name == "mirror") return SamplerAddress::mirrored_repeat;
  return std::nullopt;
}

std::optional<UniformFieldType> parse_uniform_field_type(std::string_view name) noexcept {
  if (name == "f32" || name == "float") return UniformFieldType::f32;
  if (name == "i32" || name == "int") return UniformFieldType::i32;
  if (name == "u32" || name == "uint") return UniformFieldType::u32;
  if (name == "bool" || name == "boolean") return UniformFieldType::boolean;
  if (name == "vec2") return UniformFieldType::vec2;
  if (name == "vec3") return UniformFieldType::vec3;
  if (name == "vec4") return UniformFieldType::vec4;
  if (name == "ivec2") return UniformFieldType::ivec2;
  if (name == "ivec3") return UniformFieldType::ivec3;
  if (name == "ivec4") return UniformFieldType::ivec4;
  if (name == "uvec2") return UniformFieldType::uvec2;
  if (name == "uvec3") return UniformFieldType::uvec3;
  if (name == "uvec4") return UniformFieldType::uvec4;
  if (name == "mat2") return UniformFieldType::mat2;
  if (name == "mat3") return UniformFieldType::mat3;
  if (name == "mat4") return UniformFieldType::mat4;
  return std::nullopt;
}

std::optional<UniformColorSpace> parse_uniform_color_space(std::string_view name) noexcept {
  if (name == "linear") return UniformColorSpace::linear;
  if (name == "srgb") return UniformColorSpace::srgb;
  return std::nullopt;
}

std::uint32_t uniform_field_std140_size(UniformFieldType type) noexcept {
  switch (type) {
    case UniformFieldType::f32:
    case UniformFieldType::i32:
    case UniformFieldType::u32:
    case UniformFieldType::boolean:
      return 4U;
    case UniformFieldType::vec2:
    case UniformFieldType::ivec2:
    case UniformFieldType::uvec2:
      return 8U;
    case UniformFieldType::vec3:
    case UniformFieldType::ivec3:
    case UniformFieldType::uvec3:
      return 12U;
    case UniformFieldType::vec4:
    case UniformFieldType::ivec4:
    case UniformFieldType::uvec4:
      return 16U;
    case UniformFieldType::mat2:
      return 32U;
    case UniformFieldType::mat3:
      return 48U;
    case UniformFieldType::mat4:
      return 64U;
  }
  return 4U;
}

bool is_safe_relative_package_path(std::string_view path) noexcept {
  if (path.empty()) {
    return false;
  }
  if (path.front() == '/' || path.back() == '/') {
    return false;
  }
  for (const char ch : path) {
    if (ch == '\0' || ch == '\\' || ch == ':') {
      return false;
    }
  }
  std::size_t pos = 0;
  while (pos < path.size()) {
    const std::size_t slash = path.find('/', pos);
    const std::size_t end = (slash == std::string_view::npos) ? path.size() : slash;
    const std::string_view seg = path.substr(pos, end - pos);
    if (seg.empty() || seg == "." || seg == "..") {
      return false;
    }
    pos = (slash == std::string_view::npos) ? path.size() : (slash + 1U);
  }
  return true;
}

const EffectParamDecl* EffectManifest::find_param(std::string_view name) const noexcept {
  for (const auto& p : params) {
    if (p.name == name) {
      return &p;
    }
  }
  return nullptr;
}

const EffectShaderEntry* EffectManifest::find_shader(std::string_view shader_name) const noexcept {
  if (shader_name.empty()) {
    return entry_shader.empty() ? nullptr : &entry_shader;
  }
  for (const auto& [name, entry] : shaders) {
    if (name == shader_name) {
      return &entry;
    }
  }
  return nullptr;
}

const UniformBufferLayout& EffectManifest::shader_uniform_buffer(
    std::string_view shader_name) const noexcept {
  if (const EffectShaderEntry* entry = find_shader(shader_name);
      entry != nullptr && entry->uniform_buffer.has_value()) {
    return *entry->uniform_buffer;
  }
  return uniform_buffer;
}

const std::vector<EffectTextureSlot>& EffectManifest::shader_textures(
    std::string_view shader_name) const noexcept {
  if (const EffectShaderEntry* entry = find_shader(shader_name);
      entry != nullptr && entry->textures.has_value()) {
    return *entry->textures;
  }
  return textures;
}

core::Expected<EffectManifest> parse_effect_manifest(std::string_view json_text,
                                                     std::vector<std::string>* warnings) {
  const json root = json::parse(json_text.begin(), json_text.end(), nullptr, /*allow_exceptions=*/false);
  if (root.is_discarded() || !root.is_object()) {
    return ErrorCode::invalid_argument;
  }

  EffectManifest manifest;

  const auto schema_version = read_u32(root, "schema_version");
  if (!schema_version.has_value()) {
    return ErrorCode::invalid_argument;
  }
  if (*schema_version != kSupportedManifestSchemaVersion) {
    return ErrorCode::unsupported_format;
  }
  manifest.schema_version = *schema_version;

  const auto id = read_string(root, "id");
  if (!id.has_value() || id->empty()) {
    return ErrorCode::invalid_argument;
  }
  manifest.id = *id;

  if (const json* ver = find_field(root, "version"); ver != nullptr) {
    if (!ver->is_string() || ver->get<std::string>().empty()) {
      return ErrorCode::invalid_argument;
    }
    manifest.version = ver->get<std::string>();
  } else {
    manifest.version = "1.0.0";
  }

  const auto kind_str = read_string(root, "kind");
  if (!kind_str.has_value()) {
    return ErrorCode::invalid_argument;
  }
  const auto kind = parse_effect_kind(*kind_str);
  if (!kind.has_value()) {
    return ErrorCode::unsupported_format;
  }
  manifest.kind = *kind;

  // bounds_padding (可选静态外扩，单边范围 [0.0, 2048.0] 逻辑像素)
  if (const json* bp_obj = find_field(root, "bounds_padding");
      bp_obj != nullptr && !bp_obj->is_null()) {
    if (!bp_obj->is_object()) {
      return ErrorCode::invalid_argument;
    }
    auto read_pad = [&](const char* key, double& dst) -> bool {
      const json* v = find_field(*bp_obj, key);
      if (v == nullptr || v->is_null()) {
        return true;
      }
      const auto n = read_number(*v);
      if (!n.has_value() || !std::isfinite(*n) || *n < 0.0 || *n > kMaxBoundsPaddingPx) {
        return false;
      }
      dst = *n;
      return true;
    };
    if (!read_pad("top", manifest.bounds_padding.top) ||
        !read_pad("right", manifest.bounds_padding.right) ||
        !read_pad("bottom", manifest.bounds_padding.bottom) ||
        !read_pad("left", manifest.bounds_padding.left)) {
      return ErrorCode::invalid_argument;
    }
  }

  // entry_shader (单 Pass 入口)
  if (const json* entry_shader = find_field(root, "entry_shader");
      entry_shader != nullptr && !entry_shader->is_null()) {
    auto parsed_shader = parse_shader_entry(*entry_shader);
    if (!parsed_shader) {
      return parsed_shader.error();
    }
    manifest.entry_shader = std::move(parsed_shader.value());
  }

  // shaders (Phase 5 预留多 Pass 着色器表)
  if (const json* shaders_obj = find_field(root, "shaders");
      shaders_obj != nullptr && !shaders_obj->is_null()) {
    if (!shaders_obj->is_object()) {
      return ErrorCode::invalid_argument;
    }
    for (auto it = shaders_obj->begin(); it != shaders_obj->end(); ++it) {
      if (it.key().empty()) {
        return ErrorCode::invalid_argument;
      }
      auto parsed_shader = parse_shader_entry(it.value());
      if (!parsed_shader) {
        return parsed_shader.error();
      }
      manifest.shaders.emplace(it.key(), std::move(parsed_shader.value()));
    }
  }

  if (manifest.entry_shader.empty() && manifest.shaders.empty()) {
    return ErrorCode::invalid_argument;
  }

  // script (Phase 4 预留可选脚本声明)
  if (const json* script_obj = find_field(root, "script");
      script_obj != nullptr && !script_obj->is_null()) {
    if (!script_obj->is_object()) {
      return ErrorCode::invalid_argument;
    }
    const auto engine = read_string(*script_obj, "engine");
    const auto entry = read_string(*script_obj, "entry");
    if (!engine.has_value() || engine->empty() || !entry.has_value() ||
        !is_safe_relative_package_path(*entry)) {
      return ErrorCode::invalid_argument;
    }
    EffectScriptDecl decl;
    decl.engine = *engine;
    decl.entry = *entry;
    if (const json* fn = find_field(*script_obj, "function"); fn != nullptr && !fn->is_null()) {
      if (!fn->is_string() || fn->get<std::string>().empty()) {
        return ErrorCode::invalid_argument;
      }
      decl.function = fn->get<std::string>();
    }
    manifest.script = std::move(decl);
  }

  // params
  if (const json* params_arr = find_field(root, "params");
      params_arr != nullptr && !params_arr->is_null()) {
    if (!params_arr->is_array()) {
      return ErrorCode::invalid_argument;
    }
    std::unordered_set<std::string> seen_param_names;
    manifest.params.reserve(params_arr->size());
    for (const json& item : *params_arr) {
      if (!item.is_object()) {
        return ErrorCode::invalid_argument;
      }
      const auto pname = read_string(item, "name");
      const auto ptype_str = read_string(item, "type");
      const json* def_val = find_field(item, "default");
      if (!pname.has_value() || pname->empty() || !ptype_str.has_value() || def_val == nullptr) {
        return ErrorCode::invalid_argument;
      }
      if (!seen_param_names.insert(*pname).second) {
        return ErrorCode::invalid_argument;
      }
      const auto ptype = core::parse_anim_value_type(*ptype_str);
      if (!ptype.has_value()) {
        return ErrorCode::unsupported_format;
      }
      const auto parsed_default = parse_default_value(*def_val, *ptype);
      if (!parsed_default.has_value()) {
        return ErrorCode::invalid_argument;
      }

      EffectParamDecl decl;
      decl.name = *pname;
      decl.type = *ptype;
      decl.default_value = *parsed_default;

      if (const json* mn = find_field(item, "min"); mn != nullptr && !mn->is_null()) {
        const auto v = read_number(*mn);
        if (!v.has_value()) return ErrorCode::invalid_argument;
        decl.min_value = *v;
      }
      if (const json* mx = find_field(item, "max"); mx != nullptr && !mx->is_null()) {
        const auto v = read_number(*mx);
        if (!v.has_value()) return ErrorCode::invalid_argument;
        decl.max_value = *v;
      }
      if (decl.min_value.has_value() && decl.max_value.has_value() &&
          *decl.min_value > *decl.max_value) {
        return ErrorCode::invalid_argument;
      }
      if (const json* anim = find_field(item, "animatable"); anim != nullptr && !anim->is_null()) {
        if (!anim->is_boolean()) return ErrorCode::invalid_argument;
        decl.animatable = anim->get<bool>();
      }

      manifest.params.push_back(std::move(decl));
    }
  }

  // uniform_buffer
  if (const json* ubo_obj = find_field(root, "uniform_buffer");
      ubo_obj != nullptr && !ubo_obj->is_null()) {
    auto parsed_ubo = parse_uniform_buffer_layout(*ubo_obj);
    if (!parsed_ubo) {
      return parsed_ubo.error();
    }
    manifest.uniform_buffer = std::move(parsed_ubo.value());
  }

  // textures
  if (const json* tex_arr = find_field(root, "textures");
      tex_arr != nullptr && !tex_arr->is_null()) {
    auto parsed_tex = parse_texture_slots(*tex_arr, &manifest.uniform_buffer);
    if (!parsed_tex) {
      return parsed_tex.error();
    }
    manifest.textures = std::move(parsed_tex.value());
  }

  // 校验所有着色器的有效 (uniform_buffer, textures) 组合不存在 binding 冲突（包含回退顶层时的交叉场景）。
  if (!manifest.entry_shader.empty()) {
    if (has_ubo_texture_binding_collision(manifest.shader_uniform_buffer(""),
                                          manifest.shader_textures(""))) {
      return ErrorCode::invalid_argument;
    }
  }
  for (const auto& [shader_name, _] : manifest.shaders) {
    if (has_ubo_texture_binding_collision(manifest.shader_uniform_buffer(shader_name),
                                          manifest.shader_textures(shader_name))) {
      return ErrorCode::invalid_argument;
    }
  }

  if (warnings != nullptr && manifest.script.has_value() && manifest.script->engine != "lua54") {
    warnings->push_back("manifest declares unsupported script engine '" + manifest.script->engine +
                        "' (" + manifest.script->entry + ")");
  }

  return manifest;
}

}  // namespace yacut::effect
