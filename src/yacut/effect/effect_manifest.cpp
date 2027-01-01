// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/effect/effect_manifest.hpp"

#if !defined(__cpp_exceptions) && !defined(__EXCEPTIONS) && !defined(_CPPUNWIND)
#define JSON_NOEXCEPTION 1
#endif

#include <miniz.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <limits>
#include <map>
#include <system_error>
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
using nlohmann::ordered_json;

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
    default:
      return std::nullopt;
  }
  return std::nullopt;
}

bool check_json_depth_limit(const json& v, int max_depth) {
  if (max_depth < 0) {
    return false;
  }
  if (v.is_array()) {
    for (const json& child : v) {
      if (!check_json_depth_limit(child, max_depth - 1)) {
        return false;
      }
    }
  } else if (v.is_object()) {
    for (auto it = v.begin(); it != v.end(); ++it) {
      if (!check_json_depth_limit(it.value(), max_depth - 1)) {
        return false;
      }
    }
  }
  return true;
}

std::optional<std::uint32_t> read_positive_u32_val(const json& v) {
  if (v.is_number_unsigned()) {
    const auto raw = v.get<std::uint64_t>();
    if (raw == 0U || raw > std::numeric_limits<std::uint32_t>::max()) {
      return std::nullopt;
    }
    return static_cast<std::uint32_t>(raw);
  }
  if (v.is_number_integer()) {
    const auto raw = v.get<std::int64_t>();
    if (raw <= 0 || raw > static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max())) {
      return std::nullopt;
    }
    return static_cast<std::uint32_t>(raw);
  }
  return std::nullopt;
}

core::Expected<std::vector<std::pair<std::string, std::string>>> parse_uniform_map(
    const json& umap_obj) {
  if (!umap_obj.is_object()) {
    return ErrorCode::invalid_argument;
  }
  std::vector<std::pair<std::string, std::string>> out;
  out.reserve(umap_obj.size());
  for (auto it = umap_obj.begin(); it != umap_obj.end(); ++it) {
    if (it.key().empty()) {
      return ErrorCode::invalid_argument;
    }
    if (it.value().is_null()) {
      out.emplace_back(it.key(), std::string{});
    } else if (it.value().is_string()) {
      out.emplace_back(it.key(), it.value().get<std::string>());
    } else {
      return ErrorCode::invalid_argument;
    }
  }
  std::sort(out.begin(), out.end());
  return out;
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

core::Expected<EffectShaderEntry> parse_shader_entry(const json& obj,
                                                     bool allow_package_shorthand = false,
                                                     std::string_view default_glsl = {}) {
  if (allow_package_shorthand && obj.is_string()) {
    const std::string rel = obj.get<std::string>();
    if (!is_safe_relative_package_path(rel)) {
      return ErrorCode::invalid_argument;
    }
    EffectShaderEntry entry;
    entry.glsl = rel;
    return entry;
  }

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
      !read_opt_path("metal_msl", entry.metal_msl) ||
      !read_opt_path("glsl", entry.glsl)) {
    return ErrorCode::invalid_argument;
  }

  if (const json* glsl_src = find_field(obj, "glsl_source");
      glsl_src != nullptr && !glsl_src->is_null()) {
    if (!glsl_src->is_string() || glsl_src->get<std::string>().empty()) {
      return ErrorCode::invalid_argument;
    }
    entry.glsl_source = glsl_src->get<std::string>();
  }

  if (allow_package_shorthand && entry.empty() && !default_glsl.empty() &&
      is_safe_relative_package_path(default_glsl)) {
    entry.glsl = std::string(default_glsl);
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

  if (const json* umap_obj = find_field(obj, "uniform_map");
      umap_obj != nullptr && !umap_obj->is_null()) {
    auto parsed_umap = parse_uniform_map(*umap_obj);
    if (!parsed_umap) {
      return parsed_umap.error();
    }
    entry.uniform_map = std::move(parsed_umap.value());
  }

  if (entry.empty()) {
    return ErrorCode::invalid_argument;
  }
  return entry;
}

core::Expected<EffectManifest> parse_manifest_impl(std::string_view json_text,
                                                   bool allow_package_shorthand,
                                                   std::vector<std::string>* warnings) {
  const json root =
      json::parse(json_text.begin(), json_text.end(), nullptr, /*allow_exceptions=*/false);
  if (root.is_discarded() || !root.is_object()) {
    return ErrorCode::invalid_argument;
  }

  EffectManifest manifest;

  if (const json* sv = find_field(root, "schema_version"); sv != nullptr) {
    const auto schema_version = read_u32(root, "schema_version");
    if (!schema_version.has_value()) {
      return ErrorCode::invalid_argument;
    }
    if (*schema_version != kSupportedManifestSchemaVersion) {
      return ErrorCode::unsupported_format;
    }
    manifest.schema_version = *schema_version;
  } else if (allow_package_shorthand) {
    manifest.schema_version = kSupportedManifestSchemaVersion;
  } else {
    return ErrorCode::invalid_argument;
  }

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

  // 可选语义元数据：display_name / description / tags / layout / default_duration_ms
  if (const json* dn = find_field(root, "display_name"); dn != nullptr && !dn->is_null()) {
    if (!dn->is_string()) {
      return ErrorCode::invalid_argument;
    }
    manifest.display_name = dn->get<std::string>();
  }

  if (const json* desc = find_field(root, "description"); desc != nullptr && !desc->is_null()) {
    if (!desc->is_string()) {
      return ErrorCode::invalid_argument;
    }
    manifest.description = desc->get<std::string>();
  }

  if (const json* tags_arr = find_field(root, "tags");
      tags_arr != nullptr && !tags_arr->is_null()) {
    if (!tags_arr->is_array()) {
      return ErrorCode::invalid_argument;
    }
    manifest.tags.reserve(tags_arr->size());
    for (const json& item : *tags_arr) {
      if (!item.is_string() || item.get<std::string>().empty()) {
        return ErrorCode::invalid_argument;
      }
      manifest.tags.push_back(item.get<std::string>());
    }
  }

  if (const json* layout_val = find_field(root, "layout");
      layout_val != nullptr && !layout_val->is_null()) {
    if (!layout_val->is_string()) {
      return ErrorCode::invalid_argument;
    }
    const std::string layout_str = layout_val->get<std::string>();
    if (!layout_str.empty() && layout_str != "handle" && layout_str != "ripple") {
      return ErrorCode::invalid_argument;
    }
    manifest.layout = layout_str;
  }
  if (manifest.kind == EffectKind::transition && manifest.layout.empty()) {
    manifest.layout = "handle";
  }

  if (const json* dur_val = find_field(root, "default_duration_ms");
      dur_val != nullptr && !dur_val->is_null()) {
    if (dur_val->is_number_unsigned()) {
      const auto raw = dur_val->get<std::uint64_t>();
      if (raw == 0U ||
          raw > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return ErrorCode::invalid_argument;
      }
      manifest.default_duration_ms = static_cast<std::int64_t>(raw);
    } else if (dur_val->is_number_integer()) {
      const auto raw = dur_val->get<std::int64_t>();
      if (raw <= 0) {
        return ErrorCode::invalid_argument;
      }
      manifest.default_duration_ms = raw;
    } else {
      return ErrorCode::invalid_argument;
    }
  }

  // bounds_padding (可选静态外扩，单边范围 [0.0, 2048.0] 逻辑像素；package.json 额外支持统一数值)
  if (const json* bp_obj = find_field(root, "bounds_padding");
      bp_obj != nullptr && !bp_obj->is_null()) {
    if (allow_package_shorthand && bp_obj->is_number()) {
      const auto n = read_number(*bp_obj);
      if (!n.has_value() || !std::isfinite(*n) || *n < 0.0 || *n > kMaxBoundsPaddingPx) {
        return ErrorCode::invalid_argument;
      }
      manifest.bounds_padding = BoundsPadding{*n, *n, *n, *n};
    } else if (bp_obj->is_object()) {
      for (auto it = bp_obj->begin(); it != bp_obj->end(); ++it) {
        if (it.key() != "top" && it.key() != "right" && it.key() != "bottom" &&
            it.key() != "left") {
          return ErrorCode::invalid_argument;
        }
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
    } else {
      return ErrorCode::invalid_argument;
    }
  }

  // view_box (可选固有设计画框：支持 [w, h] 或 {"width": w, "height": h}，宽高须为正整数)
  if (const json* vb_val = find_field(root, "view_box");
      vb_val != nullptr && !vb_val->is_null()) {
    EffectViewBox vb;
    if (vb_val->is_array()) {
      if (vb_val->size() != 2U) {
        return ErrorCode::invalid_argument;
      }
      const auto w = read_positive_u32_val((*vb_val)[0]);
      const auto h = read_positive_u32_val((*vb_val)[1]);
      if (!w.has_value() || !h.has_value()) {
        return ErrorCode::invalid_argument;
      }
      vb.width = *w;
      vb.height = *h;
    } else if (vb_val->is_object()) {
      for (auto it = vb_val->begin(); it != vb_val->end(); ++it) {
        if (it.key() != "width" && it.key() != "height") {
          return ErrorCode::invalid_argument;
        }
      }
      const json* w_f = find_field(*vb_val, "width");
      const json* h_f = find_field(*vb_val, "height");
      if (w_f == nullptr || h_f == nullptr) {
        return ErrorCode::invalid_argument;
      }
      const auto w = read_positive_u32_val(*w_f);
      const auto h = read_positive_u32_val(*h_f);
      if (!w.has_value() || !h.has_value()) {
        return ErrorCode::invalid_argument;
      }
      vb.width = *w;
      vb.height = *h;
    } else {
      return ErrorCode::invalid_argument;
    }
    manifest.view_box = vb;
  }

  // sizing (可选默认缩放语义："fit_canvas" 或 "native_size")
  if (const json* sz_val = find_field(root, "sizing");
      sz_val != nullptr && !sz_val->is_null()) {
    if (!sz_val->is_string()) {
      return ErrorCode::invalid_argument;
    }
    const std::string sz_str = sz_val->get<std::string>();
    if (sz_str != "fit_canvas" && sz_str != "native_size") {
      return ErrorCode::invalid_argument;
    }
    manifest.sizing = sz_str;
  }

  // outputs (可选多输出端口名数组，省略时默认 {"final"})
  if (const json* out_arr = find_field(root, "outputs");
      out_arr != nullptr && !out_arr->is_null()) {
    if (!out_arr->is_array() || out_arr->empty() || out_arr->size() > kMaxEffectOutputs) {
      return ErrorCode::invalid_argument;
    }
    std::unordered_set<std::string> seen_ports;
    manifest.outputs.clear();
    manifest.outputs.reserve(out_arr->size());
    for (const json& item : *out_arr) {
      if (!item.is_string()) {
        return ErrorCode::invalid_argument;
      }
      const std::string port = item.get<std::string>();
      if (!is_valid_effect_output_port_name(port) || !seen_ports.insert(port).second) {
        return ErrorCode::invalid_argument;
      }
      manifest.outputs.push_back(port);
    }
  }

  // script (Phase 4 可选 Lua 5.4 脚本声明，先于 entry_shader 缺省校验解析以支持纯 Lua CanvasPass 包)
  if (const json* script_obj = find_field(root, "script");
      script_obj != nullptr && !script_obj->is_null()) {
    if (!script_obj->is_object()) {
      return ErrorCode::invalid_argument;
    }
    std::optional<std::string> engine = read_string(*script_obj, "engine");
    if (!engine.has_value() && allow_package_shorthand) {
      engine = std::string("lua54");
    }
    std::optional<std::string> entry = read_string(*script_obj, "entry");
    if (!entry.has_value() && allow_package_shorthand) {
      entry = std::string("scripts/eval.lua");
    }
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

  // shaders (Phase 5 多 Pass 着色器表，先于 entry_shader 解析以支持 entry_shader: "<shader_name>" 引用)
  if (const json* shaders_obj = find_field(root, "shaders");
      shaders_obj != nullptr && !shaders_obj->is_null()) {
    if (!shaders_obj->is_object()) {
      return ErrorCode::invalid_argument;
    }
    for (auto it = shaders_obj->begin(); it != shaders_obj->end(); ++it) {
      if (it.key().empty()) {
        return ErrorCode::invalid_argument;
      }
      const std::string default_glsl = "shaders/" + it.key() + ".frag";
      auto parsed_shader = parse_shader_entry(it.value(), allow_package_shorthand, default_glsl);
      if (!parsed_shader) {
        return parsed_shader.error();
      }
      manifest.shaders.emplace(it.key(), std::move(parsed_shader.value()));
    }
  }

  // entry_shader (单 Pass 入口，或引用 shaders[name] 的命名字符串；有 Lua script 时允许省略)
  if (const json* entry_shader = find_field(root, "entry_shader");
      entry_shader != nullptr && !entry_shader->is_null()) {
    if (entry_shader->is_string()) {
      const std::string ref_or_path = entry_shader->get<std::string>();
      const auto ref_it = manifest.shaders.find(ref_or_path);
      if (ref_it != manifest.shaders.end()) {
        manifest.entry_shader_ref = ref_or_path;
        manifest.entry_shader.vulkan_spv = ref_it->second.vulkan_spv;
        manifest.entry_shader.metal_macos_lib = ref_it->second.metal_macos_lib;
        manifest.entry_shader.metal_ios_lib = ref_it->second.metal_ios_lib;
        manifest.entry_shader.metal_msl = ref_it->second.metal_msl;
        manifest.entry_shader.glsl = ref_it->second.glsl;
        manifest.entry_shader.glsl_source = ref_it->second.glsl_source;
        manifest.entry_shader.entry_point = ref_it->second.entry_point;
      } else if (allow_package_shorthand && is_safe_relative_package_path(ref_or_path)) {
        manifest.entry_shader.glsl = ref_or_path;
      } else {
        return ErrorCode::invalid_argument;
      }
    } else {
      auto parsed_shader =
          parse_shader_entry(*entry_shader, allow_package_shorthand, "shaders/main.frag");
      if (!parsed_shader) {
        return parsed_shader.error();
      }
      manifest.entry_shader = std::move(parsed_shader.value());
    }
  } else if (allow_package_shorthand && manifest.shaders.empty() && !manifest.script.has_value()) {
    manifest.entry_shader.glsl = "shaders/main.frag";
  }

  if (manifest.entry_shader.empty() && manifest.shaders.empty() && !manifest.script.has_value()) {
    return ErrorCode::invalid_argument;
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
      EffectParamDecl decl;
      decl.name = *pname;
      if (const json* pdesc = find_field(item, "description");
          pdesc != nullptr && !pdesc->is_null()) {
        if (!pdesc->is_string()) {
          return ErrorCode::invalid_argument;
        }
        decl.description = pdesc->get<std::string>();
      }

      if (*ptype_str == "json") {
        if (!check_json_depth_limit(*def_val, 32)) {
          return ErrorCode::invalid_argument;
        }
        decl.type = AnimValueType::string;
        decl.is_json = true;
        decl.animatable = false;
        decl.default_value = EvaluatedValue{def_val->dump()};
        if (const json* mn = find_field(item, "min"); mn != nullptr && !mn->is_null()) {
          return ErrorCode::invalid_argument;
        }
        if (const json* mx = find_field(item, "max"); mx != nullptr && !mx->is_null()) {
          return ErrorCode::invalid_argument;
        }
        if (const json* anim = find_field(item, "animatable");
            anim != nullptr && !anim->is_null()) {
          if (!anim->is_boolean() || anim->get<bool>()) {
            return ErrorCode::invalid_argument;
          }
        }
        manifest.params.push_back(std::move(decl));
        continue;
      }

      const auto ptype = core::parse_anim_value_type(*ptype_str);
      if (!ptype.has_value()) {
        return ErrorCode::unsupported_format;
      }
      const auto parsed_default = parse_default_value(*def_val, *ptype);
      if (!parsed_default.has_value()) {
        return ErrorCode::invalid_argument;
      }

      decl.type = *ptype;
      decl.default_value = *parsed_default;

      if (const json* mn = find_field(item, "min"); mn != nullptr && !mn->is_null()) {
        const auto v = read_number(*mn);
        if (!v.has_value()) return ErrorCode::invalid_argument;
        decl.min_value = v;
      }
      if (const json* mx = find_field(item, "max"); mx != nullptr && !mx->is_null()) {
        const auto v = read_number(*mx);
        if (!v.has_value()) return ErrorCode::invalid_argument;
        decl.max_value = v;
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
    manifest.has_explicit_textures = true;
  }

  // uniform_map (可选明文反射期显式 uniform -> param 映射)
  if (const json* umap_obj = find_field(root, "uniform_map");
      umap_obj != nullptr && !umap_obj->is_null()) {
    auto parsed_umap = parse_uniform_map(*umap_obj);
    if (!parsed_umap) {
      return parsed_umap.error();
    }
    manifest.uniform_map = std::move(parsed_umap.value());
  }

  // 若 entry_shader 引用了 shaders[name] 且顶层省略了 uniform_buffer / textures，从目标着色器同步。
  if (!manifest.entry_shader_ref.empty()) {
    const auto ref_it = manifest.shaders.find(manifest.entry_shader_ref);
    if (ref_it != manifest.shaders.end()) {
      if (manifest.uniform_buffer.size_bytes == 0U && ref_it->second.uniform_buffer.has_value()) {
        manifest.uniform_buffer = *ref_it->second.uniform_buffer;
      }
      if (!manifest.has_explicit_textures && ref_it->second.textures.has_value()) {
        manifest.textures = *ref_it->second.textures;
        manifest.has_explicit_textures = true;
      } else if (ref_it->second.textures.has_value() &&
                 *ref_it->second.textures != manifest.textures) {
        manifest.entry_shader.textures = *ref_it->second.textures;
      }
    }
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

std::string_view anim_param_type_manifest_name(AnimValueType type) noexcept {
  switch (type) {
    case AnimValueType::f64:
      return "f64";
    case AnimValueType::i64:
      return "i64";
    case AnimValueType::big_number:
      return "bignumber";
    case AnimValueType::boolean:
      return "bool";
    case AnimValueType::vec2:
      return "vec2";
    case AnimValueType::vec3:
      return "vec3";
    case AnimValueType::vec4:
      return "vec4";
    case AnimValueType::color_rgba:
      return "rgba";
    case AnimValueType::string:
      return "string";
    default:
      return "f64";
  }
  return "f64";
}

ordered_json serialize_evaluated_value_json(const EvaluatedValue& val) {
  if (const auto* d = std::get_if<double>(&val)) return *d;
  if (const auto* i = std::get_if<std::int64_t>(&val)) return *i;
  if (const auto* bn = std::get_if<BigNumber>(&val)) return bn->to_string();
  if (const auto* b = std::get_if<bool>(&val)) return *b;
  if (const auto* v2 = std::get_if<Vec2>(&val)) return ordered_json::array({v2->x, v2->y});
  if (const auto* v3 = std::get_if<Vec3>(&val)) return ordered_json::array({v3->x, v3->y, v3->z});
  if (const auto* v4 = std::get_if<Vec4>(&val)) {
    return ordered_json::array({v4->x, v4->y, v4->z, v4->w});
  }
  if (const auto* c = std::get_if<ColorRGBA>(&val)) {
    return ordered_json::array({c->r, c->g, c->b, c->a});
  }
  if (const auto* s = std::get_if<std::string>(&val)) return *s;
  return 0.0;
}

ordered_json serialize_texture_slots_json(const std::vector<EffectTextureSlot>& slots) {
  ordered_json arr = ordered_json::array();
  for (const EffectTextureSlot& slot : slots) {
    ordered_json item;
    item["binding"] = slot.binding;
    item["name"] = slot.name;
    item["source"] = texture_source_name(slot.source);
    if (slot.source == TextureSource::package_asset) {
      item["path"] = slot.path;
      item["color_mode"] = texture_color_mode_name(slot.color_mode);
    } else if (!slot.path.empty()) {
      item["path"] = slot.path;
    }
    item["filter"] = sampler_filter_name(slot.filter);
    item["address"] = sampler_address_name(slot.address);
    arr.push_back(std::move(item));
  }
  return arr;
}

ordered_json serialize_ubo_json(const UniformBufferLayout& ubo) {
  ordered_json obj;
  obj["binding"] = ubo.binding;
  obj["size_bytes"] = ubo.size_bytes;
  ordered_json fields = ordered_json::array();
  for (const UniformFieldLayout& f : ubo.fields) {
    ordered_json fj;
    fj["name"] = f.name;
    fj["type"] = uniform_field_type_name(f.type);
    fj["offset"] = f.offset;
    fj["size"] = f.size;
    if (f.is_system) {
      fj["system"] = true;
    }
    if (!f.param.empty()) {
      fj["param"] = f.param;
    }
    if (f.color_space != UniformColorSpace::unspecified) {
      fj["color_space"] = uniform_color_space_name(f.color_space);
    }
    fields.push_back(std::move(fj));
  }
  obj["fields"] = std::move(fields);
  return obj;
}

ordered_json serialize_shader_entry_json(const EffectShaderEntry& entry, bool include_ubo) {
  ordered_json obj;
  if (!entry.vulkan_spv.empty()) obj["vulkan_spv"] = entry.vulkan_spv;
  if (!entry.metal_macos_lib.empty()) obj["metal_macos_lib"] = entry.metal_macos_lib;
  if (!entry.metal_ios_lib.empty()) obj["metal_ios_lib"] = entry.metal_ios_lib;
  if (!entry.metal_msl.empty()) obj["metal_msl"] = entry.metal_msl;
  if (!entry.glsl.empty()) obj["glsl"] = entry.glsl;
  if (!entry.glsl_source.empty()) obj["glsl_source"] = entry.glsl_source;
  obj["entry_point"] = entry.entry_point;
  if (entry.textures.has_value()) {
    obj["textures"] = serialize_texture_slots_json(*entry.textures);
  }
  if (include_ubo && entry.uniform_buffer.has_value()) {
    obj["uniform_buffer"] = serialize_ubo_json(*entry.uniform_buffer);
  }
  if (!entry.uniform_map.empty()) {
    ordered_json umap;
    for (const auto& [k, v] : entry.uniform_map) {
      if (v.empty()) {
        umap[k] = nullptr;
      } else {
        umap[k] = v;
      }
    }
    obj["uniform_map"] = std::move(umap);
  }
  return obj;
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

std::string_view effect_kind_name(EffectKind kind) noexcept {
  switch (kind) {
    case EffectKind::transition:
      return "transition";
    case EffectKind::filter:
      return "filter";
    case EffectKind::generator:
      return "generator";
  }
  return "filter";
}

std::string_view texture_source_name(TextureSource src) noexcept {
  switch (src) {
    case TextureSource::input_a:
      return "input_a";
    case TextureSource::input_b:
      return "input_b";
    case TextureSource::package_asset:
      return "package_asset";
    case TextureSource::prev_pass:
      return "prev_pass";
    case TextureSource::builtin:
      return "builtin";
  }
  return "input_a";
}

std::string_view texture_color_mode_name(TextureColorMode mode) noexcept {
  switch (mode) {
    case TextureColorMode::data:
      return "data";
    case TextureColorMode::working_color:
      return "working_color";
  }
  return "data";
}

std::string_view sampler_filter_name(SamplerFilter filter) noexcept {
  switch (filter) {
    case SamplerFilter::linear:
      return "linear";
    case SamplerFilter::nearest:
      return "nearest";
  }
  return "linear";
}

std::string_view sampler_address_name(SamplerAddress addr) noexcept {
  switch (addr) {
    case SamplerAddress::clamp_to_edge:
      return "clamp";
    case SamplerAddress::repeat:
      return "repeat";
    case SamplerAddress::mirrored_repeat:
      return "mirrored_repeat";
  }
  return "clamp";
}

std::string_view uniform_field_type_name(UniformFieldType type) noexcept {
  switch (type) {
    case UniformFieldType::f32:
      return "f32";
    case UniformFieldType::i32:
      return "i32";
    case UniformFieldType::u32:
      return "u32";
    case UniformFieldType::boolean:
      return "bool";
    case UniformFieldType::vec2:
      return "vec2";
    case UniformFieldType::vec3:
      return "vec3";
    case UniformFieldType::vec4:
      return "vec4";
    case UniformFieldType::ivec2:
      return "ivec2";
    case UniformFieldType::ivec3:
      return "ivec3";
    case UniformFieldType::ivec4:
      return "ivec4";
    case UniformFieldType::uvec2:
      return "uvec2";
    case UniformFieldType::uvec3:
      return "uvec3";
    case UniformFieldType::uvec4:
      return "uvec4";
    case UniformFieldType::mat2:
      return "mat2";
    case UniformFieldType::mat3:
      return "mat3";
    case UniformFieldType::mat4:
      return "mat4";
  }
  return "f32";
}

std::string_view uniform_color_space_name(UniformColorSpace cs) noexcept {
  switch (cs) {
    case UniformColorSpace::linear:
      return "linear";
    case UniformColorSpace::srgb:
      return "srgb";
    case UniformColorSpace::unspecified:
      return "";
  }
  return "";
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
    const std::string_view seg(path.data() + pos, end - pos);
    if (seg.empty() || seg == "." || seg == "..") {
      return false;
    }
    pos = (slash == std::string_view::npos) ? path.size() : (slash + 1U);
  }
  return true;
}

bool is_valid_effect_output_port_name(std::string_view name) noexcept {
  if (name.empty()) {
    return false;
  }
  if (name.starts_with("rt_") || name.starts_with("builtin:")) {
    return false;
  }
  if (name == "input_a" || name == "input_b") {
    return false;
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
  return parse_manifest_impl(json_text, /*allow_package_shorthand=*/false, warnings);
}

core::Expected<EffectManifest> parse_effect_package_json(std::string_view json_text,
                                                         std::vector<std::string>* warnings) {
  return parse_manifest_impl(json_text, /*allow_package_shorthand=*/true, warnings);
}

core::Expected<EffectManifest> load_effect_manifest_only(const std::filesystem::path& path,
                                                         std::vector<std::string>* warnings) {
  constexpr std::uint64_t kMaxManifestBytes = 4ULL * 1024ULL * 1024ULL;
  constexpr std::uint64_t kMaxZipBytes = 128ULL * 1024ULL * 1024ULL;

  std::error_code ec;
  if (std::filesystem::is_directory(path, ec) && !ec) {
    bool is_pkg_json = false;
    std::filesystem::path manifest_path = path / "manifest.json";
    if (!std::filesystem::is_regular_file(manifest_path, ec) || ec) {
      ec.clear();
      manifest_path = path / "package.json";
      if (!std::filesystem::is_regular_file(manifest_path, ec) || ec) {
        return ErrorCode::container_open_failed;
      }
      is_pkg_json = true;
    }
    const auto sz = std::filesystem::file_size(manifest_path, ec);
    if (ec || sz > kMaxManifestBytes) {
      return ErrorCode::container_read_failed;
    }
    std::ifstream ifs(manifest_path, std::ios::binary);
    if (!ifs.is_open()) {
      return ErrorCode::container_open_failed;
    }
    std::string text(static_cast<std::size_t>(sz), '\0');
    if (sz > 0U) {
      ifs.read(text.data(), static_cast<std::streamsize>(sz));
      if (!ifs || static_cast<std::uint64_t>(ifs.gcount()) != sz) {
        return ErrorCode::container_read_failed;
      }
    }
    return is_pkg_json ? parse_effect_package_json(text, warnings)
                       : parse_effect_manifest(text, warnings);
  }

  ec.clear();
  if (!std::filesystem::is_regular_file(path, ec) || ec) {
    return ErrorCode::container_open_failed;
  }
  const auto zip_size = std::filesystem::file_size(path, ec);
  if (ec || zip_size == 0U || zip_size > kMaxZipBytes) {
    return ErrorCode::container_read_failed;
  }
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    return ErrorCode::container_open_failed;
  }
  std::vector<char> zip_buf(static_cast<std::size_t>(zip_size));
  ifs.read(zip_buf.data(), static_cast<std::streamsize>(zip_size));
  if (!ifs || static_cast<std::uint64_t>(ifs.gcount()) != zip_size) {
    return ErrorCode::container_read_failed;
  }

  mz_zip_archive archive{};
  if (mz_zip_reader_init_mem(&archive, zip_buf.data(), zip_buf.size(), 0) == 0) {
    return ErrorCode::container_open_failed;
  }

  bool is_pkg_json = false;
  int file_idx = mz_zip_reader_locate_file(&archive, "manifest.json", nullptr, 0);
  if (file_idx < 0) {
    file_idx = mz_zip_reader_locate_file(&archive, "package.json", nullptr, 0);
    is_pkg_json = true;
  }
  if (file_idx < 0) {
    mz_zip_reader_end(&archive);
    return ErrorCode::container_open_failed;
  }

  std::size_t uncomp_size = 0;
  void* extracted = mz_zip_reader_extract_to_heap(&archive, static_cast<mz_uint>(file_idx),
                                                  &uncomp_size, 0);
  mz_zip_reader_end(&archive);
  if (extracted == nullptr) {
    return ErrorCode::container_read_failed;
  }
  if (uncomp_size > kMaxManifestBytes) {
    mz_free(extracted);
    return ErrorCode::container_read_failed;
  }
  std::string text(static_cast<const char*>(extracted), uncomp_size);
  mz_free(extracted);

  return is_pkg_json ? parse_effect_package_json(text, warnings)
                     : parse_effect_manifest(text, warnings);
}

std::string serialize_effect_manifest_json(const EffectManifest& manifest,
                                           bool include_uniform_buffer) {
  ordered_json root;
  root["schema_version"] = manifest.schema_version;
  root["id"] = manifest.id;
  root["version"] = manifest.version.empty() ? std::string("1.0.0") : manifest.version;
  root["kind"] = effect_kind_name(manifest.kind);

  if (!manifest.display_name.empty()) {
    root["display_name"] = manifest.display_name;
  }
  if (!manifest.description.empty()) {
    root["description"] = manifest.description;
  }
  if (!manifest.tags.empty()) {
    root["tags"] = manifest.tags;
  }
  if (manifest.kind == EffectKind::transition) {
    root["layout"] = manifest.layout.empty() ? std::string("handle") : manifest.layout;
  } else if (!manifest.layout.empty()) {
    root["layout"] = manifest.layout;
  }
  if (manifest.default_duration_ms.has_value() && *manifest.default_duration_ms > 0) {
    root["default_duration_ms"] = *manifest.default_duration_ms;
  }

  if (!manifest.bounds_padding.is_zero()) {
    ordered_json bp;
    bp["top"] = manifest.bounds_padding.top;
    bp["right"] = manifest.bounds_padding.right;
    bp["bottom"] = manifest.bounds_padding.bottom;
    bp["left"] = manifest.bounds_padding.left;
    root["bounds_padding"] = std::move(bp);
  }

  if (manifest.view_box.has_value() && manifest.view_box->valid()) {
    root["view_box"] =
        ordered_json::array({manifest.view_box->width, manifest.view_box->height});
  }

  if (manifest.sizing.has_value() && !manifest.sizing->empty()) {
    root["sizing"] = *manifest.sizing;
  }

  if (!manifest.outputs.empty() &&
      !(manifest.outputs.size() == 1U && manifest.outputs[0] == "final")) {
    ordered_json out_arr = ordered_json::array();
    for (const std::string& port : manifest.outputs) {
      out_arr.push_back(port);
    }
    root["outputs"] = std::move(out_arr);
  }

  if (!manifest.entry_shader_ref.empty()) {
    root["entry_shader"] = manifest.entry_shader_ref;
  } else if (!manifest.entry_shader.empty()) {
    root["entry_shader"] = serialize_shader_entry_json(manifest.entry_shader, include_uniform_buffer);
  }

  if (!manifest.shaders.empty()) {
    std::map<std::string, const EffectShaderEntry*> sorted_shaders;
    for (const auto& [k, v] : manifest.shaders) {
      sorted_shaders.emplace(k, &v);
    }
    ordered_json shaders_obj;
    for (const auto& [k, entry_ptr] : sorted_shaders) {
      shaders_obj[k] = serialize_shader_entry_json(*entry_ptr, include_uniform_buffer);
    }
    root["shaders"] = std::move(shaders_obj);
  }

  if (manifest.script.has_value()) {
    ordered_json sc;
    sc["engine"] = manifest.script->engine;
    sc["entry"] = manifest.script->entry;
    sc["function"] = manifest.script->function;
    root["script"] = std::move(sc);
  }

  ordered_json params_arr = ordered_json::array();
  for (const EffectParamDecl& p : manifest.params) {
    ordered_json pj;
    pj["name"] = p.name;
    if (p.is_json) {
      pj["type"] = "json";
      if (const auto* raw_json = std::get_if<std::string>(&p.default_value)) {
        ordered_json parsed_def = ordered_json::parse(
            raw_json->begin(), raw_json->end(), nullptr, /*allow_exceptions=*/false);
        pj["default"] = parsed_def.is_discarded() ? ordered_json::object() : std::move(parsed_def);
      } else {
        pj["default"] = ordered_json::object();
      }
      pj["animatable"] = false;
    } else {
      pj["type"] = anim_param_type_manifest_name(p.type);
      pj["default"] = serialize_evaluated_value_json(p.default_value);
      if (p.min_value.has_value()) pj["min"] = *p.min_value;
      if (p.max_value.has_value()) pj["max"] = *p.max_value;
      pj["animatable"] = p.animatable;
    }
    if (!p.description.empty()) {
      pj["description"] = p.description;
    }
    params_arr.push_back(std::move(pj));
  }
  root["params"] = std::move(params_arr);

  if (manifest.has_explicit_textures || !manifest.textures.empty()) {
    root["textures"] = serialize_texture_slots_json(manifest.textures);
  }

  if (include_uniform_buffer &&
      (manifest.uniform_buffer.size_bytes > 0U || !manifest.entry_shader.empty())) {
    root["uniform_buffer"] = serialize_ubo_json(manifest.uniform_buffer);
  }

  if (!manifest.uniform_map.empty()) {
    ordered_json umap;
    for (const auto& [k, v] : manifest.uniform_map) {
      if (v.empty()) {
        umap[k] = nullptr;
      } else {
        umap[k] = v;
      }
    }
    root["uniform_map"] = std::move(umap);
  }

  return root.dump(2) + "\n";
}

}  // namespace yacut::effect
