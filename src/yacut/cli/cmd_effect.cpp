// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "cli_internal.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#if !defined(TARGET_OS_IPHONE) || !TARGET_OS_IPHONE
#include <mach-o/dyld.h>
#endif
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <unistd.h>
#endif

#include "yacut/effect/effect_manifest.hpp"
#include "yacut/effect/effect_package.hpp"
#include "yacut/effect/lua_effect_evaluator.hpp"
#include "yacut/effect/shader_compiler.hpp"

namespace yacut::cli {
namespace {

using effect::CompiledGlslShader;
using effect::EffectKind;
using effect::EffectManifest;
using effect::EffectPackage;
using effect::EffectPackMode;
using effect::EffectParamDecl;
using effect::EffectTextureSlot;
using effect::LuaEffectParamEvaluator;
using effect::ShaderCompileDiagnostic;
using effect::ShaderCompileRequest;
using effect::SystemUniforms;
using effect::UniformBufferLayout;
using effect::UniformFieldLayout;

std::string_view anim_param_type_name(core::AnimValueType type) noexcept {
  switch (type) {
    case core::AnimValueType::f64:
      return "f64";
    case core::AnimValueType::i64:
      return "i64";
    case core::AnimValueType::big_number:
      return "bignumber";
    case core::AnimValueType::boolean:
      return "bool";
    case core::AnimValueType::vec2:
      return "vec2";
    case core::AnimValueType::vec3:
      return "vec3";
    case core::AnimValueType::vec4:
      return "vec4";
    case core::AnimValueType::color_rgba:
      return "rgba";
    case core::AnimValueType::string:
      return "string";
  }
  return "f64";
}

json serialize_evaluated_value_json(const core::EvaluatedValue& val) {
  if (const auto* d = std::get_if<double>(&val)) return *d;
  if (const auto* i = std::get_if<std::int64_t>(&val)) return *i;
  if (const auto* bn = std::get_if<core::BigNumber>(&val)) return bn->to_string();
  if (const auto* b = std::get_if<bool>(&val)) return *b;
  if (const auto* v2 = std::get_if<core::Vec2>(&val)) return json::array({v2->x, v2->y});
  if (const auto* v3 = std::get_if<core::Vec3>(&val)) return json::array({v3->x, v3->y, v3->z});
  if (const auto* v4 = std::get_if<core::Vec4>(&val)) {
    return json::array({v4->x, v4->y, v4->z, v4->w});
  }
  if (const auto* c = std::get_if<core::ColorRGBA>(&val)) {
    return json::array({c->r, c->g, c->b, c->a});
  }
  if (const auto* s = std::get_if<std::string>(&val)) return *s;
  return 0.0;
}

json serialize_manifest_params_json(const std::vector<EffectParamDecl>& params) {
  json arr = json::array();
  for (const EffectParamDecl& p : params) {
    json item;
    item["name"] = p.name;
    if (p.is_json) {
      item["type"] = "json";
      if (const auto* raw_json = std::get_if<std::string>(&p.default_value)) {
        json parsed = json::parse(raw_json->begin(), raw_json->end(), nullptr,
                                  /*allow_exceptions=*/false);
        item["default"] = parsed.is_discarded() ? json::object() : std::move(parsed);
      } else {
        item["default"] = json::object();
      }
    } else {
      item["type"] = anim_param_type_name(p.type);
      item["default"] = serialize_evaluated_value_json(p.default_value);
      if (p.min_value.has_value()) {
        item["min"] = *p.min_value;
      }
      if (p.max_value.has_value()) {
        item["max"] = *p.max_value;
      }
    }
    item["description"] = p.description;
    arr.push_back(std::move(item));
  }
  return arr;
}

std::filesystem::path current_executable_dir() {
#if defined(__APPLE__) && (!defined(TARGET_OS_IPHONE) || !TARGET_OS_IPHONE)
  std::uint32_t size = 0;
  _NSGetExecutablePath(nullptr, &size);
  if (size > 0U) {
    std::string buf(size, '\0');
    if (_NSGetExecutablePath(buf.data(), &size) == 0) {
      std::error_code ec;
      const auto resolved = std::filesystem::weakly_canonical(std::filesystem::path(buf.c_str()), ec);
      return (ec ? std::filesystem::path(buf.c_str()) : resolved).parent_path();
    }
  }
#elif defined(_WIN32)
  std::wstring buf(MAX_PATH, L'\0');
  for (;;) {
    const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (len == 0U) {
      break;
    }
    if (len < buf.size()) {
      buf.resize(len);
      return std::filesystem::path(buf).parent_path();
    }
    if (buf.size() >= 32768U) {
      break;
    }
    buf.resize(buf.size() * 2U);
  }
#elif defined(__linux__)
  std::error_code ec;
  const auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
  if (!ec && !exe.empty()) {
    return exe.parent_path();
  }
#endif
  return {};
}

bool is_bare_effect_dir(const std::filesystem::path& p) {
  std::error_code ec;
  if (!std::filesystem::is_directory(p, ec) || ec) {
    return false;
  }
  if (std::filesystem::is_regular_file(p / "manifest.json", ec) && !ec) {
    return true;
  }
  ec.clear();
  return std::filesystem::is_regular_file(p / "package.json", ec) && !ec;
}

bool has_discoverable_effects(const std::filesystem::path& dir, int depth = 0) {
  if (depth > 2) {
    return false;
  }
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec) || ec) {
    return false;
  }
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    if (ec) {
      break;
    }
    const std::string fname = utf8_from_path(entry.path().filename());
    if (fname.empty() || fname.front() == '.') {
      continue;
    }
    std::error_code st_ec;
    if (entry.is_regular_file(st_ec) && !st_ec) {
      if (file_extension_lower(fname) == ".yafx") {
        return true;
      }
    } else if (entry.is_directory(st_ec) && !st_ec) {
      if (is_bare_effect_dir(entry.path()) || has_discoverable_effects(entry.path(), depth + 1)) {
        return true;
      }
    }
  }
  return false;
}

std::filesystem::path discover_bundled_effects_dir(const std::string& working_dir) {
  if (const char* env_dir = std::getenv("YACUT_EFFECTS_DIR");
      env_dir != nullptr && *env_dir != '\0') {
    const std::filesystem::path p = path_from_utf8(env_dir);
    if (has_discoverable_effects(p)) {
      std::error_code ec;
      const auto norm = std::filesystem::weakly_canonical(p, ec);
      return ec ? p.lexically_normal() : norm;
    }
  }

  std::vector<std::filesystem::path> anchors;
  if (const auto exe_dir = current_executable_dir(); !exe_dir.empty()) {
    anchors.push_back(exe_dir);
  }
  if (!working_dir.empty()) {
    anchors.push_back(path_from_utf8(working_dir));
  }

  auto normalize_if_valid = [](const std::filesystem::path& cand) -> std::filesystem::path {
    if (!has_discoverable_effects(cand)) {
      return {};
    }
    std::error_code ec;
    const auto norm = std::filesystem::weakly_canonical(cand, ec);
    return ec ? cand.lexically_normal() : norm;
  };

  for (const std::filesystem::path& anchor : anchors) {
    const std::array<std::filesystem::path, 4> direct = {
        anchor / ".." / "share" / "yacut" / "effects",
        anchor / "share" / "yacut" / "effects",
        anchor / ".." / "Resources" / "effects",
        anchor / "effects",
    };
    for (const auto& cand : direct) {
      if (auto found = normalize_if_valid(cand); !found.empty()) {
        return found;
      }
    }
    std::filesystem::path anc = anchor;
    for (int depth = 0; depth < 6 && !anc.empty(); ++depth) {
      for (const char* sub : {"share/yacut/effects", "assets/effects"}) {
        if (auto found = normalize_if_valid(anc / sub); !found.empty()) {
          return found;
        }
      }
      const std::filesystem::path parent = anc.parent_path();
      if (parent == anc) {
        break;
      }
      anc = parent;
    }
  }
  return {};
}

void collect_effect_entries(const std::filesystem::path& dir,
                            std::vector<std::filesystem::path>& out, int depth = 0) {
  if (depth > 4) {
    return;
  }
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec) || ec) {
    return;
  }
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    if (ec) {
      break;
    }
    const std::string fname = utf8_from_path(entry.path().filename());
    if (fname.empty() || fname.front() == '.') {
      continue;
    }
    std::error_code st_ec;
    if (entry.is_regular_file(st_ec) && !st_ec) {
      if (file_extension_lower(fname) == ".yafx") {
        out.push_back(entry.path());
      }
    } else if (entry.is_directory(st_ec) && !st_ec) {
      if (is_bare_effect_dir(entry.path())) {
        out.push_back(entry.path());
      } else {
        collect_effect_entries(entry.path(), out, depth + 1);
      }
    }
  }
}

json serialize_shader_diagnostics_json(const std::vector<ShaderCompileDiagnostic>& diagnostics) {
  json arr = json::array();
  for (const ShaderCompileDiagnostic& d : diagnostics) {
    arr.push_back({
        {"shader", d.shader_name},
        {"line", d.line},
        {"column", d.column},
        {"message", d.message},
    });
  }
  return arr;
}

json serialize_ubo_layout_json(const UniformBufferLayout& ubo) {
  json fields = json::array();
  for (const UniformFieldLayout& f : ubo.fields) {
    json item = {
        {"name", f.name},
        {"type", effect::uniform_field_type_name(f.type)},
        {"offset", f.offset},
        {"size", f.size},
        {"system", f.is_system},
    };
    if (!f.param.empty()) {
      item["param"] = f.param;
    }
    fields.push_back(std::move(item));
  }
  return {
      {"binding", ubo.binding},
      {"size_bytes", ubo.size_bytes},
      {"fields", std::move(fields)},
  };
}

json serialize_textures_json(const std::vector<EffectTextureSlot>& slots) {
  json arr = json::array();
  for (const EffectTextureSlot& s : slots) {
    json item = {
        {"binding", s.binding},
        {"name", s.name},
        {"source", effect::texture_source_name(s.source)},
        {"filter", effect::sampler_filter_name(s.filter)},
        {"address", effect::sampler_address_name(s.address)},
    };
    if (!s.path.empty()) {
      item["path"] = s.path;
    }
    if (s.source == effect::TextureSource::package_asset) {
      item["color_mode"] = effect::texture_color_mode_name(s.color_mode);
    }
    arr.push_back(std::move(item));
  }
  return arr;
}

void format_pass_summary_text(std::ostringstream& out, std::string_view pass_name,
                              std::string_view entry_point, std::size_t spv_bytes,
                              std::size_t msl_bytes, const UniformBufferLayout& ubo,
                              const std::vector<EffectTextureSlot>& textures) {
  out << "  Pass [" << pass_name << "] (entry=" << entry_point << ", spv=" << spv_bytes
      << " B, msl=" << msl_bytes << " B)\n";
  out << "    UBO (binding=" << ubo.binding << ", size_bytes=" << ubo.size_bytes << "):\n";
  if (ubo.fields.empty()) {
    out << "      (none)\n";
  } else {
    for (const UniformFieldLayout& f : ubo.fields) {
      out << "      [" << f.offset << ".." << (f.offset + f.size) << ") " << f.name << " : "
          << effect::uniform_field_type_name(f.type);
      if (f.is_system) {
        out << " [system]";
      } else if (!f.param.empty()) {
        out << " [param=" << f.param << "]";
      }
      out << "\n";
    }
  }
  out << "    Textures (" << textures.size() << "):\n";
  if (textures.empty()) {
    out << "      (none)\n";
  } else {
    for (const EffectTextureSlot& t : textures) {
      out << "      binding=" << t.binding << " " << t.name
          << " (source=" << effect::texture_source_name(t.source);
      if (!t.path.empty()) {
        out << ", path=" << t.path;
      }
      out << ", filter=" << effect::sampler_filter_name(t.filter)
          << ", address=" << effect::sampler_address_name(t.address) << ")\n";
    }
  }
}

int parse_lua_line_from_message(std::string_view err_msg) {
  const std::size_t c1 = err_msg.find(':');
  if (c1 == std::string_view::npos) {
    return 0;
  }
  const std::size_t c2 = err_msg.find(':', c1 + 1U);
  if (c2 == std::string_view::npos || c2 <= c1 + 1U) {
    return 0;
  }
  const auto parsed = parse_integer<int>(err_msg.substr(c1 + 1U, c2 - c1 - 1U));
  return (parsed.has_value() && *parsed >= 0) ? *parsed : 0;
}

ExitCode emit_effect_diagnostics_error(CliContext& ctx, bool json_mode, std::string_view command,
                                       core::ErrorCode code,
                                       const std::vector<ShaderCompileDiagnostic>& diagnostics,
                                       std::string_view fallback_msg) {
  std::string summary;
  if (!diagnostics.empty()) {
    const ShaderCompileDiagnostic& d = diagnostics.front();
    summary = d.shader_name;
    if (d.line > 0) {
      summary += ":" + std::to_string(d.line);
      if (d.column > 0) {
        summary += ":" + std::to_string(d.column);
      }
    }
    summary += ": " + d.message;
  } else if (!fallback_msg.empty()) {
    summary = std::string(fallback_msg);
  } else {
    summary = std::string(core::error_message(code));
  }

  if (!json_mode && diagnostics.size() > 1U) {
    std::ostringstream extra;
    for (std::size_t i = 1U; i < diagnostics.size(); ++i) {
      const ShaderCompileDiagnostic& d = diagnostics[i];
      extra << "  " << d.shader_name;
      if (d.line > 0) {
        extra << ":" << d.line;
        if (d.column > 0) {
          extra << ":" << d.column;
        }
      }
      extra << ": " << d.message << "\n";
    }
    ctx.write_stderr(extra.str());
  }

  return ctx.emit_error(
      json_mode, command, error_code_slug(code), summary, ExitCode::validation_error,
      json{{"diagnostics", serialize_shader_diagnostics_json(diagnostics)}});
}

bool is_standalone_glsl_file(const std::filesystem::path& p, std::string_view raw_path) {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(p, ec) || ec) {
    return false;
  }
  const std::string ext = file_extension_lower(raw_path);
  return ext == ".frag" || ext == ".glsl" || ext == ".fs";
}

ExitCode cmd_effect_check(CliContext& ctx, const std::vector<std::string>& args) {
  const bool json_any = ctx.effective_json(args);
  bool json_mode = ctx.default_json();
  std::string raw_target_path;

  for (std::size_t i = 2U; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      ctx.write_stdout(
          "Usage: yacut effect check <path.yafx|package_dir|shader.frag> [--json]\n");
      return ExitCode::ok;
    } else if (!arg.empty() && arg[0] == '-') {
      return ctx.emit_error(json_any, "effect check", "invalid_argument",
                            "unknown option: " + arg, ExitCode::usage_error);
    } else if (raw_target_path.empty()) {
      raw_target_path = arg;
    } else {
      return ctx.emit_error(json_any, "effect check", "invalid_argument",
                            "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }

  if (raw_target_path.empty()) {
    return ctx.emit_error(json_mode, "effect check", "missing_argument",
                          "missing required <path> argument", ExitCode::usage_error);
  }

  std::string path_err_code;
  std::string path_err_msg;
  const auto resolved_target = ctx.resolve_path(raw_target_path, path_err_code, path_err_msg);
  if (!resolved_target.has_value()) {
    return ctx.emit_error(json_mode, "effect check", path_err_code, path_err_msg,
                          ExitCode::usage_error);
  }
  const std::string& target_utf8 = *resolved_target;
  const std::filesystem::path target_fs = path_from_utf8(target_utf8);

  if (ctx.is_cancelled()) {
    return ctx.emit_cancelled(json_mode, "effect check");
  }

  std::error_code ec;
  if (!std::filesystem::exists(target_fs, ec) || ec) {
    return ctx.emit_error(json_mode, "effect check", "container_open_failed",
                          "target path not found: " + target_utf8, ExitCode::runtime_error);
  }

  // Case 1: Standalone .frag / .glsl file check
  if (is_standalone_glsl_file(target_fs, target_utf8)) {
    std::string read_err;
    const auto glsl_text = read_text_file(target_utf8, read_err);
    if (!glsl_text.has_value()) {
      return ctx.emit_error(json_mode, "effect check", "container_read_failed", read_err,
                            ExitCode::runtime_error);
    }

    const std::string shader_filename = utf8_from_path(target_fs.filename());
    const EffectKind inferred_kind =
        (glsl_text->find("u_tex_b") != std::string::npos) ? EffectKind::transition
                                                          : EffectKind::filter;

    ShaderCompileRequest req;
    req.glsl_source = *glsl_text;
    req.shader_name = shader_filename;
    req.entry_point = "frag_main";
    req.effect_kind = inferred_kind;
    req.standalone_shader_check = true;

    std::vector<ShaderCompileDiagnostic> diagnostics;
    const auto compiled = effect::compile_glsl_shader(req, &diagnostics);
    if (!compiled) {
      return emit_effect_diagnostics_error(ctx, json_mode, "effect check", compiled.error(),
                                           diagnostics, "GLSL shader compilation failed");
    }

    const CompiledGlslShader& c = compiled.value();
    const std::string stem_id = utf8_from_path(target_fs.stem());
    const std::string_view syntax_name =
        (c.syntax == effect::GlslSourceSyntax::body_only) ? "body_only" : "full_glsl_450";

    if (json_mode) {
      json passes = json::array();
      passes.push_back({
          {"shader", shader_filename},
          {"syntax", syntax_name},
          {"entry_point", c.entry_point},
          {"spirv_bytes", c.vulkan_spv.size()},
          {"msl_bytes", c.metal_msl.size()},
          {"uniform_buffer", serialize_ubo_layout_json(c.uniform_buffer)},
          {"textures", serialize_textures_json(c.textures)},
      });
      ctx.emit_json_ok("effect check",
                       {
                           {"path", target_utf8},
                           {"target_type", "shader"},
                           {"id", stem_id},
                           {"kind", effect::effect_kind_name(inferred_kind)},
                           {"has_script", false},
                           {"passes", std::move(passes)},
                           {"diagnostics", json::array()},
                       });
      return ExitCode::ok;
    }

    std::ostringstream out;
    out << "Effect Shader OK: " << target_utf8 << " (" << syntax_name
        << ", kind=" << effect::effect_kind_name(inferred_kind) << ")\n";
    format_pass_summary_text(out, shader_filename, c.entry_point, c.vulkan_spv.size(),
                             c.metal_msl.size(), c.uniform_buffer, c.textures);
    ctx.write_stdout(out.str());
    return ExitCode::ok;
  }

  // Case 2: .yafx archive or bare source/precompiled package directory
  std::vector<ShaderCompileDiagnostic> diagnostics;
  const auto loaded = effect::load_effect_package(target_fs, &diagnostics);
  if (!loaded) {
    return emit_effect_diagnostics_error(ctx, json_mode, "effect check", loaded.error(),
                                         diagnostics, "failed to load or compile effect package");
  }

  const EffectPackage& pkg = loaded.value();
  const EffectManifest& m = pkg.manifest;

  // Lua 5.4 syntax & evaluation preflight
  if (m.script.has_value()) {
    LuaEffectParamEvaluator lua_eval;
    const SystemUniforms probe_sys{
        .progress = 0.5F,
        .duration_sec = 1.0F,
        .width = 1920.0F,
        .height = 1080.0F,
    };
    const auto eval_res =
        lua_eval.evaluate(pkg, probe_sys, effect::EvaluatedArgs{}, /*working_color_is_linear=*/true);
    if (!eval_res) {
      const std::string lua_err = lua_eval.last_error_message();
      diagnostics.push_back(ShaderCompileDiagnostic{
          .shader_name = m.script->entry,
          .line = parse_lua_line_from_message(lua_err),
          .column = 0,
          .message = lua_err,
      });
      return emit_effect_diagnostics_error(ctx, json_mode, "effect check", eval_res.error(),
                                           diagnostics, lua_err);
    }
  }

  json passes_json = json::array();
  std::ostringstream text_out;
  text_out << "Effect Package OK: " << m.id << " v" << m.version
           << " (kind=" << effect::effect_kind_name(m.kind) << ", sha256=" << pkg.sha256 << ")\n";
  if (m.script.has_value()) {
    text_out << "  Script: " << m.script->entry << " (engine=" << m.script->engine
             << ", fn=" << m.script->function << ")\n";
  }

  if (m.shaders.empty() && !m.entry_shader.empty()) {
    const auto& ubo = m.shader_uniform_buffer("");
    const auto& tex = m.shader_textures("");
    passes_json.push_back({
        {"shader", "entry_shader"},
        {"entry_point", pkg.entry_shader.entry_point},
        {"spirv_bytes", pkg.entry_shader.vulkan_spv.size()},
        {"msl_bytes", pkg.entry_shader.metal_msl.size()},
        {"uniform_buffer", serialize_ubo_layout_json(ubo)},
        {"textures", serialize_textures_json(tex)},
    });
    format_pass_summary_text(text_out, "entry_shader", pkg.entry_shader.entry_point,
                             pkg.entry_shader.vulkan_spv.size(), pkg.entry_shader.metal_msl.size(),
                             ubo, tex);
  } else {
    if (!m.entry_shader.empty() && m.entry_shader_ref.empty()) {
      const auto& ubo = m.shader_uniform_buffer("");
      const auto& tex = m.shader_textures("");
      passes_json.push_back({
          {"shader", "entry_shader"},
          {"entry_point", pkg.entry_shader.entry_point},
          {"spirv_bytes", pkg.entry_shader.vulkan_spv.size()},
          {"msl_bytes", pkg.entry_shader.metal_msl.size()},
          {"uniform_buffer", serialize_ubo_layout_json(ubo)},
          {"textures", serialize_textures_json(tex)},
      });
      format_pass_summary_text(text_out, "entry_shader", pkg.entry_shader.entry_point,
                               pkg.entry_shader.vulkan_spv.size(),
                               pkg.entry_shader.metal_msl.size(), ubo, tex);
    }

    std::vector<std::string> sorted_names;
    sorted_names.reserve(m.shaders.size());
    for (const auto& [sname, _] : m.shaders) {
      sorted_names.push_back(sname);
    }
    std::sort(sorted_names.begin(), sorted_names.end());

    for (const std::string& sname : sorted_names) {
      const auto& sart = pkg.shaders.at(sname);
      const auto& ubo = m.shader_uniform_buffer(sname);
      const auto& tex = m.shader_textures(sname);
      passes_json.push_back({
          {"shader", sname},
          {"entry_point", sart.entry_point},
          {"spirv_bytes", sart.vulkan_spv.size()},
          {"msl_bytes", sart.metal_msl.size()},
          {"uniform_buffer", serialize_ubo_layout_json(ubo)},
          {"textures", serialize_textures_json(tex)},
      });
      format_pass_summary_text(text_out, sname, sart.entry_point, sart.vulkan_spv.size(),
                               sart.metal_msl.size(), ubo, tex);
    }
  }

  if (json_mode) {
    ctx.emit_json_ok("effect check",
                     {
                         {"path", target_utf8},
                         {"target_type", "package"},
                         {"id", m.id},
                         {"version", m.version},
                         {"kind", effect::effect_kind_name(m.kind)},
                         {"sha256", pkg.sha256},
                         {"has_script", m.script.has_value()},
                         {"outputs", m.outputs},
                         {"params", serialize_manifest_params_json(m.params)},
                         {"param_count", m.params.size()},
                         {"asset_count", pkg.assets.size()},
                         {"passes", std::move(passes_json)},
                         {"warnings", pkg.warnings},
                         {"diagnostics", json::array()},
                     });
    return ExitCode::ok;
  }

  ctx.write_stdout(text_out.str());
  return ExitCode::ok;
}

ExitCode cmd_effect_pack(CliContext& ctx, const std::vector<std::string>& args) {
  const bool json_any = ctx.effective_json(args);
  bool json_mode = ctx.default_json();
  std::string raw_src_dir;
  std::string raw_output_path;
  std::string mode_str = "precompiled";
  EffectPackMode pack_mode = EffectPackMode::precompiled;

  for (std::size_t i = 2U; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      ctx.write_stdout(
          "Usage: yacut effect pack <src_dir> -o <out.yafx> [--mode precompiled|source] [--json]\n");
      return ExitCode::ok;
    } else if ((arg == "-o" || arg == "--output") && i + 1U < args.size()) {
      raw_output_path = args[++i];
    } else if (arg == "--mode" && i + 1U < args.size()) {
      mode_str = to_lower_ascii(args[++i]);
      if (mode_str == "precompiled") {
        pack_mode = EffectPackMode::precompiled;
      } else if (mode_str == "source") {
        pack_mode = EffectPackMode::source;
      } else {
        return ctx.emit_error(json_any, "effect pack", "invalid_argument",
                              "invalid --mode '" + mode_str + "' (expected precompiled or source)",
                              ExitCode::usage_error);
      }
    } else if (!arg.empty() && arg[0] == '-') {
      return ctx.emit_error(json_any, "effect pack", "invalid_argument",
                            "unknown or incomplete option: " + arg, ExitCode::usage_error);
    } else if (raw_src_dir.empty()) {
      raw_src_dir = arg;
    } else {
      return ctx.emit_error(json_any, "effect pack", "invalid_argument",
                            "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }

  if (raw_src_dir.empty()) {
    return ctx.emit_error(json_mode, "effect pack", "missing_argument",
                          "missing required <src_dir> argument", ExitCode::usage_error);
  }
  if (raw_output_path.empty()) {
    return ctx.emit_error(json_mode, "effect pack", "missing_argument",
                          "missing required -o <out.yafx> option", ExitCode::usage_error);
  }

  std::string path_err_code;
  std::string path_err_msg;
  const auto resolved_src = ctx.resolve_path(raw_src_dir, path_err_code, path_err_msg);
  if (!resolved_src.has_value()) {
    return ctx.emit_error(json_mode, "effect pack", path_err_code, path_err_msg,
                          ExitCode::usage_error);
  }
  const auto resolved_out = ctx.resolve_path(raw_output_path, path_err_code, path_err_msg);
  if (!resolved_out.has_value()) {
    return ctx.emit_error(json_mode, "effect pack", path_err_code, path_err_msg,
                          ExitCode::usage_error);
  }

  if (ctx.is_cancelled()) {
    return ctx.emit_cancelled(json_mode, "effect pack");
  }

  const std::filesystem::path src_fs = path_from_utf8(*resolved_src);
  const std::filesystem::path out_fs = path_from_utf8(*resolved_out);

  std::vector<ShaderCompileDiagnostic> diagnostics;
  const auto zip_bytes = effect::pack_effect_package_to_zip_bytes(src_fs, pack_mode, &diagnostics);
  if (!zip_bytes) {
    return emit_effect_diagnostics_error(ctx, json_mode, "effect pack", zip_bytes.error(),
                                         diagnostics, "failed to compile and pack effect package");
  }

  // Roundtrip verify the packed archive bytes before writing to disk.
  const auto verified_pkg = effect::load_effect_package_from_zip_bytes(zip_bytes.value(), &diagnostics);
  if (!verified_pkg) {
    return emit_effect_diagnostics_error(ctx, json_mode, "effect pack", verified_pkg.error(),
                                         diagnostics, "packed .yafx failed roundtrip verification");
  }

  std::error_code ec;
  const std::filesystem::path parent = out_fs.parent_path();
  if (!parent.empty()) {
    std::filesystem::create_directories(parent, ec);
    if (ec) {
      return ctx.emit_error(json_mode, "effect pack", "container_write_failed",
                            "failed to create output directory: " + utf8_from_path(parent),
                            ExitCode::runtime_error);
    }
  }

  std::ofstream ofs(out_fs, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) {
    return ctx.emit_error(json_mode, "effect pack", "container_open_failed",
                          "failed to open output file for writing: " + *resolved_out,
                          ExitCode::runtime_error);
  }
  if (!zip_bytes.value().empty()) {
    ofs.write(reinterpret_cast<const char*>(zip_bytes.value().data()),
              static_cast<std::streamsize>(zip_bytes.value().size()));
  }
  ofs.flush();
  if (!ofs.good()) {
    return ctx.emit_error(json_mode, "effect pack", "container_write_failed",
                          "failed while writing output .yafx archive: " + *resolved_out,
                          ExitCode::runtime_error);
  }

  const EffectManifest& m = verified_pkg.value().manifest;
  if (json_mode) {
    ctx.emit_json_ok("effect pack",
                     {
                         {"source_dir", *resolved_src},
                         {"output", *resolved_out},
                         {"mode", mode_str},
                         {"size_bytes", zip_bytes.value().size()},
                         {"id", m.id},
                         {"version", m.version},
                         {"kind", effect::effect_kind_name(m.kind)},
                         {"sha256", verified_pkg.value().sha256},
                     });
    return ExitCode::ok;
  }

  std::ostringstream out;
  out << "Packed " << m.id << " v" << m.version << " [mode=" << mode_str << "] ("
      << zip_bytes.value().size() << " bytes) -> " << *resolved_out << "\n";
  ctx.write_stdout(out.str());
  return ExitCode::ok;
}

ExitCode cmd_effect_inspect(CliContext& ctx, const std::vector<std::string>& args) {
  const bool json_any = ctx.effective_json(args);
  bool json_mode = ctx.default_json();
  std::string raw_target_path;

  for (std::size_t i = 2U; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      ctx.write_stdout("Usage: yacut effect inspect <path.yafx|package_dir> [--json]\n");
      return ExitCode::ok;
    } else if (!arg.empty() && arg[0] == '-') {
      return ctx.emit_error(json_any, "effect inspect", "invalid_argument",
                            "unknown option: " + arg, ExitCode::usage_error);
    } else if (raw_target_path.empty()) {
      raw_target_path = arg;
    } else {
      return ctx.emit_error(json_any, "effect inspect", "invalid_argument",
                            "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }

  if (raw_target_path.empty()) {
    return ctx.emit_error(json_mode, "effect inspect", "missing_argument",
                          "missing required <path> argument", ExitCode::usage_error);
  }

  std::string path_err_code;
  std::string path_err_msg;
  const auto resolved_target = ctx.resolve_path(raw_target_path, path_err_code, path_err_msg);
  if (!resolved_target.has_value()) {
    return ctx.emit_error(json_mode, "effect inspect", path_err_code, path_err_msg,
                          ExitCode::usage_error);
  }
  const std::string& target_utf8 = *resolved_target;
  const std::filesystem::path target_fs = path_from_utf8(target_utf8);

  if (ctx.is_cancelled()) {
    return ctx.emit_cancelled(json_mode, "effect inspect");
  }

  std::error_code ec;
  if (!std::filesystem::exists(target_fs, ec) || ec) {
    return ctx.emit_error(json_mode, "effect inspect", "container_open_failed",
                          "target path not found: " + target_utf8, ExitCode::runtime_error);
  }

  const auto loaded = effect::load_effect_manifest_only(target_fs);
  if (!loaded) {
    return ctx.emit_error(json_mode, "effect inspect", error_code_slug(loaded.error()),
                          "failed to read effect manifest: " + target_utf8,
                          ExitCode::validation_error);
  }

  const EffectManifest& m = loaded.value();
  if (json_mode) {
    json data = {
        {"path", target_utf8},
        {"id", m.id},
        {"version", m.version},
        {"kind", effect::effect_kind_name(m.kind)},
        {"display_name", m.display_name},
        {"description", m.description},
        {"tags", m.tags},
        {"outputs", m.outputs},
        {"has_script", m.script.has_value()},
    };
    if (m.kind == EffectKind::transition) {
      data["layout"] = m.layout.empty() ? std::string("handle") : m.layout;
      if (m.default_duration_ms.has_value()) {
        data["default_duration_ms"] = *m.default_duration_ms;
      }
    } else if (m.kind == EffectKind::generator) {
      if (m.view_box.has_value() && m.view_box->valid()) {
        data["view_box"] = json::array({m.view_box->width, m.view_box->height});
      }
      if (!m.bounds_padding.is_zero()) {
        data["bounds_padding"] = {
            {"top", m.bounds_padding.top},
            {"right", m.bounds_padding.right},
            {"bottom", m.bounds_padding.bottom},
            {"left", m.bounds_padding.left},
        };
      }
    }
    data["params"] = serialize_manifest_params_json(m.params);
    ctx.emit_json_ok("effect inspect", data);
    return ExitCode::ok;
  }

  std::ostringstream out;
  out << m.id << " v" << m.version << " (" << effect::effect_kind_name(m.kind);
  if (m.kind == EffectKind::transition) {
    out << ", layout=" << (m.layout.empty() ? "handle" : m.layout);
    if (m.default_duration_ms.has_value()) {
      out << ", default_duration_ms=" << *m.default_duration_ms;
    }
  }
  out << ")\n";
  if (!m.display_name.empty()) {
    out << "  Name:        " << m.display_name << "\n";
  }
  if (!m.description.empty()) {
    out << "  Description: " << m.description << "\n";
  }
  if (!m.tags.empty()) {
    out << "  Tags:        ";
    for (std::size_t i = 0; i < m.tags.size(); ++i) {
      if (i > 0U) out << ", ";
      out << m.tags[i];
    }
    out << "\n";
  }
  out << "  Outputs:     ";
  for (std::size_t i = 0; i < m.outputs.size(); ++i) {
    if (i > 0U) out << ", ";
    out << m.outputs[i];
  }
  out << "\n";
  out << "  Script:      " << (m.script.has_value() ? "yes" : "no") << "\n";
  out << "  Params (" << m.params.size() << "):\n";
  for (const EffectParamDecl& p : m.params) {
    out << "    - " << p.name << " : "
        << (p.is_json ? std::string_view("json") : anim_param_type_name(p.type));
    if (p.min_value.has_value() || p.max_value.has_value()) {
      out << " [";
      if (p.min_value.has_value()) out << *p.min_value;
      out << "..";
      if (p.max_value.has_value()) out << *p.max_value;
      out << "]";
    }
    if (!p.description.empty()) {
      out << " — " << p.description;
    }
    out << "\n";
  }
  ctx.write_stdout(out.str());
  return ExitCode::ok;
}

ExitCode cmd_effect_list(CliContext& ctx, const std::vector<std::string>& args) {
  const bool json_any = ctx.effective_json(args);
  bool json_mode = ctx.default_json();
  std::string raw_dir;

  for (std::size_t i = 2U; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      ctx.write_stdout("Usage: yacut effect list [--dir <dir>] [--json]\n");
      return ExitCode::ok;
    } else if (arg == "--dir" && i + 1U < args.size()) {
      raw_dir = args[++i];
    } else if (!arg.empty() && arg[0] == '-') {
      return ctx.emit_error(json_any, "effect list", "invalid_argument",
                            "unknown or incomplete option: " + arg, ExitCode::usage_error);
    } else {
      return ctx.emit_error(json_any, "effect list", "invalid_argument",
                            "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }

  if (ctx.is_cancelled()) {
    return ctx.emit_cancelled(json_mode, "effect list");
  }

  std::filesystem::path scan_dir;
  if (!raw_dir.empty()) {
    std::string path_err_code;
    std::string path_err_msg;
    const auto resolved_dir = ctx.resolve_path(raw_dir, path_err_code, path_err_msg);
    if (!resolved_dir.has_value()) {
      return ctx.emit_error(json_mode, "effect list", path_err_code, path_err_msg,
                            ExitCode::usage_error);
    }
    scan_dir = path_from_utf8(*resolved_dir);
    std::error_code ec;
    if (!std::filesystem::is_directory(scan_dir, ec) || ec) {
      return ctx.emit_error(json_mode, "effect list", "container_open_failed",
                            "effects directory not found: " + *resolved_dir,
                            ExitCode::runtime_error);
    }
  } else {
    scan_dir = discover_bundled_effects_dir(ctx.working_dir());
  }

  struct ListedEffect {
    std::string path;
    bool is_archive = false;
    EffectManifest manifest;
  };
  std::vector<ListedEffect> items;
  if (!scan_dir.empty()) {
    std::vector<std::filesystem::path> candidates;
    collect_effect_entries(scan_dir, candidates);
    std::unordered_map<std::string, std::size_t> index_by_id;
    items.reserve(candidates.size());
    for (const auto& p : candidates) {
      auto parsed = effect::load_effect_manifest_only(p);
      if (!parsed) {
        continue;
      }
      const std::string p_utf8 = utf8_from_path(p);
      const bool is_yafx = file_extension_lower(p_utf8) == ".yafx";
      const std::string& id = parsed.value().id;
      if (const auto it = index_by_id.find(id); it != index_by_id.end()) {
        // When both a packed .yafx archive and its source directory share the same id,
        // prefer the packed .yafx archive.
        if (is_yafx && !items[it->second].is_archive) {
          items[it->second] = ListedEffect{
              .path = p_utf8,
              .is_archive = true,
              .manifest = std::move(parsed.value()),
          };
        }
        continue;
      }
      index_by_id.emplace(id, items.size());
      items.push_back(ListedEffect{
          .path = p_utf8,
          .is_archive = is_yafx,
          .manifest = std::move(parsed.value()),
      });
    }
  }

  std::sort(items.begin(), items.end(), [](const ListedEffect& a, const ListedEffect& b) {
    const std::string_view ka = effect::effect_kind_name(a.manifest.kind);
    const std::string_view kb = effect::effect_kind_name(b.manifest.kind);
    if (ka != kb) {
      return ka < kb;
    }
    if (a.manifest.id != b.manifest.id) {
      return a.manifest.id < b.manifest.id;
    }
    return a.path < b.path;
  });

  const std::string dir_utf8 = scan_dir.empty() ? std::string{} : utf8_from_path(scan_dir);
  if (json_mode) {
    json effects_arr = json::array();
    for (const ListedEffect& item : items) {
      const EffectManifest& m = item.manifest;
      json param_names = json::array();
      for (const EffectParamDecl& p : m.params) {
        param_names.push_back(p.name);
      }
      json entry = {
          {"path", item.path},
          {"id", m.id},
          {"kind", effect::effect_kind_name(m.kind)},
          {"display_name", m.display_name},
          {"description", m.description},
          {"params", std::move(param_names)},
      };
      if (m.kind == EffectKind::transition) {
        entry["layout"] = m.layout.empty() ? std::string("handle") : m.layout;
      }
      effects_arr.push_back(std::move(entry));
    }
    ctx.emit_json_ok("effect list",
                     {
                         {"directory", dir_utf8},
                         {"count", items.size()},
                         {"effects", std::move(effects_arr)},
                     });
    return ExitCode::ok;
  }

  std::ostringstream out;
  out << "Effects (" << items.size() << ")";
  if (!dir_utf8.empty()) {
    out << " in " << dir_utf8;
  }
  out << ":\n";
  for (const ListedEffect& item : items) {
    const EffectManifest& m = item.manifest;
    out << "  [" << effect::effect_kind_name(m.kind);
    if (m.kind == EffectKind::transition) {
      out << ":" << (m.layout.empty() ? "handle" : m.layout);
    }
    out << "] " << m.id;
    if (!m.display_name.empty()) {
      out << " — " << m.display_name;
    }
    out << "\n";
  }
  ctx.write_stdout(out.str());
  return ExitCode::ok;
}

}  // namespace

ExitCode cmd_effect(CliContext& ctx, const std::vector<std::string>& args) {
  const bool json_mode = ctx.effective_json(args);
  if (args.size() < 2U) {
    return ctx.emit_error(json_mode, "effect", "missing_argument",
                          "missing effect subcommand (expected: check, pack, inspect, or list)",
                          ExitCode::usage_error);
  }
  if (args[1] == "--help" || args[1] == "-h") {
    ctx.write_stdout(
        "Usage:\n"
        "  yacut effect check <path.yafx|package_dir|shader.frag> [--json]\n"
        "  yacut effect pack <src_dir> -o <out.yafx> [--mode precompiled|source] [--json]\n"
        "  yacut effect inspect <path.yafx|package_dir> [--json]\n"
        "  yacut effect list [--dir <dir>] [--json]\n");
    return ExitCode::ok;
  }
  if (args[1] == "check") {
    return cmd_effect_check(ctx, args);
  }
  if (args[1] == "pack") {
    return cmd_effect_pack(ctx, args);
  }
  if (args[1] == "inspect") {
    return cmd_effect_inspect(ctx, args);
  }
  if (args[1] == "list") {
    return cmd_effect_list(ctx, args);
  }
  return ctx.emit_error(json_mode, "effect", "invalid_argument",
                        "unknown effect subcommand: " + args[1], ExitCode::usage_error);
}

}  // namespace yacut::cli
