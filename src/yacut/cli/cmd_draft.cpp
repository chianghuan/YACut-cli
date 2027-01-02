// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "cli_internal.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "yacut/core/cube_lut.hpp"
#include "yacut/core/parse_number.hpp"
#include "yacut/draft/draft_loader.hpp"
#include "yacut/draft/draft_path.hpp"
#include "yacut/draft/draft_validator.hpp"
#include "yacut/editor/exporter.hpp"
#include "yacut/editor/presets.hpp"
#include "yacut/effect/effect_package.hpp"
#include "yacut/effect/lua_effect_evaluator.hpp"
#include "yacut/vector/svg_document.hpp"

namespace yacut::cli {
namespace {

ExitCode emit_export_result(CliContext& ctx, bool json_mode, bool ok, const json& payload,
                            ExitCode code) {
  if (json_mode) {
    json line = payload;
    line["event"] = "result";
    line["ok"] = ok;
    line["command"] = "export";
    ctx.write_stdout(line.dump() + "\n");
  }
  return code;
}

std::optional<editor::SubtitleExportMode> parse_subtitle_mode(std::string_view raw) noexcept {
  const std::string s = to_lower_ascii(raw);
  if (s == "burn" || s == "burn_in") return editor::SubtitleExportMode::burn_in;
  if (s == "soft" || s == "soft_mux") return editor::SubtitleExportMode::soft_mux;
  if (s == "none") return editor::SubtitleExportMode::none;
  return std::nullopt;
}

std::optional<editor::SubtitleSoftCodec> parse_subtitle_codec(std::string_view raw) noexcept {
  const std::string s = to_lower_ascii(raw);
  if (s == "auto" || s == "auto_select") return editor::SubtitleSoftCodec::auto_select;
  if (s == "mov_text" || s == "tx3g") return editor::SubtitleSoftCodec::mov_text;
  if (s == "srt" || s == "subrip") return editor::SubtitleSoftCodec::subrip;
  if (s == "ass") return editor::SubtitleSoftCodec::ass;
  if (s == "vtt" || s == "webvtt") return editor::SubtitleSoftCodec::webvtt;
  return std::nullopt;
}

std::optional<editor::SubtitleSidecarFormat> parse_subtitle_sidecar(std::string_view raw) noexcept {
  const std::string s = to_lower_ascii(raw);
  if (s == "none") return editor::SubtitleSidecarFormat::none;
  if (s == "srt") return editor::SubtitleSidecarFormat::srt;
  if (s == "vtt" || s == "webvtt") return editor::SubtitleSidecarFormat::vtt;
  if (s == "ass") return editor::SubtitleSidecarFormat::ass;
  return std::nullopt;
}

std::vector<std::string> split_csv_ids(std::string_view raw) {
  std::vector<std::string> out;
  std::size_t pos = 0;
  while (pos <= raw.size()) {
    const std::size_t comma = raw.find(',', pos);
    const std::string_view token =
        (comma == std::string_view::npos) ? raw.substr(pos) : raw.substr(pos, comma - pos);
    if (!token.empty()) {
      out.emplace_back(token);
    }
    if (comma == std::string_view::npos) {
      break;
    }
    pos = comma + 1U;
  }
  return out;
}

bool detect_overlapping_subtitle_tracks(const draft::DraftDocument& doc) {
  if (!doc.topology) {
    return false;
  }
  std::vector<const draft::DraftTrack*> sub_tracks;
  for (const draft::DraftTrack& track : doc.topology->tracks) {
    if (track.kind == draft::TrackKind::subtitle) {
      sub_tracks.push_back(&track);
    }
  }
  if (sub_tracks.size() < 2U) {
    return false;
  }
  for (std::size_t i = 0; i < sub_tracks.size(); ++i) {
    for (std::size_t j = i + 1U; j < sub_tracks.size(); ++j) {
      const draft::DraftTrack* a = sub_tracks[i];
      const draft::DraftTrack* b = sub_tracks[j];
      if (!a->asset_id.empty() || !b->asset_id.empty()) {
        return true;
      }
      const std::int64_t auto_end_ms = draft::resolve_auto_end_ms(*doc.topology);
      for (const draft::DraftClip& ca : a->clips) {
        const std::int64_t ca_end = draft::resolve_clip_end_ms(ca, auto_end_ms);
        for (const draft::DraftClip& cb : b->clips) {
          const std::int64_t cb_end = draft::resolve_clip_end_ms(cb, auto_end_ms);
          if (ca.timeline_start_ms < cb_end && cb.timeline_start_ms < ca_end) {
            return true;
          }
        }
      }
    }
  }
  return false;
}

bool is_effect_package_candidate(const std::filesystem::path& p) {
  const std::string ext = to_lower_ascii(p.extension().string());
  if (ext == ".yafx") {
    return true;
  }
  std::error_code ec;
  if (std::filesystem::is_directory(p, ec) && !ec) {
    return std::filesystem::is_regular_file(p / "manifest.json", ec) ||
           std::filesystem::is_regular_file(p / "package.json", ec);
  }
  return false;
}

void push_validate_issue(json& issues, json& errors, json& warnings, std::string_view severity,
                         std::string path, std::string code, std::string message,
                         std::string hint = {}) {
  json item = {
      {"severity", severity},
      {"path", std::move(path)},
      {"code", std::move(code)},
      {"message", std::move(message)},
  };
  if (!hint.empty()) {
    item["hint"] = std::move(hint);
  }
  issues.push_back(item);
  if (severity == "error") {
    errors.push_back(std::move(item));
  } else if (severity == "warning") {
    warnings.push_back(std::move(item));
  }
}

void validate_draft_effect_packages(const draft::DraftDocument& doc, const std::string& res_root,
                                    std::uint32_t canvas_w, std::uint32_t canvas_h, json& issues,
                                    json& errors, json& warnings) {
  if (!doc.media || !doc.topology) {
    return;
  }
  const draft::PathResolver paths(res_root);
  std::unordered_set<std::string> effect_asset_ids;
  std::unordered_map<std::string, std::string> effect_id_to_asset_id;
  std::unordered_map<std::string, std::string> track_id_to_gen_asset_id;
  std::unordered_map<std::string, effect::EvaluatedArgs> sample_args_by_asset;

  const draft::DraftParams empty_params{};
  const draft::DraftParams& params = doc.params ? *doc.params : empty_params;

  auto collect_eval_args = [](const std::map<std::string, core::AnimValue>& args) {
    effect::EvaluatedArgs out;
    out.reserve(args.size());
    for (const auto& [k, v] : args) {
      out.push_back(effect::NamedEvaluatedArg{k, core::eval_anim_value(v, 0.0)});
    }
    return out;
  };

  for (const draft::DraftTrack& track : doc.topology->tracks) {
    for (const draft::DraftClipEffect& fx : track.effects) {
      if (!fx.asset_id.empty()) {
        effect_asset_ids.insert(fx.asset_id);
        effect_id_to_asset_id.emplace(fx.id, fx.asset_id);
        if (const auto pit = params.effects.find(fx.id); pit != params.effects.end()) {
          sample_args_by_asset.emplace(fx.asset_id, collect_eval_args(pit->second.args));
        }
      }
    }
    for (const draft::DraftTransition& tr : track.transitions) {
      if (!tr.asset_id.empty()) {
        effect_asset_ids.insert(tr.asset_id);
        effect_id_to_asset_id.emplace(tr.id, tr.asset_id);
        if (const auto pit = params.effects.find(tr.id); pit != params.effects.end()) {
          sample_args_by_asset.emplace(tr.asset_id, collect_eval_args(pit->second.args));
        }
      }
    }
    for (const draft::DraftClip& clip : track.clips) {
      for (const draft::DraftClipEffect& fx : clip.effects) {
        if (!fx.asset_id.empty()) {
          effect_asset_ids.insert(fx.asset_id);
          effect_id_to_asset_id.emplace(fx.id, fx.asset_id);
          if (const auto pit = params.effects.find(fx.id); pit != params.effects.end()) {
            sample_args_by_asset.emplace(fx.asset_id, collect_eval_args(pit->second.args));
          }
        }
      }
      if (clip.kind == draft::ClipKind::generator && !clip.asset_id.empty()) {
        track_id_to_gen_asset_id.emplace(track.id, clip.asset_id);
        const draft::DraftClipParams& cp = params.clip_params(track.id, clip.id);
        if (!cp.args.empty()) {
          sample_args_by_asset.emplace(clip.asset_id, collect_eval_args(cp.args));
        }
      }
    }
  }

  std::unordered_map<std::string, effect::EffectPackage> loaded_packages;
  effect::LuaEffectParamEvaluator lua_eval;
  const effect::SystemUniforms probe_sys{
      .progress = 0.0F,
      .duration_sec = 1.0F,
      .width = static_cast<float>(canvas_w > 0U ? canvas_w : 1280U),
      .height = static_cast<float>(canvas_h > 0U ? canvas_h : 720U),
  };

  for (const auto& [asset_key, asset] : doc.media->assets) {
    if (asset.kind != draft::AssetKind::media || asset.path.empty()) {
      continue;
    }
    const std::string& aid = asset.id.empty() ? asset_key : asset.id;
    const auto resolved = paths.resolve(asset.path);
    if (!resolved) {
      continue;
    }
    const std::filesystem::path fs_path(resolved.value());
    const std::string ext = to_lower_ascii(fs_path.extension().string());

    if (ext == ".svg") {
      std::error_code ec;
      if (std::filesystem::is_regular_file(fs_path, ec) && !ec) {
        auto parsed_svg = vector::SvgDocument::load_file(resolved.value());
        if (!parsed_svg || !parsed_svg.value().valid()) {
          push_validate_issue(issues, errors, warnings, "error", "/assets/" + aid,
                              "INVALID_SVG_ASSET",
                              "failed to parse SVG asset '" + asset.path + "'",
                              "Check SVG XML syntax and viewBox/width/height attributes.");
        }
      }
      continue;
    }

    const bool is_pkg =
        is_effect_package_candidate(fs_path) || effect_asset_ids.count(aid) > 0U;
    if (!is_pkg) {
      continue;
    }
    std::error_code ec;
    if (!std::filesystem::exists(fs_path, ec) || ec) {
      continue;
    }

    std::vector<effect::ShaderCompileDiagnostic> shader_diags;
    auto loaded = effect::load_effect_package(fs_path, &shader_diags);
    if (!loaded) {
      if (!shader_diags.empty()) {
        for (const effect::ShaderCompileDiagnostic& d : shader_diags) {
          std::ostringstream msg;
          if (!d.shader_name.empty()) {
            msg << "[" << d.shader_name << "] ";
          }
          if (d.line > 0) {
            msg << "line " << d.line;
            if (d.column > 0) {
              msg << ":" << d.column;
            }
            msg << ": ";
          }
          msg << d.message;
          push_validate_issue(issues, errors, warnings, "error", "/assets/" + aid,
                              "EFFECT_SHADER_COMPILE_ERROR", msg.str(),
                              "Fix GLSL shader syntax or uniform declarations in '" + asset.path +
                                  "'.");
        }
      } else {
        push_validate_issue(issues, errors, warnings, "error", "/assets/" + aid,
                            "EFFECT_PACKAGE_LOAD_ERROR",
                            "failed to load effect package '" + asset.path + "'",
                            "Verify manifest.json/package.json schema and shader/script files.");
      }
      continue;
    }

    effect::EffectPackage pkg = std::move(loaded.value());
    if (pkg.manifest.script.has_value()) {
      const auto args_it = sample_args_by_asset.find(aid);
      const effect::EvaluatedArgs& probe_args =
          (args_it != sample_args_by_asset.end()) ? args_it->second : effect::EvaluatedArgs{};
      auto eval_res = lua_eval.evaluate(pkg, probe_sys, probe_args, /*working_color_is_linear=*/true);
      if (!eval_res) {
        const std::string detail = lua_eval.last_error_message();
        push_validate_issue(
            issues, errors, warnings, "error", "/assets/" + aid, "EFFECT_LUA_ERROR",
            detail.empty() ? ("Lua script evaluation failed in '" + asset.path + "'") : detail,
            "Check Lua 5.4 script syntax, return schema, and sandbox API usage.");
      }
    }
    loaded_packages.emplace(aid, std::move(pkg));
  }

  auto check_unknown_args = [&](const effect::EffectManifest& manifest,
                                const std::map<std::string, core::AnimValue>& args,
                                const std::string& base_path) {
    if (args.empty()) {
      return;
    }
    std::string valid_hint;
    if (manifest.params.empty()) {
      valid_hint = "Package '" + manifest.id + "' declares no parameters.";
    } else {
      valid_hint = "Valid params for '" + manifest.id + "': [";
      for (std::size_t i = 0; i < manifest.params.size(); ++i) {
        if (i > 0U) valid_hint += ", ";
        valid_hint += manifest.params[i].name;
      }
      valid_hint += ']';
    }
    for (const auto& [arg_name, _] : args) {
      if (manifest.find_param(arg_name) == nullptr) {
        std::string arg_path = base_path;
        arg_path += '/';
        arg_path += arg_name;
        push_validate_issue(issues, errors, warnings, "error", std::move(arg_path),
                            "UNKNOWN_EFFECT_ARG",
                            "unknown arg '" + arg_name + "' for effect package '" + manifest.id +
                                "'",
                            valid_hint);
      }
    }
  };

  auto check_builtin_color_grade_args =
      [&](const std::map<std::string, core::AnimValue>& args, const std::string& base_path) {
        static constexpr std::string_view kValidHint =
            "Valid params for 'color_grade': [wb_gain, in_black, in_white, gamma, out_black, "
            "out_white, lut_space, lut_intensity, intensity]";
        for (const auto& [arg_name, arg_val] : args) {
          const bool known = (arg_name == "wb_gain" || arg_name == "in_black" ||
                              arg_name == "in_white" || arg_name == "gamma" ||
                              arg_name == "out_black" || arg_name == "out_white" ||
                              arg_name == "lut_space" || arg_name == "lut_intensity" ||
                              arg_name == "intensity");
          if (!known) {
            std::string arg_path = base_path;
            arg_path.push_back('/');
            arg_path += arg_name;
            std::string msg = "unknown arg '";
            msg += arg_name;
            msg += "' for builtin effect 'color_grade'";
            push_validate_issue(issues, errors, warnings, "error", std::move(arg_path),
                                "UNKNOWN_EFFECT_ARG", std::move(msg), std::string(kValidHint));
            continue;
          }
          if (arg_name == "lut_space") {
            const core::EvaluatedValue ev = core::eval_anim_value(arg_val, 0.0);
            const auto* str = std::get_if<std::string>(&ev);
            if (str == nullptr || !core::parse_look_lut_space(*str).has_value()) {
              push_validate_issue(
                  issues, errors, warnings, "error", base_path + "/lut_space",
                  "INVALID_PARAM_VALUE",
                  "builtin 'color_grade' arg 'lut_space' must be one of: srgb, bt709, acescct, linear",
                  "Use \"srgb\", \"bt709\", \"acescct\", or \"linear\".");
            }
          }
        }
      };

  auto check_builtin_clahe_args =
      [&](const std::map<std::string, core::AnimValue>& args, const std::string& base_path) {
        static constexpr std::string_view kValidHint =
            "Valid params for 'clahe': [clip_limit, tiles_x, tiles_y, strength, global_blend]";
        for (const auto& [arg_name, arg_val] : args) {
          (void)arg_val;
          const bool known = (arg_name == "clip_limit" || arg_name == "tiles_x" ||
                              arg_name == "tiles_y" || arg_name == "strength" ||
                              arg_name == "global_blend");
          if (!known) {
            std::string arg_path = base_path;
            arg_path.push_back('/');
            arg_path += arg_name;
            std::string msg = "unknown arg '";
            msg += arg_name;
            msg += "' for builtin effect 'clahe'";
            push_validate_issue(issues, errors, warnings, "error", std::move(arg_path),
                                "UNKNOWN_EFFECT_ARG", std::move(msg), std::string(kValidHint));
          }
        }
      };

  for (const draft::DraftTrack& track : doc.topology->tracks) {
    for (const draft::DraftClipEffect& fx : track.effects) {
      if (fx.is_builtin()) {
        if (fx.builtin == "color_grade") {
          if (const auto pit = params.effects.find(fx.id); pit != params.effects.end()) {
            check_builtin_color_grade_args(pit->second.args, "/params/effects/" + fx.id + "/args");
          }
        } else if (fx.builtin == "clahe") {
          if (const auto pit = params.effects.find(fx.id); pit != params.effects.end()) {
            check_builtin_clahe_args(pit->second.args, "/params/effects/" + fx.id + "/args");
          }
        }
        continue;
      }
      if (fx.asset_id.empty()) {
        continue;
      }
      const auto pkg_it = loaded_packages.find(fx.asset_id);
      if (pkg_it == loaded_packages.end()) {
        continue;
      }
      const effect::EffectManifest& manifest = pkg_it->second.manifest;
      if (manifest.kind != effect::EffectKind::filter) {
        push_validate_issue(
            issues, errors, warnings, "error", "/tracks/" + track.id + "/effects/" + fx.id,
            "EFFECT_KIND_MISMATCH",
            "track effect '" + fx.id + "' binds effect package '" + manifest.id + "' of kind '" +
                std::string(effect::effect_kind_name(manifest.kind)) + "', expected 'filter'",
            "Use a package with manifest kind 'filter' in tracks[].effects[].");
      }
      if (const auto pit = params.effects.find(fx.id); pit != params.effects.end()) {
        check_unknown_args(manifest, pit->second.args, "/params/effects/" + fx.id + "/args");
      }
    }

    for (const draft::DraftTransition& tr : track.transitions) {
      if (tr.asset_id.empty()) {
        continue;
      }
      const auto pkg_it = loaded_packages.find(tr.asset_id);
      if (pkg_it == loaded_packages.end()) {
        continue;
      }
      const effect::EffectManifest& manifest = pkg_it->second.manifest;
      if (manifest.kind != effect::EffectKind::transition) {
        push_validate_issue(
            issues, errors, warnings, "error", "/tracks/" + track.id + "/transitions/" + tr.id,
            "EFFECT_KIND_MISMATCH",
            "transition '" + tr.id + "' binds effect package '" + manifest.id + "' of kind '" +
                std::string(effect::effect_kind_name(manifest.kind)) + "', expected 'transition'",
            "Use a package with manifest kind 'transition' in tracks[].transitions[].");
      }
      if (const auto pit = params.effects.find(tr.id); pit != params.effects.end()) {
        check_unknown_args(manifest, pit->second.args, "/params/effects/" + tr.id + "/args");
      }
    }

    for (const draft::DraftClip& clip : track.clips) {
      for (const draft::DraftClipEffect& fx : clip.effects) {
        if (fx.is_builtin()) {
          if (fx.builtin == "color_grade") {
            if (const auto pit = params.effects.find(fx.id); pit != params.effects.end()) {
              check_builtin_color_grade_args(pit->second.args,
                                             "/params/effects/" + fx.id + "/args");
            }
          } else if (fx.builtin == "clahe") {
            if (const auto pit = params.effects.find(fx.id); pit != params.effects.end()) {
              check_builtin_clahe_args(pit->second.args, "/params/effects/" + fx.id + "/args");
            }
          }
          continue;
        }
        if (fx.asset_id.empty()) {
          continue;
        }
        const auto pkg_it = loaded_packages.find(fx.asset_id);
        if (pkg_it == loaded_packages.end()) {
          continue;
        }
        const effect::EffectManifest& manifest = pkg_it->second.manifest;
        if (manifest.kind != effect::EffectKind::filter) {
          push_validate_issue(
              issues, errors, warnings, "error",
              "/tracks/" + track.id + "/clips/" + clip.id + "/effects/" + fx.id,
              "EFFECT_KIND_MISMATCH",
              "clip effect '" + fx.id + "' binds effect package '" + manifest.id + "' of kind '" +
                  std::string(effect::effect_kind_name(manifest.kind)) + "', expected 'filter'",
              "Use a package with manifest kind 'filter' in clips[].effects[].");
        }
        if (const auto pit = params.effects.find(fx.id); pit != params.effects.end()) {
          check_unknown_args(manifest, pit->second.args, "/params/effects/" + fx.id + "/args");
        }
      }

      if (clip.kind == draft::ClipKind::generator && !clip.asset_id.empty()) {
        const auto pkg_it = loaded_packages.find(clip.asset_id);
        if (pkg_it != loaded_packages.end()) {
          const effect::EffectManifest& manifest = pkg_it->second.manifest;
          if (manifest.kind != effect::EffectKind::generator) {
            push_validate_issue(
                issues, errors, warnings, "error", "/tracks/" + track.id + "/clips/" + clip.id,
                "EFFECT_KIND_MISMATCH",
                "generator clip '" + clip.id + "' binds effect package '" + manifest.id +
                    "' of kind '" + std::string(effect::effect_kind_name(manifest.kind)) +
                    "', expected 'generator'",
                "Use a package with manifest kind 'generator' for type: 'generator' clips.");
          }
          const draft::DraftClipParams& cp = params.clip_params(track.id, clip.id);
          check_unknown_args(manifest, cp.args, "/params/clips/" + clip.id + "/args");
        }
      }
    }
  }

  for (const draft::DraftTrack& track : doc.topology->tracks) {
    if (!track.matte.has_value()) {
      continue;
    }
    const draft::DraftTrackMatte& matte = *track.matte;
    if (matte.port_name.empty()) {
      continue;
    }
    std::string src_asset_id;
    if (!matte.from_effect_id.empty()) {
      if (const auto it = effect_id_to_asset_id.find(matte.from_effect_id);
          it != effect_id_to_asset_id.end()) {
        src_asset_id = it->second;
      }
    } else if (!matte.track_id.empty()) {
      if (const auto it = track_id_to_gen_asset_id.find(matte.track_id);
          it != track_id_to_gen_asset_id.end()) {
        src_asset_id = it->second;
      }
    }
    if (src_asset_id.empty()) {
      continue;
    }
    const auto pkg_it = loaded_packages.find(src_asset_id);
    if (pkg_it == loaded_packages.end()) {
      continue;
    }
    const auto& outs = pkg_it->second.manifest.outputs;
    if (std::find(outs.begin(), outs.end(), matte.port_name) == outs.end()) {
      std::string avail;
      for (std::size_t i = 0; i < outs.size(); ++i) {
        if (i > 0) avail += ", ";
        avail += outs[i];
      }
      push_validate_issue(issues, errors, warnings, "error",
                          "/tracks/" + track.id + "/matte/port", "UNKNOWN_MATTE_PORT",
                          "unknown output port '" + matte.port_name + "' on effect package '" +
                              pkg_it->second.manifest.id + "'",
                          "Available output ports: [" + avail + "]");
    }
  }
}

}  // namespace

// ---- Subcommand: validate --------------------------------------------------

ExitCode cmd_validate(CliContext& ctx, const std::vector<std::string>& args) {
  const bool json_any = ctx.effective_json(args);
  bool json_mode = ctx.default_json();
  std::string raw_draft_path;
  std::string raw_resource_root;
  std::string workflow_name;
  std::string preset_name;
  bool strict_portable = false;

  for (std::size_t i = 1; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--strict-portable") {
      strict_portable = true;
    } else if (arg == "--help" || arg == "-h") {
      ctx.write_stdout(
          "Usage: yacut validate <draft.json> [--resource-root <dir>]\n"
          "  [--workflow <id>] [--preset <id>] [--strict-portable] [--json]\n");
      return ExitCode::ok;
    } else if (arg == "--resource-root" && i + 1 < args.size()) {
      raw_resource_root = args[++i];
    } else if (arg == "--workflow" && i + 1 < args.size()) {
      workflow_name = args[++i];
    } else if (arg == "--preset" && i + 1 < args.size()) {
      preset_name = args[++i];
    } else if (!arg.empty() && arg[0] == '-') {
      return ctx.emit_error(json_any, "validate", "invalid_argument",
                            "unknown or incomplete option: " + arg, ExitCode::usage_error);
    } else if (raw_draft_path.empty()) {
      raw_draft_path = arg;
    } else {
      return ctx.emit_error(json_any, "validate", "invalid_argument",
                            "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }

  if (raw_draft_path.empty()) {
    return ctx.emit_error(json_mode, "validate", "missing_argument",
                          "missing required <draft.json> argument", ExitCode::usage_error);
  }

  std::string path_err_code;
  std::string path_err_msg;
  const auto resolved_draft = ctx.resolve_path(raw_draft_path, path_err_code, path_err_msg);
  if (!resolved_draft.has_value()) {
    return ctx.emit_error(json_mode, "validate", path_err_code, path_err_msg,
                          ExitCode::usage_error);
  }
  const std::string& draft_path = *resolved_draft;

  std::string resource_root;
  if (!raw_resource_root.empty()) {
    const auto resolved_root = ctx.resolve_path(raw_resource_root, path_err_code, path_err_msg);
    if (!resolved_root.has_value()) {
      return ctx.emit_error(json_mode, "validate", path_err_code, path_err_msg,
                            ExitCode::usage_error);
    }
    resource_root = *resolved_root;
  }

  editor::EditorConfig editor_cfg{};
  if (!workflow_name.empty()) {
    const auto wf = editor::parse_workflow_preset(workflow_name);
    if (!wf.has_value()) {
      return ctx.emit_error(json_mode, "validate", "invalid_preset",
                            "unknown workflow preset: " + workflow_name, ExitCode::usage_error);
    }
    editor_cfg = editor::make_editor_config(*wf);
  }

  editor::ExportConfig export_cfg{};
  if (!preset_name.empty()) {
    const auto ep = editor::parse_export_preset(preset_name);
    if (!ep.has_value()) {
      return ctx.emit_error(json_mode, "validate", "invalid_preset",
                            "unknown export preset: " + preset_name, ExitCode::usage_error);
    }
    export_cfg = editor::make_export_config(*ep);
  }

  if (ctx.is_cancelled()) {
    return ctx.emit_cancelled(json_mode, "validate");
  }

  std::string read_err;
  const std::optional<std::string> draft_json = read_text_file(draft_path, read_err);
  if (!draft_json.has_value()) {
    return ctx.emit_error(json_mode, "validate", "io_error", read_err, ExitCode::runtime_error);
  }

  const std::string res_root = resolve_resource_root(draft_path, resource_root);

  json issues = json::array();
  json errors = json::array();
  json warnings = json::array();
  json diagnostics = json::array();

  const bool check_burn_in_subs =
      export_cfg.video.enabled &&
      (export_cfg.subtitle.mode == editor::SubtitleExportMode::burn_in);

  draft::ValidationOptions val_opts{};
  val_opts.resource_root = res_root;
  val_opts.check_asset_files = true;
  val_opts.require_bundled_fonts = strict_portable;
  const draft::ValidationReport val_report = draft::validate_draft_json(*draft_json, val_opts);

  for (const auto& issue : val_report.issues) {
    json item = {
        {"severity", validation_severity_name(issue.severity)},
        {"path", issue.path},
        {"code", issue.code},
        {"message", issue.message},
    };
    if (!issue.hint.empty()) {
      item["hint"] = issue.hint;
    }
    issues.push_back(item);
    if (issue.severity == draft::ValidationSeverity::error) {
      errors.push_back(std::move(item));
    } else if (issue.severity == draft::ValidationSeverity::warning) {
      warnings.push_back(std::move(item));
    }
  }

  std::uint32_t canvas_w = 0;
  std::uint32_t canvas_h = 0;
  const core::Expected<draft::ParseResult> parsed = draft::parse_draft(*draft_json);
  if (parsed) {
    const draft::DraftDocument& doc = parsed.value().document;
    if (doc.media != nullptr) {
      canvas_w = doc.media->canvas.width;
      canvas_h = doc.media->canvas.height;
    }

    validate_bundled_font_glyphs(*draft_json, doc, res_root, check_burn_in_subs, strict_portable,
                                 editor_cfg, issues, errors, warnings);
    validate_draft_effect_packages(doc, res_root, canvas_w, canvas_h, issues, errors, warnings);

    editor::PreflightEnvironment env = editor::default_preflight_environment();
    env.canvas_width = canvas_w;
    env.canvas_height = canvas_h;
    env.has_overlapping_subtitle_tracks = detect_overlapping_subtitle_tracks(doc);
    const editor::PreflightReport preflight =
        editor::validate_preset_compatibility(editor_cfg, export_cfg, env);
    diagnostics = serialize_diagnostics(preflight);
    for (const auto& d : preflight.diagnostics) {
      json item = {
          {"severity", severity_name(d.severity)},
          {"path", ""},
          {"code", d.code},
          {"message", d.message},
      };
      if (!d.suggested_preset.empty()) {
        item["hint"] = "Try preset: " + d.suggested_preset;
      }
      if (d.severity == editor::PreflightSeverity::error) {
        issues.push_back(item);
        errors.push_back(std::move(item));
      } else if (d.severity == editor::PreflightSeverity::warning) {
        issues.push_back(item);
        warnings.push_back(std::move(item));
      }
    }
  }

  const bool valid = errors.empty();
  const json data = {
      {"valid", valid},
      {"draft_path", draft_path},
      {"resource_root", res_root},
      {"canvas_width", canvas_w},
      {"canvas_height", canvas_h},
      {"issues", issues},
      {"errors", errors},
      {"warnings", warnings},
      {"diagnostics", diagnostics},
  };

  if (!valid) {
    if (json_mode) {
      return ctx.emit_error(true, "validate", "validation_failed",
                            "draft validation failed with " + std::to_string(errors.size()) +
                                " error(s)",
                            ExitCode::validation_error, data);
    }
    std::ostringstream err;
    err << "Validation failed (" << errors.size() << " error(s)):\n";
    for (const auto& e : errors) {
      const std::string path = e.value("path", "");
      err << "  [error] " << e.value("code", "");
      if (!path.empty()) {
        err << " (" << path << ")";
      }
      err << ": " << e.value("message", "") << "\n";
      const std::string hint = e.value("hint", "");
      if (!hint.empty()) {
        err << "          hint: " << hint << "\n";
      }
    }
    ctx.write_stderr(err.str());
    return ExitCode::validation_error;
  }

  if (json_mode) {
    ctx.emit_json_ok("validate", data);
  } else {
    std::ostringstream out;
    out << "Draft valid (" << canvas_w << "x" << canvas_h << ")";
    if (!warnings.empty()) {
      out << " with " << warnings.size() << " warning(s)";
    }
    out << ".\n";
    ctx.write_stdout(out.str());
  }
  return ExitCode::ok;
}

// ---- Subcommand: export ----------------------------------------------------

ExitCode cmd_export(CliContext& ctx, const std::vector<std::string>& args) {
  const bool json_any = ctx.effective_json(args);
  bool json_mode = ctx.default_json();
  std::string raw_draft_path;
  std::string raw_output_path;
  std::string workflow_name;
  std::string preset_name;
  std::string raw_resource_root;
  std::optional<std::uint32_t> width;
  std::optional<std::uint32_t> height;
  std::optional<core::RationalFps> fps;
  std::optional<std::uint64_t> bitrate;
  bool lufs_override_set = false;
  std::optional<float> lufs_override;
  std::optional<std::int64_t> in_ms;
  std::optional<std::int64_t> out_ms;
  std::optional<editor::SubtitleExportMode> subtitle_mode;
  std::optional<editor::SubtitleSoftCodec> subtitle_codec;
  std::optional<editor::SubtitleSidecarFormat> subtitle_sidecar;
  std::optional<std::vector<std::string>> subtitle_tracks;
  bool no_video = false;
  bool no_audio = false;
  bool cpu_only = false;

  for (std::size_t i = 1; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      ctx.write_stdout(
          "Usage: yacut export <draft.json> -o <out> [--workflow <id>] [--preset <id>]\n"
          "  [--width N] [--height N] [--fps N/D] [--bitrate N] [--lufs <target|none>]\n"
          "  [--in <ms>] [--out <ms>] [--no-video] [--no-audio] [--cpu]\n"
          "  [--subtitles burn|soft|none] [--subtitle-codec auto|mov_text|srt|ass|vtt]\n"
          "  [--subtitle-sidecar none|srt|vtt|ass] [--subtitle-tracks <id1,id2>]\n"
          "  [--resource-root <dir>] [--json]\n");
      return ExitCode::ok;
    } else if ((arg == "-o" || arg == "--output") && i + 1 < args.size()) {
      raw_output_path = args[++i];
    } else if (arg == "--workflow" && i + 1 < args.size()) {
      workflow_name = args[++i];
    } else if (arg == "--preset" && i + 1 < args.size()) {
      preset_name = args[++i];
    } else if (arg == "--width" && i + 1 < args.size()) {
      width = parse_integer<std::uint32_t>(args[++i]);
      if (!width.has_value() || *width == 0U) {
        return ctx.emit_error(json_any, "export", "invalid_argument", "invalid --width value",
                              ExitCode::usage_error);
      }
    } else if (arg == "--height" && i + 1 < args.size()) {
      height = parse_integer<std::uint32_t>(args[++i]);
      if (!height.has_value() || *height == 0U) {
        return ctx.emit_error(json_any, "export", "invalid_argument", "invalid --height value",
                              ExitCode::usage_error);
      }
    } else if (arg == "--fps" && i + 1 < args.size()) {
      fps = parse_fps(args[++i]);
      if (!fps.has_value()) {
        return ctx.emit_error(json_any, "export", "invalid_argument",
                              "invalid --fps value (expected N or N/D)", ExitCode::usage_error);
      }
    } else if (arg == "--bitrate" && i + 1 < args.size()) {
      bitrate = parse_integer<std::uint64_t>(args[++i]);
      if (!bitrate.has_value() || *bitrate == 0ULL) {
        return ctx.emit_error(json_any, "export", "invalid_argument", "invalid --bitrate value",
                              ExitCode::usage_error);
      }
    } else if (arg == "--lufs" && i + 1 < args.size()) {
      const std::string& raw_lufs = args[++i];
      if (raw_lufs == "none" || raw_lufs == "off") {
        lufs_override_set = true;
        lufs_override = std::nullopt;
      } else {
        double parsed_lufs = 0.0;
        if (!core::parse_finite_double(raw_lufs, parsed_lufs) || parsed_lufs > 0.0 ||
            parsed_lufs < -70.0) {
          return ctx.emit_error(
              json_any, "export", "invalid_argument",
              "invalid --lufs value (expected number in [-70, 0] or 'none')",
              ExitCode::usage_error);
        }
        lufs_override_set = true;
        lufs_override = static_cast<float>(parsed_lufs);
      }
    } else if (arg == "--in" && i + 1 < args.size()) {
      in_ms = parse_integer<std::int64_t>(args[++i]);
      if (!in_ms.has_value() || *in_ms < 0) {
        return ctx.emit_error(json_any, "export", "invalid_argument", "invalid --in value",
                              ExitCode::usage_error);
      }
    } else if (arg == "--out" && i + 1 < args.size()) {
      out_ms = parse_integer<std::int64_t>(args[++i]);
      if (!out_ms.has_value() || *out_ms < 0) {
        return ctx.emit_error(json_any, "export", "invalid_argument", "invalid --out value",
                              ExitCode::usage_error);
      }
    } else if (arg == "--no-video") {
      no_video = true;
    } else if (arg == "--no-audio") {
      no_audio = true;
    } else if (arg == "--cpu") {
      cpu_only = true;
    } else if (arg == "--subtitles" && i + 1 < args.size()) {
      subtitle_mode = parse_subtitle_mode(args[++i]);
      if (!subtitle_mode.has_value()) {
        return ctx.emit_error(json_any, "export", "invalid_argument",
                              "invalid --subtitles value (expected burn|soft|none)",
                              ExitCode::usage_error);
      }
    } else if (arg == "--subtitle-codec" && i + 1 < args.size()) {
      subtitle_codec = parse_subtitle_codec(args[++i]);
      if (!subtitle_codec.has_value()) {
        return ctx.emit_error(
            json_any, "export", "invalid_argument",
            "invalid --subtitle-codec value (expected auto|mov_text|srt|ass|vtt)",
            ExitCode::usage_error);
      }
    } else if (arg == "--subtitle-sidecar" && i + 1 < args.size()) {
      subtitle_sidecar = parse_subtitle_sidecar(args[++i]);
      if (!subtitle_sidecar.has_value()) {
        return ctx.emit_error(json_any, "export", "invalid_argument",
                              "invalid --subtitle-sidecar value (expected none|srt|vtt|ass)",
                              ExitCode::usage_error);
      }
    } else if (arg == "--subtitle-tracks" && i + 1 < args.size()) {
      subtitle_tracks = split_csv_ids(args[++i]);
    } else if (arg == "--resource-root" && i + 1 < args.size()) {
      raw_resource_root = args[++i];
    } else if (!arg.empty() && arg[0] == '-') {
      return ctx.emit_error(json_any, "export", "invalid_argument",
                            "unknown or incomplete option: " + arg, ExitCode::usage_error);
    } else if (raw_draft_path.empty()) {
      raw_draft_path = arg;
    } else {
      return ctx.emit_error(json_any, "export", "invalid_argument",
                            "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }

  if (raw_draft_path.empty() || raw_output_path.empty()) {
    return ctx.emit_error(json_mode, "export", "missing_argument",
                          "export requires <draft.json> and -o <out>", ExitCode::usage_error);
  }
  if (in_ms.has_value() && out_ms.has_value() && *out_ms > 0 && *out_ms <= *in_ms) {
    return ctx.emit_error(json_mode, "export", "invalid_argument",
                          "--out must be greater than --in", ExitCode::usage_error);
  }

  std::string path_err_code;
  std::string path_err_msg;
  const auto resolved_draft = ctx.resolve_path(raw_draft_path, path_err_code, path_err_msg);
  if (!resolved_draft.has_value()) {
    return ctx.emit_error(json_mode, "export", path_err_code, path_err_msg,
                          ExitCode::usage_error);
  }
  const auto resolved_output = ctx.resolve_path(raw_output_path, path_err_code, path_err_msg);
  if (!resolved_output.has_value()) {
    return ctx.emit_error(json_mode, "export", path_err_code, path_err_msg,
                          ExitCode::usage_error);
  }
  const std::string& draft_path = *resolved_draft;
  const std::string& output_path = *resolved_output;

  std::string resource_root;
  if (!raw_resource_root.empty()) {
    const auto resolved_root = ctx.resolve_path(raw_resource_root, path_err_code, path_err_msg);
    if (!resolved_root.has_value()) {
      return ctx.emit_error(json_mode, "export", path_err_code, path_err_msg,
                            ExitCode::usage_error);
    }
    resource_root = *resolved_root;
  }

  editor::EditorConfig editor_cfg{};
  if (!workflow_name.empty()) {
    const auto wf = editor::parse_workflow_preset(workflow_name);
    if (!wf.has_value()) {
      return ctx.emit_error(json_mode, "export", "invalid_preset",
                            "unknown workflow preset: " + workflow_name, ExitCode::usage_error);
    }
    editor_cfg = editor::make_editor_config(*wf);
  }
  if (cpu_only) {
    editor_cfg.prefer_gpu = false;
  }

  editor::ExportConfig export_cfg{};
  if (!preset_name.empty()) {
    const auto ep = editor::parse_export_preset(preset_name);
    if (!ep.has_value()) {
      return ctx.emit_error(json_mode, "export", "invalid_preset",
                            "unknown export preset: " + preset_name, ExitCode::usage_error);
    }
    export_cfg = editor::make_export_config(*ep, output_path);
  } else {
    export_cfg.output_path = output_path;
    export_cfg.container.format = infer_container_format(output_path);
  }

  if (width.has_value()) export_cfg.video.width = *width;
  if (height.has_value()) export_cfg.video.height = *height;
  if (fps.has_value()) export_cfg.video.fps = *fps;
  if (bitrate.has_value()) {
    export_cfg.video.rate_control.mode = hal::VideoRateControlMode::vbr;
    export_cfg.video.rate_control.target_bitrate_bps = *bitrate;
  }
  if (lufs_override_set) {
    export_cfg.audio.target_lufs = lufs_override;
  }
  if (in_ms.has_value()) export_cfg.export_in = std::chrono::milliseconds(*in_ms);
  if (out_ms.has_value()) export_cfg.export_out = std::chrono::milliseconds(*out_ms);
  if (no_video) {
    export_cfg.video.enabled = false;
    if (!subtitle_mode.has_value()) {
      export_cfg.subtitle.mode = editor::SubtitleExportMode::none;
    }
  }
  if (no_audio) export_cfg.audio.enabled = false;
  if (subtitle_mode.has_value()) export_cfg.subtitle.mode = *subtitle_mode;
  if (subtitle_codec.has_value()) export_cfg.subtitle.soft_codec = *subtitle_codec;
  if (subtitle_sidecar.has_value()) export_cfg.subtitle.sidecar_format = *subtitle_sidecar;
  if (subtitle_tracks.has_value()) export_cfg.subtitle.track_ids = *subtitle_tracks;

  if (ctx.is_cancelled()) {
    if (json_mode) {
      return emit_export_result(
          ctx, true, false,
          {{"error", {{"code", "cancelled"}, {"message", "export cancelled"}}}},
          ExitCode::cancelled);
    }
    ctx.write_stderr("Error [cancelled]: export cancelled\n");
    return ExitCode::cancelled;
  }

  std::string err_code;
  std::string err_msg;
  auto opened = open_draft_editor(draft_path, resource_root, editor_cfg, !cpu_only,
                                  err_code, err_msg);
  if (!opened.has_value()) {
    if (json_mode) {
      return emit_export_result(ctx, true, false,
                                {{"error", {{"code", err_code}, {"message", err_msg}}}},
                                ExitCode::runtime_error);
    }
    ctx.write_stderr("Error [" + err_code + "]: " + err_msg + "\n");
    return ExitCode::runtime_error;
  }

  editor::YACutEditor& ed = *opened->editor;
  editor::PreflightEnvironment env = editor::default_preflight_environment();
  env.canvas_width = ed.canvas_width();
  env.canvas_height = ed.canvas_height();
  env.has_overlapping_subtitle_tracks = detect_overlapping_subtitle_tracks(ed.document());

  const editor::PreflightReport preflight =
      editor::validate_preset_compatibility(editor_cfg, export_cfg, env);
  const json preflight_diag = serialize_diagnostics(preflight);
  json warnings_json = json::array();
  for (const std::string& w : ed.warnings()) {
    warnings_json.push_back(w);
  }
  for (const auto& d : preflight.diagnostics) {
    if (d.severity == editor::PreflightSeverity::warning) {
      warnings_json.push_back(d.code + ": " + d.message);
    }
  }

  if (preflight.has_errors()) {
    std::string first_err = "preflight compatibility check failed";
    for (const auto& d : preflight.diagnostics) {
      if (d.severity == editor::PreflightSeverity::error) {
        first_err = d.code + ": " + d.message;
        break;
      }
    }
    if (json_mode) {
      return emit_export_result(
          ctx, true, false,
          {
              {"error", {{"code", "preflight_failed"}, {"message", first_err}}},
              {"data", {{"diagnostics", preflight_diag}, {"warnings", warnings_json}}},
          },
          ExitCode::validation_error);
    }
    std::ostringstream err;
    err << "Preflight failed:\n";
    for (const auto& d : preflight.diagnostics) {
      if (d.severity == editor::PreflightSeverity::error) {
        err << "  [error] " << d.code << ": " << d.message << "\n";
      }
    }
    ctx.write_stderr(err.str());
    return ExitCode::validation_error;
  }

  const core::Status attach_st = ed.attach_exporter(export_cfg);
  if (!attach_st.ok()) {
    const std::string msg = std::string("failed to attach exporter: ") +
                            std::string(core::error_message(attach_st.error()));
    if (json_mode) {
      return emit_export_result(
          ctx, true, false,
          {{"error", {{"code", error_code_slug(attach_st.error())}, {"message", msg}}}},
          ExitCode::runtime_error);
    }
    ctx.write_stderr("Error [" + std::string(error_code_slug(attach_st.error())) + "]: " + msg +
                     "\n");
    return ExitCode::runtime_error;
  }

  auto on_progress = [&](const editor::ExportSnapshot& snap) {
    const std::int64_t pts_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(snap.exported_pts).count();
    if (json_mode) {
      const json evt = {
          {"event", "progress"},
          {"progress", snap.progress},
          {"frames", snap.committed_frames},
          {"pts_ms", pts_ms},
      };
      ctx.write_stdout(evt.dump() + "\n");
    } else {
      std::ostringstream line;
      line << "\rExporting: " << std::fixed << std::setprecision(1) << (snap.progress * 100.0)
           << "% (" << snap.committed_frames << " frames, " << pts_ms << " ms)";
      ctx.write_stderr(line.str());
    }
  };

  core::Status st{};
  editor::ExportSnapshot final_snap{};
  {
    // Keep all YACutEditor / YACutExporter calls strictly on this thread (thread-compatible
    // contract). CliCancelSource::cancel() only wakes our condvar — never blocks UI/callback
    // threads and never self-deadlocks if invoked from inside on_stdout / ProgressCallback.
    std::mutex wait_mu;
    std::condition_variable wait_cv;
    bool cancel_notified = false;
    {
      ScopedCancelHook cancel_hook(ctx.cancel_source(), [&]() {
        {
          std::lock_guard<std::mutex> lock(wait_mu);
          cancel_notified = true;
        }
        wait_cv.notify_all();
      });
      if (ctx.is_cancelled()) {
        st = core::ErrorCode::cancelled;
      } else {
        st = ed.exporter().start(on_progress);
        if (st.ok()) {
          while (ed.exporter().running()) {
            bool should_cancel = false;
            {
              std::unique_lock<std::mutex> lock(wait_mu);
              wait_cv.wait_for(lock, std::chrono::milliseconds(10),
                               [&]() { return cancel_notified || ctx.is_cancelled(); });
              should_cancel = cancel_notified || ctx.is_cancelled();
            }
            if (should_cancel) {
              st = ed.exporter().cancel();
              break;
            }
          }
          if (ed.exporter().running() || st.ok()) {
            const core::Status wait_st = ed.exporter().wait();
            if (st.ok()) {
              st = wait_st;
            }
          }
        }
      }
      final_snap = ed.exporter().snapshot();
    }
  }
  static_cast<void>(ed.detach_target());

  if (!json_mode) {
    ctx.write_stderr("\n");
  }

  if (final_snap.state == editor::ExportState::cancelled ||
      (!st.ok() && st.error() == core::ErrorCode::cancelled) ||
      (ctx.is_cancelled() && final_snap.state != editor::ExportState::completed)) {
    if (json_mode) {
      return emit_export_result(
          ctx, true, false,
          {{"error", {{"code", "cancelled"}, {"message", "export cancelled"}}}},
          ExitCode::cancelled);
    }
    ctx.write_stderr("Error [cancelled]: export cancelled\n");
    return ExitCode::cancelled;
  }

  if (!st.ok() || final_snap.state != editor::ExportState::completed) {
    const core::ErrorCode ec = !st.ok() ? st.error() : final_snap.error.error();
    const std::string msg =
        std::string("export failed: ") + std::string(core::error_message(ec));
    if (json_mode) {
      return emit_export_result(
          ctx, true, false,
          {{"error", {{"code", error_code_slug(ec)}, {"message", msg}}}},
          ExitCode::runtime_error);
    }
    ctx.write_stderr("Error [" + std::string(error_code_slug(ec)) + "]: " + msg + "\n");
    return ExitCode::runtime_error;
  }

  const std::int64_t export_dur_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(final_snap.export_duration).count();
  const json data = {
      {"output_path", output_path},
      {"bytes_written", final_snap.bytes_written},
      {"committed_frames", final_snap.committed_frames},
      {"total_frames", final_snap.total_frames},
      {"duration_ms", export_dur_ms},
      {"active_video_backend", final_snap.active_video_backend},
      {"active_audio_backend", final_snap.active_audio_backend},
      {"warnings", warnings_json},
      {"diagnostics", preflight_diag},
  };

  if (json_mode) {
    return emit_export_result(ctx, true, true, {{"data", data}}, ExitCode::ok);
  }

  std::ostringstream out;
  out << "Export completed: " << output_path << " (" << final_snap.bytes_written << " bytes, "
      << final_snap.committed_frames << " frames, video=" << final_snap.active_video_backend
      << ", audio=" << final_snap.active_audio_backend << ")\n";
  ctx.write_stdout(out.str());
  return ExitCode::ok;
}

}  // namespace yacut::cli
