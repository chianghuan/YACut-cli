// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <charconv>
#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "cli_commands.hpp"
#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/error.hpp"
#include "yacut/draft/draft_validator.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/media_probe.hpp"
#include "yacut/editor/presets.hpp"
#include "yacut/hal/image_encoder.hpp"

namespace yacut::cli {

using nlohmann::json;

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

// ---- Unified JSON / text emission ------------------------------------------

void emit_json_ok(std::string_view command, const json& data);
ExitCode emit_error(bool json_mode, std::string_view command, std::string_view code,
                    std::string_view message, ExitCode exit_code,
                    const std::optional<json>& extra_data = std::nullopt);
json serialize_diagnostics(const editor::PreflightReport& report);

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

// ---- Subcommand entrypoints ------------------------------------------------

void print_usage(std::ostream& out);
ExitCode cmd_version(const std::vector<std::string>& args);
ExitCode cmd_doctor(const std::vector<std::string>& args);
ExitCode cmd_presets(const std::vector<std::string>& args);
ExitCode cmd_probe(const std::vector<std::string>& args);
ExitCode cmd_inspect_video(const std::vector<std::string>& args);
ExitCode cmd_extract_audio(const std::vector<std::string>& args);
ExitCode cmd_validate(const std::vector<std::string>& args);
ExitCode cmd_export(const std::vector<std::string>& args);
ExitCode cmd_audio(const std::vector<std::string>& args);

}  // namespace yacut::cli
