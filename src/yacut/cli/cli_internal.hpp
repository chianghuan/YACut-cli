// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <charconv>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "yacut/cli/cli.hpp"
#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/error.hpp"
#include "yacut/draft/draft_validator.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/media_probe.hpp"
#include "yacut/editor/presets.hpp"
#include "yacut/hal/image_encoder.hpp"

namespace yacut::cli {

using nlohmann::json;

// ---- Synchronized scoped cancel hook (prevents cancel-vs-dtor UAF) ---------

class ScopedCancelHook {
 public:
  ScopedCancelHook(std::shared_ptr<CliCancelSource> source, std::function<void()> hook);
  ~ScopedCancelHook();

  ScopedCancelHook(const ScopedCancelHook&) = delete;
  ScopedCancelHook& operator=(const ScopedCancelHook&) = delete;

 private:
  std::shared_ptr<CliCancelSource> source_;
  std::uint64_t hook_id_ = 0;
};

// ---- Per-invocation isolated execution context -----------------------------

class CliContext {
 public:
  CliContext(CliResult& result, const CliRunOptions& options, std::string effective_working_dir,
             std::string effective_sandbox_root, bool effective_default_json,
             std::shared_ptr<CliCancelSource> cancel_source);

  void write_stdout(std::string_view text);
  void write_stderr(std::string_view text);

  bool is_cancelled() const noexcept;
  const std::shared_ptr<CliCancelSource>& cancel_source() const noexcept {
    return cancel_source_;
  }

  bool default_json() const noexcept { return default_json_; }
  bool effective_json(const std::vector<std::string>& args) const;

  const std::string& working_dir() const noexcept { return working_dir_; }
  const std::string& sandbox_root() const noexcept { return sandbox_root_; }

  // Resolve `raw_path` relative to `working_dir_` (without touching process cwd)
  // and enforce `sandbox_root_` containment if configured.
  std::optional<std::string> resolve_path(std::string_view raw_path, std::string& out_err_code,
                                          std::string& out_err_msg) const;

  void emit_json_ok(std::string_view command, const json& data);
  ExitCode emit_error(bool json_mode, std::string_view command, std::string_view code,
                      std::string_view message, ExitCode exit_code,
                      const std::optional<json>& extra_data = std::nullopt);
  ExitCode emit_cancelled(bool json_mode, std::string_view command);

 private:
  CliResult& result_;
  std::function<void(std::string_view)> on_stdout_;
  std::function<void(std::string_view)> on_stderr_;
  bool capture_output_ = true;
  std::string working_dir_;
  std::string sandbox_root_;
  bool default_json_ = false;
  std::shared_ptr<CliCancelSource> cancel_source_;
  mutable std::mutex io_mutex_;
};

// ---- Path & string utilities -----------------------------------------------

std::filesystem::path path_from_utf8(std::string_view utf8);
std::string utf8_from_path(const std::filesystem::path& path);
std::string to_lower_ascii(std::string_view text);
std::string file_extension_lower(std::string_view path_str);
bool is_json_file(std::string_view path_str);
std::string resolve_resource_root(std::string_view draft_path, const std::string& explicit_root);
std::optional<std::string> read_text_file(std::string_view path_str, std::string& err_msg);

template <typename IntT>
std::optional<IntT> parse_integer(std::string_view text) {
  if (text.empty()) {
    return std::nullopt;
  }
  IntT value = 0;
  const char* begin = text.data();
  const char* end = text.data() + text.size();
  const auto [ptr, ec] = std::from_chars(begin, end, value);
  if (ec != std::errc{} || ptr != end) {
    return std::nullopt;
  }
  return value;
}

std::optional<float> parse_float(std::string_view text);
std::optional<core::RationalFps> parse_fps(std::string_view text);
std::optional<std::pair<std::uint32_t, std::uint32_t>> parse_grid(std::string_view text);

struct RangeSpec {
  std::int64_t start_ms = 0;
  std::int64_t end_ms = 0;
  std::int64_t step_ms = 0;
};

std::optional<RangeSpec> parse_range(std::string_view text);
std::optional<hal::ImageEncodeFormat> parse_image_format(std::string_view fmt);
hal::ImageEncodeFormat infer_image_format(std::string_view output_path,
                                          hal::ImageEncodeFormat fallback);
std::string infer_container_format(std::string_view output_path);
bool has_json_flag(const std::vector<std::string>& args);

// ---- Enum stringification --------------------------------------------------

std::string_view media_kind_name(editor::MediaKind kind) noexcept;
std::string_view color_primaries_name(core::ColorPrimaries p) noexcept;
std::string_view transfer_name(core::TransferFunction t) noexcept;
std::string_view matrix_name(core::MatrixCoefficients m) noexcept;
std::string_view color_range_name(core::ColorRange r) noexcept;
std::string_view alpha_mode_name(core::AlphaMode a) noexcept;
std::string_view severity_name(editor::PreflightSeverity s) noexcept;
std::string_view validation_severity_name(draft::ValidationSeverity s) noexcept;
std::string_view error_code_slug(core::ErrorCode code) noexcept;

json serialize_diagnostics(const editor::PreflightReport& report);
void validate_bundled_font_glyphs(std::string_view raw_draft_json, const draft::DraftDocument& doc,
                                  const std::string& resource_root, bool check_burn_in_subtitles,
                                  bool strict_portable, const editor::EditorConfig& editor_cfg,
                                  json& issues, json& errors, json& warnings);

// ---- Platform backend registration & draft editor opener -------------------

void register_platform_backends(core::BackendRegistry& registry);

struct OpenedDraftEditor {
  std::unique_ptr<editor::YACutEditor> editor;
  std::string resource_root;
};

std::optional<OpenedDraftEditor> open_draft_editor(
    std::string_view draft_path, const std::string& explicit_resource_root,
    editor::EditorConfig editor_cfg, bool register_hw, std::string& out_err_code,
    std::string& out_err_msg);

// ---- Top-level dispatch & subcommand entrypoints ---------------------------

ExitCode dispatch_cli(CliContext& ctx, const std::vector<std::string>& args);

void print_usage(CliContext& ctx);
ExitCode cmd_version(CliContext& ctx, const std::vector<std::string>& args);
ExitCode cmd_doctor(CliContext& ctx, const std::vector<std::string>& args);
ExitCode cmd_presets(CliContext& ctx, const std::vector<std::string>& args);
ExitCode cmd_probe(CliContext& ctx, const std::vector<std::string>& args);
ExitCode cmd_inspect_video(CliContext& ctx, const std::vector<std::string>& args);
ExitCode cmd_extract_audio(CliContext& ctx, const std::vector<std::string>& args);
ExitCode cmd_validate(CliContext& ctx, const std::vector<std::string>& args);
ExitCode cmd_export(CliContext& ctx, const std::vector<std::string>& args);
ExitCode cmd_audio(CliContext& ctx, const std::vector<std::string>& args);
ExitCode cmd_history(CliContext& ctx, const std::vector<std::string>& args);
ExitCode cmd_undo(CliContext& ctx, const std::vector<std::string>& args);
ExitCode cmd_redo(CliContext& ctx, const std::vector<std::string>& args);
ExitCode cmd_color(CliContext& ctx, const std::vector<std::string>& args);
ExitCode cmd_effect(CliContext& ctx, const std::vector<std::string>& args);

}  // namespace yacut::cli
