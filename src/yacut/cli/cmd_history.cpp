// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "cli_internal.hpp"

#include <cstdint>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/draft/draft_history.hpp"

namespace yacut::cli {
namespace {

json serialize_history_entries(const std::vector<draft::DraftHistoryEntry>& entries) {
  json arr = json::array();
  for (const auto& e : entries) {
    arr.push_back({
        {"rev", e.rev},
        {"file", e.file},
        {"ts", e.ts},
        {"sha256", e.sha256},
        {"trigger", e.trigger},
        {"change_level", e.change_level},
        {"note", e.note},
        {"asset_count", e.assets.size()},
    });
  }
  return arr;
}

json build_drift_warnings(const std::vector<std::string>& drifted) {
  json warnings = json::array();
  for (const auto& rel : drifted) {
    warnings.push_back(
        "External asset changed or missing since snapshot: " + rel +
        " (draft.json was restored, but external media/effect files are not rolled back).");
  }
  return warnings;
}

ExitCode emit_restore_result(CliContext& ctx, bool json_mode, std::string_view command,
                             const std::string& draft_path,
                             const draft::HistoryRestoreResult& res) {
  if (json_mode) {
    ctx.emit_json_ok(command, {
                                  {"draft_path", draft_path},
                                  {"from_rev", res.from_rev},
                                  {"to_rev", res.to_rev},
                                  {"note", res.note},
                                  {"auto_saved_external", res.auto_saved_external},
                                  {"drifted_assets", res.drifted_assets},
                                  {"warnings", build_drift_warnings(res.drifted_assets)},
                              });
    return ExitCode::ok;
  }

  std::ostringstream out;
  out << "Restored " << draft_path << ": r" << res.from_rev << " -> r" << res.to_rev;
  if (!res.note.empty()) {
    out << " (" << res.note << ")";
  }
  out << "\n";
  if (res.auto_saved_external) {
    out << "  Note: auto-saved uncommitted external draft changes before restoring.\n";
  }
  for (const auto& rel : res.drifted_assets) {
    out << "  Warning: external asset drifted/missing since snapshot: " << rel << "\n";
  }
  ctx.write_stdout(out.str());
  return ExitCode::ok;
}

ExitCode cmd_history_list(CliContext& ctx, const std::vector<std::string>& args) {
  const bool json_any = ctx.effective_json(args);
  bool json_mode = ctx.default_json();
  std::string raw_draft;
  std::size_t limit = draft::DraftHistoryStore::kDefaultMaxEntries;

  for (std::size_t i = 2; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      ctx.write_stdout("Usage: yacut history list <draft.json> [--limit N] [--json]\n");
      return ExitCode::ok;
    } else if (arg == "--limit" && i + 1 < args.size()) {
      const auto v = parse_integer<std::size_t>(args[++i]);
      if (!v.has_value() || *v == 0U) {
        return ctx.emit_error(json_any, "history list", "invalid_argument",
                              "invalid --limit (expected positive integer)", ExitCode::usage_error);
      }
      limit = *v;
    } else if (!arg.empty() && arg[0] == '-') {
      return ctx.emit_error(json_any, "history list", "invalid_argument",
                            "unknown or incomplete option: " + arg, ExitCode::usage_error);
    } else if (raw_draft.empty()) {
      raw_draft = arg;
    } else {
      return ctx.emit_error(json_any, "history list", "invalid_argument",
                            "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }
  if (raw_draft.empty()) {
    return ctx.emit_error(json_mode, "history list", "missing_argument",
                          "missing required <draft.json> argument", ExitCode::usage_error);
  }
  std::string ec_code, ec_msg;
  const auto resolved = ctx.resolve_path(raw_draft, ec_code, ec_msg);
  if (!resolved.has_value()) {
    return ctx.emit_error(json_mode, "history list", ec_code, ec_msg, ExitCode::usage_error);
  }
  const auto res = draft::DraftHistoryStore::list(*resolved, limit);
  if (!res) {
    return ctx.emit_error(json_mode, "history list", error_code_slug(res.error()),
                          std::string("failed to read history: ") +
                              std::string(core::error_message(res.error())),
                          ExitCode::runtime_error);
  }
  const auto& lr = res.value();
  if (json_mode) {
    ctx.emit_json_ok("history list", {
                                         {"draft_path", *resolved},
                                         {"history_dir", draft::DraftHistoryStore::history_dir_for(*resolved)},
                                         {"cursor", lr.cursor},
                                         {"max_entries", lr.max_entries},
                                         {"can_undo", lr.can_undo},
                                         {"can_redo", lr.can_redo},
                                         {"entries", serialize_history_entries(lr.entries)},
                                     });
    return ExitCode::ok;
  }
  std::ostringstream out;
  out << "History for " << *resolved << " (cursor=r" << lr.cursor
      << ", can_undo=" << (lr.can_undo ? "true" : "false")
      << ", can_redo=" << (lr.can_redo ? "true" : "false") << "):\n";
  for (const auto& e : lr.entries) {
    out << (e.rev == lr.cursor ? " * " : "   ") << "r" << e.rev << " [" << e.trigger << "/"
        << e.change_level << "] " << e.ts << "  " << e.note << "\n";
  }
  ctx.write_stdout(out.str());
  return ExitCode::ok;
}

ExitCode cmd_history_save(CliContext& ctx, const std::vector<std::string>& args) {
  const bool json_any = ctx.effective_json(args);
  bool json_mode = ctx.default_json();
  std::string raw_draft;
  std::string raw_root;
  std::string note;

  for (std::size_t i = 2; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      ctx.write_stdout(
          "Usage: yacut history save <draft.json> [--note \"...\"] [--resource-root <dir>] [--json]\n");
      return ExitCode::ok;
    } else if (arg == "--note" && i + 1 < args.size()) {
      note = args[++i];
    } else if (arg == "--resource-root" && i + 1 < args.size()) {
      raw_root = args[++i];
    } else if (!arg.empty() && arg[0] == '-') {
      return ctx.emit_error(json_any, "history save", "invalid_argument",
                            "unknown or incomplete option: " + arg, ExitCode::usage_error);
    } else if (raw_draft.empty()) {
      raw_draft = arg;
    } else {
      return ctx.emit_error(json_any, "history save", "invalid_argument",
                            "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }
  if (raw_draft.empty()) {
    return ctx.emit_error(json_mode, "history save", "missing_argument",
                          "missing required <draft.json> argument", ExitCode::usage_error);
  }
  std::string ec_code, ec_msg;
  const auto resolved = ctx.resolve_path(raw_draft, ec_code, ec_msg);
  if (!resolved.has_value()) {
    return ctx.emit_error(json_mode, "history save", ec_code, ec_msg, ExitCode::usage_error);
  }
  std::string explicit_root;
  if (!raw_root.empty()) {
    const auto rr = ctx.resolve_path(raw_root, ec_code, ec_msg);
    if (!rr.has_value()) {
      return ctx.emit_error(json_mode, "history save", ec_code, ec_msg, ExitCode::usage_error);
    }
    explicit_root = *rr;
  }
  const std::string res_root = resolve_resource_root(*resolved, explicit_root);
  const auto res = draft::DraftHistoryStore::record_snapshot(*resolved, res_root, "manual", note);
  if (!res) {
    return ctx.emit_error(json_mode, "history save", error_code_slug(res.error()),
                          std::string("failed to save snapshot: ") +
                              std::string(core::error_message(res.error())),
                          ExitCode::runtime_error);
  }
  const auto& rr = res.value();
  if (json_mode) {
    ctx.emit_json_ok("history save", {
                                         {"draft_path", *resolved},
                                         {"recorded", rr.recorded},
                                         {"rev", rr.rev},
                                         {"note", rr.note},
                                         {"sha256", rr.sha256},
                                     });
    return ExitCode::ok;
  }
  std::ostringstream out;
  if (rr.recorded) {
    out << "Saved snapshot r" << rr.rev << " (" << rr.note << ") for " << *resolved << "\n";
  } else {
    out << "Unchanged since r" << rr.rev << " (deduped, no new snapshot)\n";
  }
  ctx.write_stdout(out.str());
  return ExitCode::ok;
}

ExitCode cmd_history_restore(CliContext& ctx, const std::vector<std::string>& args) {
  const bool json_any = ctx.effective_json(args);
  bool json_mode = ctx.default_json();
  std::string raw_draft;
  std::string raw_root;
  std::optional<std::uint64_t> rev;

  for (std::size_t i = 2; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      ctx.write_stdout(
          "Usage: yacut history restore <draft.json> --rev <N> [--resource-root <dir>] [--json]\n");
      return ExitCode::ok;
    } else if (arg == "--rev" && i + 1 < args.size()) {
      rev = parse_integer<std::uint64_t>(args[++i]);
      if (!rev.has_value() || *rev == 0U) {
        return ctx.emit_error(json_any, "history restore", "invalid_argument",
                              "invalid --rev (expected positive revision number)",
                              ExitCode::usage_error);
      }
    } else if (arg == "--resource-root" && i + 1 < args.size()) {
      raw_root = args[++i];
    } else if (!arg.empty() && arg[0] == '-') {
      return ctx.emit_error(json_any, "history restore", "invalid_argument",
                            "unknown or incomplete option: " + arg, ExitCode::usage_error);
    } else if (raw_draft.empty()) {
      raw_draft = arg;
    } else {
      return ctx.emit_error(json_any, "history restore", "invalid_argument",
                            "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }
  if (raw_draft.empty() || !rev.has_value()) {
    return ctx.emit_error(json_mode, "history restore", "missing_argument",
                          "history restore requires <draft.json> and --rev <N>",
                          ExitCode::usage_error);
  }
  std::string ec_code, ec_msg;
  const auto resolved = ctx.resolve_path(raw_draft, ec_code, ec_msg);
  if (!resolved.has_value()) {
    return ctx.emit_error(json_mode, "history restore", ec_code, ec_msg, ExitCode::usage_error);
  }
  std::string explicit_root;
  if (!raw_root.empty()) {
    const auto rr = ctx.resolve_path(raw_root, ec_code, ec_msg);
    if (!rr.has_value()) {
      return ctx.emit_error(json_mode, "history restore", ec_code, ec_msg, ExitCode::usage_error);
    }
    explicit_root = *rr;
  }
  const std::string res_root = resolve_resource_root(*resolved, explicit_root);
  const auto res = draft::DraftHistoryStore::restore(*resolved, res_root, *rev);
  if (!res) {
    return ctx.emit_error(json_mode, "history restore", error_code_slug(res.error()),
                          std::string("failed to restore revision: ") +
                              std::string(core::error_message(res.error())),
                          ExitCode::runtime_error);
  }
  return emit_restore_result(ctx, json_mode, "history restore", *resolved, res.value());
}

ExitCode cmd_history_clear(CliContext& ctx, const std::vector<std::string>& args) {
  const bool json_any = ctx.effective_json(args);
  bool json_mode = ctx.default_json();
  std::string raw_draft;

  for (std::size_t i = 2; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      ctx.write_stdout("Usage: yacut history clear <draft.json> [--json]\n");
      return ExitCode::ok;
    } else if (!arg.empty() && arg[0] == '-') {
      return ctx.emit_error(json_any, "history clear", "invalid_argument",
                            "unknown option: " + arg, ExitCode::usage_error);
    } else if (raw_draft.empty()) {
      raw_draft = arg;
    } else {
      return ctx.emit_error(json_any, "history clear", "invalid_argument",
                            "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }
  if (raw_draft.empty()) {
    return ctx.emit_error(json_mode, "history clear", "missing_argument",
                          "missing required <draft.json> argument", ExitCode::usage_error);
  }
  std::string ec_code, ec_msg;
  const auto resolved = ctx.resolve_path(raw_draft, ec_code, ec_msg);
  if (!resolved.has_value()) {
    return ctx.emit_error(json_mode, "history clear", ec_code, ec_msg, ExitCode::usage_error);
  }
  const core::Status st = draft::DraftHistoryStore::clear(*resolved);
  if (!st.ok()) {
    return ctx.emit_error(json_mode, "history clear", error_code_slug(st.error()),
                          std::string("failed to clear history: ") +
                              std::string(core::error_message(st.error())),
                          ExitCode::runtime_error);
  }
  if (json_mode) {
    ctx.emit_json_ok("history clear", {{"draft_path", *resolved}, {"cleared", true}});
  } else {
    ctx.write_stdout("Cleared history for " + *resolved + "\n");
  }
  return ExitCode::ok;
}

ExitCode cmd_undo_or_redo(CliContext& ctx, const std::vector<std::string>& args, bool is_redo) {
  const std::string_view cmd_name = is_redo ? "redo" : "undo";
  const bool json_any = ctx.effective_json(args);
  bool json_mode = ctx.default_json();
  std::string raw_draft;
  std::string raw_root;
  std::size_t steps = 1U;

  for (std::size_t i = 1; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      ctx.write_stdout("Usage: yacut " + std::string(cmd_name) +
                       " <draft.json> [--steps N] [--resource-root <dir>] [--json]\n");
      return ExitCode::ok;
    } else if (arg == "--steps" && i + 1 < args.size()) {
      const auto v = parse_integer<std::size_t>(args[++i]);
      if (!v.has_value() || *v == 0U) {
        return ctx.emit_error(json_any, cmd_name, "invalid_argument",
                              "invalid --steps (expected positive integer)", ExitCode::usage_error);
      }
      steps = *v;
    } else if (arg == "--resource-root" && i + 1 < args.size()) {
      raw_root = args[++i];
    } else if (!arg.empty() && arg[0] == '-') {
      return ctx.emit_error(json_any, cmd_name, "invalid_argument",
                            "unknown or incomplete option: " + arg, ExitCode::usage_error);
    } else if (raw_draft.empty()) {
      raw_draft = arg;
    } else {
      return ctx.emit_error(json_any, cmd_name, "invalid_argument",
                            "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }
  if (raw_draft.empty()) {
    return ctx.emit_error(json_mode, cmd_name, "missing_argument",
                          "missing required <draft.json> argument", ExitCode::usage_error);
  }
  std::string ec_code, ec_msg;
  const auto resolved = ctx.resolve_path(raw_draft, ec_code, ec_msg);
  if (!resolved.has_value()) {
    return ctx.emit_error(json_mode, cmd_name, ec_code, ec_msg, ExitCode::usage_error);
  }
  std::string explicit_root;
  if (!raw_root.empty()) {
    const auto rr = ctx.resolve_path(raw_root, ec_code, ec_msg);
    if (!rr.has_value()) {
      return ctx.emit_error(json_mode, cmd_name, ec_code, ec_msg, ExitCode::usage_error);
    }
    explicit_root = *rr;
  }
  const std::string res_root = resolve_resource_root(*resolved, explicit_root);
  const auto res = is_redo ? draft::DraftHistoryStore::redo(*resolved, res_root, steps)
                           : draft::DraftHistoryStore::undo(*resolved, res_root, steps);
  if (!res) {
    return ctx.emit_error(json_mode, cmd_name, error_code_slug(res.error()),
                          std::string("failed to ") + std::string(cmd_name) + ": " +
                              std::string(core::error_message(res.error())),
                          ExitCode::runtime_error);
  }
  return emit_restore_result(ctx, json_mode, cmd_name, *resolved, res.value());
}

}  // namespace

ExitCode cmd_history(CliContext& ctx, const std::vector<std::string>& args) {
  const bool json_mode = ctx.effective_json(args);
  if (args.size() < 2) {
    return ctx.emit_error(json_mode, "history", "missing_argument",
                          "missing history subcommand (expected: list | save | restore | clear)",
                          ExitCode::usage_error);
  }
  if (args[1] == "--help" || args[1] == "-h") {
    ctx.write_stdout(
        "Usage:\n"
        "  yacut history list <draft.json> [--limit N] [--json]\n"
        "  yacut history save <draft.json> [--note \"...\"] [--resource-root <dir>] [--json]\n"
        "  yacut history restore <draft.json> --rev <N> [--resource-root <dir>] [--json]\n"
        "  yacut history clear <draft.json> [--json]\n");
    return ExitCode::ok;
  }
  if (args[1] == "list") {
    return cmd_history_list(ctx, args);
  }
  if (args[1] == "save") {
    return cmd_history_save(ctx, args);
  }
  if (args[1] == "restore") {
    return cmd_history_restore(ctx, args);
  }
  if (args[1] == "clear") {
    return cmd_history_clear(ctx, args);
  }
  return ctx.emit_error(json_mode, "history", "invalid_argument",
                        "unknown history subcommand: " + args[1], ExitCode::usage_error);
}

ExitCode cmd_undo(CliContext& ctx, const std::vector<std::string>& args) {
  return cmd_undo_or_redo(ctx, args, /*is_redo=*/false);
}

ExitCode cmd_redo(CliContext& ctx, const std::vector<std::string>& args) {
  return cmd_undo_or_redo(ctx, args, /*is_redo=*/true);
}

}  // namespace yacut::cli
