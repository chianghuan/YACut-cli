// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "cli_internal.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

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
using effect::EffectTextureSlot;
using effect::LuaEffectParamEvaluator;
using effect::ShaderCompileDiagnostic;
using effect::ShaderCompileRequest;
using effect::SystemUniforms;
using effect::UniformBufferLayout;
using effect::UniformFieldLayout;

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

int parse_lua_line_from_message(std::string_view err_msg) noexcept {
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

}  // namespace

ExitCode cmd_effect(CliContext& ctx, const std::vector<std::string>& args) {
  const bool json_mode = ctx.effective_json(args);
  if (args.size() < 2U) {
    return ctx.emit_error(json_mode, "effect", "missing_argument",
                          "missing effect subcommand (expected: check or pack)",
                          ExitCode::usage_error);
  }
  if (args[1] == "--help" || args[1] == "-h") {
    ctx.write_stdout(
        "Usage:\n"
        "  yacut effect check <path.yafx|package_dir|shader.frag> [--json]\n"
        "  yacut effect pack <src_dir> -o <out.yafx> [--mode precompiled|source] [--json]\n");
    return ExitCode::ok;
  }
  if (args[1] == "check") {
    return cmd_effect_check(ctx, args);
  }
  if (args[1] == "pack") {
    return cmd_effect_pack(ctx, args);
  }
  return ctx.emit_error(json_mode, "effect", "invalid_argument",
                        "unknown effect subcommand: " + args[1], ExitCode::usage_error);
}

}  // namespace yacut::cli
