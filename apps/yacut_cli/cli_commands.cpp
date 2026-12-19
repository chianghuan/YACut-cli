// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "cli_commands.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/version.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/draft/draft_loader.hpp"
#include "yacut/draft/draft_path.hpp"
#include "yacut/draft/draft_validator.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/exporter.hpp"
#include "yacut/editor/grabber.hpp"
#include "yacut/editor/media_audio_analyze.hpp"
#include "yacut/editor/media_extract.hpp"
#include "yacut/editor/media_grabber.hpp"
#include "yacut/editor/media_probe.hpp"
#include "yacut/editor/presets.hpp"
#include "yacut/hal/image_encoder.hpp"

#if defined(YACUT_CLI_HAS_WINDOWS_BACKENDS)
#include "yacut/platform/windows/windows_backends.hpp"
#elif defined(YACUT_CLI_HAS_APPLE_BACKENDS)
#include "yacut/platform/apple/apple_backends.hpp"
#elif defined(YACUT_CLI_HAS_LINUX_BACKENDS)
#include "yacut/platform/linux/linux_backends.hpp"
#endif

namespace yacut::cli {
namespace {

using nlohmann::json;

// ---- Path & string utilities -----------------------------------------------

std::filesystem::path path_from_utf8(std::string_view utf8) {
  std::u8string encoded(utf8.size(), u8'\0');
  for (std::size_t i = 0; i < utf8.size(); ++i) {
    encoded[i] = static_cast<char8_t>(static_cast<unsigned char>(utf8[i]));
  }
  return std::filesystem::path(encoded);
}

std::string utf8_from_path(const std::filesystem::path& path) {
  const std::u8string encoded = path.u8string();
  std::string out(encoded.size(), '\0');
  for (std::size_t i = 0; i < encoded.size(); ++i) {
    out[i] = static_cast<char>(encoded[i]);
  }
  return out;
}

std::string to_lower_ascii(std::string_view text) {
  std::string out(text);
  for (char& ch : out) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return out;
}

std::string file_extension_lower(std::string_view path_str) {
  return to_lower_ascii(utf8_from_path(path_from_utf8(path_str).extension()));
}

bool is_json_file(std::string_view path_str) {
  return file_extension_lower(path_str) == ".json";
}

std::string resolve_resource_root(std::string_view draft_path,
                                  const std::string& explicit_root) {
  if (!explicit_root.empty()) {
    return explicit_root;
  }
  std::error_code ec;
  const std::filesystem::path abs = std::filesystem::absolute(path_from_utf8(draft_path), ec);
  const std::filesystem::path parent =
      ec ? path_from_utf8(draft_path).parent_path() : abs.parent_path();
  return parent.empty() ? std::string(".") : utf8_from_path(parent);
}

std::optional<std::string> read_text_file(std::string_view path_str, std::string& err_msg) {
  const std::filesystem::path fs_path = path_from_utf8(path_str);
  std::error_code ec;
  if (!std::filesystem::is_regular_file(fs_path, ec) || ec) {
    err_msg = "file not found or not a regular file: " + std::string(path_str);
    return std::nullopt;
  }
  std::ifstream input(fs_path, std::ios::binary);
  if (!input.is_open()) {
    err_msg = "failed to open file: " + std::string(path_str);
    return std::nullopt;
  }
  std::string content((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
  if (input.bad()) {
    err_msg = "failed to read file: " + std::string(path_str);
    return std::nullopt;
  }
  return content;
}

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

std::optional<float> parse_float(std::string_view text) {
  if (text.empty() || std::isspace(static_cast<unsigned char>(text.front())) != 0) {
    return std::nullopt;
  }
  const std::string buf(text);
  char* end = nullptr;
  const float val = std::strtof(buf.c_str(), &end);
  if (end != buf.c_str() + buf.size() || !std::isfinite(val)) {
    return std::nullopt;
  }
  return val;
}

std::optional<core::RationalFps> parse_fps(std::string_view text) {
  const std::size_t slash = text.find('/');
  if (slash == std::string_view::npos) {
    const auto num = parse_integer<std::uint32_t>(text);
    if (!num.has_value() || *num == 0U) {
      return std::nullopt;
    }
    return core::RationalFps{*num, 1U};
  }
  const auto num = parse_integer<std::uint32_t>(text.substr(0, slash));
  const auto den = parse_integer<std::uint32_t>(text.substr(slash + 1));
  if (!num.has_value() || !den.has_value() || *num == 0U || *den == 0U) {
    return std::nullopt;
  }
  return core::RationalFps{*num, *den};
}

std::optional<std::pair<std::uint32_t, std::uint32_t>> parse_grid(std::string_view text) {
  const std::size_t sep = text.find_first_of("xX");
  if (sep == std::string_view::npos) {
    return std::nullopt;
  }
  const auto cols = parse_integer<std::uint32_t>(text.substr(0, sep));
  const auto rows = parse_integer<std::uint32_t>(text.substr(sep + 1));
  if (!cols.has_value() || !rows.has_value() || *cols == 0U || *rows == 0U) {
    return std::nullopt;
  }
  return std::pair<std::uint32_t, std::uint32_t>{*cols, *rows};
}

struct RangeSpec {
  std::int64_t start_ms = 0;
  std::int64_t end_ms = 0;
  std::int64_t step_ms = 0;
};

std::optional<RangeSpec> parse_range(std::string_view text) {
  const std::size_t first = text.find(':');
  if (first == std::string_view::npos) {
    return std::nullopt;
  }
  const std::size_t second = text.find(':', first + 1);
  if (second == std::string_view::npos) {
    return std::nullopt;
  }
  const auto start_ms = parse_integer<std::int64_t>(text.substr(0, first));
  const auto end_ms = parse_integer<std::int64_t>(text.substr(first + 1, second - first - 1));
  const auto step_ms = parse_integer<std::int64_t>(text.substr(second + 1));
  if (!start_ms.has_value() || !end_ms.has_value() || !step_ms.has_value()) {
    return std::nullopt;
  }
  if (*start_ms < 0 || *end_ms < *start_ms || *step_ms <= 0) {
    return std::nullopt;
  }
  return RangeSpec{*start_ms, *end_ms, *step_ms};
}

std::optional<hal::ImageEncodeFormat> parse_image_format(std::string_view fmt) {
  const std::string lower = to_lower_ascii(fmt);
  if (lower == "png") {
    return hal::ImageEncodeFormat::png;
  }
  if (lower == "jpg" || lower == "jpeg") {
    return hal::ImageEncodeFormat::jpeg;
  }
  if (lower == "webp") {
    return hal::ImageEncodeFormat::webp;
  }
  if (lower == "bmp") {
    return hal::ImageEncodeFormat::bmp;
  }
  return std::nullopt;
}

hal::ImageEncodeFormat infer_image_format(std::string_view output_path,
                                          hal::ImageEncodeFormat fallback) {
  const std::string ext = file_extension_lower(output_path);
  if (ext == ".png") {
    return hal::ImageEncodeFormat::png;
  }
  if (ext == ".jpg" || ext == ".jpeg") {
    return hal::ImageEncodeFormat::jpeg;
  }
  if (ext == ".webp") {
    return hal::ImageEncodeFormat::webp;
  }
  if (ext == ".bmp") {
    return hal::ImageEncodeFormat::bmp;
  }
  return fallback;
}

std::string infer_container_format(std::string_view output_path) {
  const std::string ext = file_extension_lower(output_path);
  if (ext == ".mov") return "mov";
  if (ext == ".mkv") return "mkv";
  if (ext == ".webm") return "webm";
  if (ext == ".m4a") return "m4a";
  if (ext == ".mp3") return "mp3";
  if (ext == ".wav") return "wav";
  return "mp4";
}

bool has_json_flag(const std::vector<std::string>& args) {
  return std::find(args.begin(), args.end(), "--json") != args.end();
}

// ---- Enum stringification --------------------------------------------------

std::string_view media_kind_name(editor::MediaKind kind) noexcept {
  switch (kind) {
    case editor::MediaKind::video:
      return "video";
    case editor::MediaKind::audio:
      return "audio";
    case editor::MediaKind::image:
      return "image";
    case editor::MediaKind::unknown:
      return "unknown";
  }
  return "unknown";
}

std::string_view color_primaries_name(core::ColorPrimaries p) noexcept {
  switch (p) {
    case core::ColorPrimaries::unspecified: return "unspecified";
    case core::ColorPrimaries::bt709: return "bt709";
    case core::ColorPrimaries::bt601: return "bt601";
    case core::ColorPrimaries::display_p3: return "display_p3";
    case core::ColorPrimaries::bt2020: return "bt2020";
    case core::ColorPrimaries::aces_ap0: return "aces_ap0";
    case core::ColorPrimaries::aces_ap1: return "aces_ap1";
    case core::ColorPrimaries::s_gamut3_cine: return "s_gamut3_cine";
    case core::ColorPrimaries::arri_wide_gamut3: return "arri_wide_gamut3";
    case core::ColorPrimaries::arri_wide_gamut4: return "arri_wide_gamut4";
    case core::ColorPrimaries::red_wide_gamut_rgb: return "red_wide_gamut_rgb";
    case core::ColorPrimaries::dji_d_gamut: return "dji_d_gamut";
  }
  return "unspecified";
}

std::string_view transfer_name(core::TransferFunction t) noexcept {
  switch (t) {
    case core::TransferFunction::unspecified: return "unspecified";
    case core::TransferFunction::sdr: return "sdr";
    case core::TransferFunction::srgb: return "srgb";
    case core::TransferFunction::linear: return "linear";
    case core::TransferFunction::pq: return "pq";
    case core::TransferFunction::hlg: return "hlg";
    case core::TransferFunction::aces_cc: return "aces_cc";
    case core::TransferFunction::aces_cct: return "aces_cct";
    case core::TransferFunction::apple_log: return "apple_log";
    case core::TransferFunction::s_log3: return "s_log3";
    case core::TransferFunction::arri_logc3: return "arri_logc3";
    case core::TransferFunction::arri_logc4: return "arri_logc4";
    case core::TransferFunction::canon_log2: return "canon_log2";
    case core::TransferFunction::v_log: return "v_log";
    case core::TransferFunction::d_log: return "d_log";
  }
  return "unspecified";
}

std::string_view matrix_name(core::MatrixCoefficients m) noexcept {
  switch (m) {
    case core::MatrixCoefficients::identity: return "identity";
    case core::MatrixCoefficients::bt709: return "bt709";
    case core::MatrixCoefficients::bt601: return "bt601";
    case core::MatrixCoefficients::bt2020_ncl: return "bt2020_ncl";
    case core::MatrixCoefficients::smpte2085: return "smpte2085";
    case core::MatrixCoefficients::unspecified: return "unspecified";
  }
  return "unspecified";
}

std::string_view color_range_name(core::ColorRange r) noexcept {
  switch (r) {
    case core::ColorRange::unspecified: return "unspecified";
    case core::ColorRange::limited: return "limited";
    case core::ColorRange::full: return "full";
  }
  return "unspecified";
}

std::string_view alpha_mode_name(core::AlphaMode a) noexcept {
  switch (a) {
    case core::AlphaMode::straight: return "straight";
    case core::AlphaMode::premultiplied: return "premultiplied";
  }
  return "straight";
}

std::string_view severity_name(editor::PreflightSeverity s) noexcept {
  switch (s) {
    case editor::PreflightSeverity::info: return "info";
    case editor::PreflightSeverity::warning: return "warning";
    case editor::PreflightSeverity::error: return "error";
  }
  return "info";
}

std::string_view validation_severity_name(draft::ValidationSeverity s) noexcept {
  switch (s) {
    case draft::ValidationSeverity::info: return "info";
    case draft::ValidationSeverity::warning: return "warning";
    case draft::ValidationSeverity::error: return "error";
  }
  return "error";
}

std::string_view error_code_slug(core::ErrorCode code) noexcept {
  switch (code) {
    case core::ErrorCode::none: return "ok";
    case core::ErrorCode::invalid_argument: return "invalid_argument";
    case core::ErrorCode::not_ready: return "not_ready";
    case core::ErrorCode::shutting_down: return "shutting_down";
    case core::ErrorCode::no_slot: return "no_slot";
    case core::ErrorCode::cancelled: return "cancelled";
    case core::ErrorCode::timeout: return "timeout";
    case core::ErrorCode::duplicate_registration: return "duplicate_registration";
    case core::ErrorCode::not_registered: return "not_registered";
    case core::ErrorCode::backend_creation_failed: return "backend_creation_failed";
    case core::ErrorCode::decode_failed: return "decode_failed";
    case core::ErrorCode::unsupported_format: return "unsupported_format";
    case core::ErrorCode::missing_parameter_sets: return "missing_parameter_sets";
    case core::ErrorCode::encode_failed: return "encode_failed";
    case core::ErrorCode::render_failed: return "render_failed";
    case core::ErrorCode::audio_failed: return "audio_failed";
    case core::ErrorCode::audio_encode_failed: return "audio_encode_failed";
    case core::ErrorCode::audio_encode_config_unsupported: return "audio_encode_config_unsupported";
    case core::ErrorCode::sync_failed: return "sync_failed";
    case core::ErrorCode::container_open_failed: return "container_open_failed";
    case core::ErrorCode::container_seek_failed: return "container_seek_failed";
    case core::ErrorCode::container_read_failed: return "container_read_failed";
    case core::ErrorCode::container_write_failed: return "container_write_failed";
    case core::ErrorCode::mux_pts_not_monotonic: return "mux_pts_not_monotonic";
    case core::ErrorCode::container_eof: return "container_eof";
  }
  return "unknown_error";
}

// ---- Unified JSON / text emission ------------------------------------------

void emit_json_ok(std::string_view command, const json& data) {
  const json envelope = {
      {"ok", true},
      {"command", command},
      {"data", data},
  };
  std::cout << envelope.dump() << "\n";
  std::cout.flush();
}

ExitCode emit_error(bool json_mode, std::string_view command, std::string_view code,
                    std::string_view message, ExitCode exit_code,
                    const std::optional<json>& extra_data = std::nullopt) {
  if (json_mode) {
    json envelope = {
        {"ok", false},
        {"command", command},
        {"error", {{"code", code}, {"message", message}}},
    };
    if (extra_data.has_value()) {
      envelope["data"] = *extra_data;
    }
    std::cout << envelope.dump() << "\n";
    std::cout.flush();
  } else {
    std::cerr << "Error [" << code << "]: " << message << "\n";
  }
  return exit_code;
}

json serialize_diagnostics(const editor::PreflightReport& report) {
  json arr = json::array();
  for (const auto& d : report.diagnostics) {
    json item = {
        {"severity", severity_name(d.severity)},
        {"code", d.code},
        {"message", d.message},
    };
    if (!d.suggested_preset.empty()) {
      item["suggested_preset"] = d.suggested_preset;
    }
    arr.push_back(std::move(item));
  }
  return arr;
}

// ---- Platform backend registration & AssetOpener ---------------------------

void register_platform_backends(core::BackendRegistry& registry) {
#if defined(YACUT_CLI_HAS_WINDOWS_BACKENDS)
  static_cast<void>(platform::windows::register_windows_backends(registry));
#elif defined(YACUT_CLI_HAS_APPLE_BACKENDS)
  static_cast<void>(platform::apple::register_apple_backends(registry));
#elif defined(YACUT_CLI_HAS_LINUX_BACKENDS)
  static_cast<void>(platform::linux_platform::register_linux_backends(registry));
#else
  static_cast<void>(registry);
#endif
}

class CliAssetOpener final : public draft::AssetOpener {
 public:
  core::Status open(std::string_view, std::string_view path) override {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path_from_utf8(path), ec) || ec) {
      return core::ErrorCode::container_open_failed;
    }
    return {};
  }
};

struct OpenedDraftEditor {
  std::unique_ptr<editor::YACutEditor> editor;
  std::string resource_root;
};

std::optional<OpenedDraftEditor> open_draft_editor(
    std::string_view draft_path, const std::string& explicit_resource_root,
    editor::EditorConfig editor_cfg, bool register_hw, std::string& out_err_code,
    std::string& out_err_msg) {
  std::string read_err;
  const std::optional<std::string> draft_json = read_text_file(draft_path, read_err);
  if (!draft_json.has_value()) {
    out_err_code = "io_error";
    out_err_msg = std::move(read_err);
    return std::nullopt;
  }

  const std::string res_root = resolve_resource_root(draft_path, explicit_resource_root);
  editor_cfg.resource_root = res_root;
  editor_cfg.asset_opener = std::make_shared<CliAssetOpener>();

  core::Expected<std::unique_ptr<editor::YACutEditor>> created =
      editor::YACutEditor::create(std::move(editor_cfg));
  if (!created) {
    out_err_code = std::string(error_code_slug(created.error()));
    out_err_msg = std::string("failed to create editor: ") +
                  std::string(core::error_message(created.error()));
    return std::nullopt;
  }

  if (register_hw) {
    register_platform_backends(created.value()->backends());
  }

  const core::Status load_status = created.value()->load(*draft_json);
  if (!load_status.ok()) {
    out_err_code = std::string(error_code_slug(load_status.error()));
    out_err_msg = std::string("failed to load draft: ") +
                  std::string(core::error_message(load_status.error()));
    return std::nullopt;
  }

  return OpenedDraftEditor{std::move(created.value()), res_root};
}

// ---- Help & version --------------------------------------------------------

void print_usage(std::ostream& out) {
  out << "YACut CLI (" << core::version() << ")\n"
      << "Usage:\n"
      << "  yacut --help | --version\n"
      << "  yacut presets [--json]\n"
      << "  yacut probe <file> [--json]\n"
      << "  yacut inspect-video <file|draft.json> -o <out_path_or_dir>\n"
      << "      [--at <ms>] [--range <start:end:step>] [--keyframes]\n"
      << "      [--contact-sheet <cols>x<rows>] [--format png|jpg|webp]\n"
      << "      [--resource-root <dir>] [--json]\n"
      << "  yacut extract-audio <file|draft.json> -o <out.wav|out.m4a>\n"
      << "      [--preset <id>] [--sample-rate <N>] [--channels <N>]\n"
      << "      [--resource-root <dir>] [--json]\n"
      << "  yacut validate <draft.json> [--resource-root <dir>]\n"
      << "      [--workflow <id>] [--preset <id>] [--json]\n"
      << "  yacut export <draft.json> -o <out> [--workflow <id>] [--preset <id>]\n"
      << "      [--width N] [--height N] [--fps N/D] [--bitrate N]\n"
      << "      [--in <ms>] [--out <ms>] [--no-video] [--no-audio] [--cpu]\n"
      << "      [--resource-root <dir>] [--json]\n"
      << "  yacut audio analyze <file> [--silence-db N] [--min-silence-ms N]\n"
      << "      [--peak-ms N] [--json]\n";
}

// ---- Subcommand: presets ---------------------------------------------------

ExitCode cmd_presets(const std::vector<std::string>& args) {
  bool json_mode = false;
  for (std::size_t i = 1; i < args.size(); ++i) {
    if (args[i] == "--json") {
      json_mode = true;
    } else if (args[i] == "--help" || args[i] == "-h") {
      std::cout << "Usage: yacut presets [--json]\n";
      return ExitCode::ok;
    } else {
      return emit_error(has_json_flag(args), "presets", "invalid_argument",
                        "unknown option: " + args[i], ExitCode::usage_error);
    }
  }

  const auto workflows = editor::list_workflow_presets();
  const auto exports = editor::list_export_presets();

  if (json_mode) {
    json wf_arr = json::array();
    for (const auto& wf : workflows) {
      wf_arr.push_back({
          {"id", wf.name},
          {"description", wf.description},
          {"reference_width", wf.reference_width},
          {"reference_height", wf.reference_height},
      });
    }
    json exp_arr = json::array();
    for (const auto& ep : exports) {
      json item = {
          {"id", ep.name},
          {"group", ep.group},
          {"description", ep.description},
          {"target_lufs", ep.target_lufs.has_value() ? json(*ep.target_lufs) : json(nullptr)},
      };
      exp_arr.push_back(std::move(item));
    }
    emit_json_ok("presets", {
                                {"workflow_presets", std::move(wf_arr)},
                                {"export_presets", std::move(exp_arr)},
                            });
    return ExitCode::ok;
  }

  std::cout << "Workflow Presets (" << workflows.size() << "):\n";
  for (const auto& wf : workflows) {
    std::cout << "  " << std::left << std::setw(24) << wf.name << " " << wf.reference_width << "x"
              << wf.reference_height << "  " << wf.description << "\n";
  }
  std::cout << "\nExport Presets (" << exports.size() << "):\n";
  for (const auto& ep : exports) {
    std::cout << "  " << std::left << std::setw(26) << ep.name << " [" << ep.group << "] ";
    if (ep.target_lufs.has_value()) {
      std::cout << "(" << *ep.target_lufs << " LUFS) ";
    }
    std::cout << ep.description << "\n";
  }
  return ExitCode::ok;
}

// ---- Subcommand: probe -----------------------------------------------------

json serialize_audio_stream(const editor::AudioStreamProbe& a) {
  const std::int64_t duration_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(a.duration).count();
  return {
      {"stream_index", a.stream_index},
      {"codec", a.codec_name},
      {"sample_rate", a.sample_rate},
      {"channels", a.channel_count},
      {"layout", a.channel_layout.name()},
      {"language", a.language},
      {"title", a.title},
      {"is_default", a.is_default},
      {"bitrate_bps", a.bitrate_bps},
      {"duration_ms", duration_ms},
  };
}

ExitCode cmd_probe(const std::vector<std::string>& args) {
  bool json_mode = false;
  std::string file_path;
  for (std::size_t i = 1; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      std::cout << "Usage: yacut probe <file> [--json]\n";
      return ExitCode::ok;
    } else if (!arg.empty() && arg[0] == '-') {
      return emit_error(has_json_flag(args), "probe", "invalid_argument",
                        "unknown option: " + arg, ExitCode::usage_error);
    } else if (file_path.empty()) {
      file_path = arg;
    } else {
      return emit_error(has_json_flag(args), "probe", "invalid_argument",
                        "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }
  if (file_path.empty()) {
    return emit_error(json_mode, "probe", "missing_argument",
                      "missing required <file> argument", ExitCode::usage_error);
  }

  const core::Expected<editor::MediaProbe> result = editor::probe_media(file_path);
  if (!result) {
    return emit_error(json_mode, "probe", error_code_slug(result.error()),
                      std::string("failed to probe media: ") +
                          std::string(core::error_message(result.error())),
                      ExitCode::runtime_error);
  }

  const editor::MediaProbe& p = result.value();
  const std::int64_t duration_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(p.duration).count();

  if (json_mode) {
    json video_json = nullptr;
    if (p.video.has_value()) {
      const auto& v = *p.video;
      const double fps_val =
          v.fps.den > 0 ? static_cast<double>(v.fps.num) / static_cast<double>(v.fps.den) : 0.0;
      json hdr_json = nullptr;
      if (v.hdr_metadata.has_value()) {
        hdr_json = {
            {"max_cll", v.hdr_metadata->max_content_light_level},
            {"max_fall", v.hdr_metadata->max_frame_average_light_level},
            {"mastering_max_luminance", v.hdr_metadata->mastering_max_luminance},
            {"mastering_min_luminance", v.hdr_metadata->mastering_min_luminance},
        };
      }
      json dv_json = nullptr;
      json dv_profile = nullptr;
      if (v.dolby_vision.has_value()) {
        dv_profile = v.dolby_vision->profile;
        dv_json = {
            {"profile", v.dolby_vision->profile},
            {"level", v.dolby_vision->level},
            {"bl_signal_compatibility_id", v.dolby_vision->bl_signal_compatibility_id},
            {"rpu_present", v.dolby_vision->rpu_present},
            {"el_present", v.dolby_vision->el_present},
            {"bl_present", v.dolby_vision->bl_present},
        };
      }
      video_json = {
          {"stream_index", v.stream_index},
          {"width", v.width},
          {"height", v.height},
          {"display_width", v.display_width},
          {"display_height", v.display_height},
          {"rotation_cw", v.rotation_cw},
          {"flip_horizontal", v.flip_horizontal},
          {"sar_num", v.sar_num},
          {"sar_den", v.sar_den},
          {"fps_num", v.fps.num},
          {"fps_den", v.fps.den},
          {"fps", fps_val},
          {"codec", v.codec_name},
          {"pixel_format", v.pixel_format},
          {"bitrate_bps", v.bitrate_bps},
          {"has_alpha", v.has_alpha},
          {"color",
           {
               {"primaries", color_primaries_name(v.color.primaries)},
               {"transfer", transfer_name(v.color.transfer)},
               {"matrix", matrix_name(v.color.matrix)},
               {"range", color_range_name(v.color.range)},
               {"bit_depth", static_cast<int>(v.color.bit_depth)},
               {"alpha", alpha_mode_name(v.color.alpha)},
               {"hdr", v.color.hdr()},
           }},
          {"hdr_metadata", std::move(hdr_json)},
          {"dv_profile", std::move(dv_profile)},
          {"dolby_vision", std::move(dv_json)},
      };
    }

    json audio_json = nullptr;
    if (p.audio.has_value()) {
      audio_json = serialize_audio_stream(*p.audio);
    }

    json audio_streams = json::array();
    for (const auto& a : p.audio_streams) {
      audio_streams.push_back(serialize_audio_stream(a));
    }

    json subtitles = json::array();
    for (const auto& s : p.subtitle_streams) {
      subtitles.push_back({
          {"stream_index", s.stream_index},
          {"codec", s.codec_name},
          {"language", s.language},
          {"title", s.title},
          {"is_default", s.is_default},
      });
    }

    emit_json_ok("probe", {
                              {"path", file_path},
                              {"kind", media_kind_name(p.kind)},
                              {"container_format", p.container_format},
                              {"file_size_bytes", p.file_size_bytes},
                              {"bitrate_bps", p.bitrate_bps},
                              {"width", p.width},
                              {"height", p.height},
                              {"duration_ms", duration_ms},
                              {"video", std::move(video_json)},
                              {"audio", std::move(audio_json)},
                              {"audio_streams", std::move(audio_streams)},
                              {"subtitles", std::move(subtitles)},
                          });
    return ExitCode::ok;
  }

  std::cout << "File: " << file_path << "\n"
            << "Kind: " << media_kind_name(p.kind) << " | Format: " << p.container_format
            << " | Duration: " << duration_ms << " ms | Size: " << p.file_size_bytes << " bytes\n";
  if (p.video.has_value()) {
    const auto& v = *p.video;
    std::cout << "Video: " << v.codec_name << " " << v.width << "x" << v.height
              << " (display " << v.display_width << "x" << v.display_height
              << ", rot " << v.rotation_cw << ") " << v.fps.num << "/" << v.fps.den << " fps "
              << color_primaries_name(v.color.primaries) << "/" << transfer_name(v.color.transfer)
              << "\n";
  }
  for (const auto& a : p.audio_streams) {
    std::cout << "Audio #" << static_cast<int>(a.stream_index) << ": " << a.codec_name << " "
              << a.sample_rate << " Hz, " << a.channel_count << " ch (" << a.channel_layout.name()
              << ")\n";
  }
  for (const auto& s : p.subtitle_streams) {
    std::cout << "Subtitle #" << static_cast<int>(s.stream_index) << ": " << s.codec_name;
    if (!s.language.empty()) {
      std::cout << " [" << s.language << "]";
    }
    std::cout << "\n";
  }
  return ExitCode::ok;
}

// ---- Subcommand: inspect-video ---------------------------------------------

ExitCode cmd_inspect_video(const std::vector<std::string>& args) {
  const bool json_any = has_json_flag(args);
  bool json_mode = false;
  std::string input_path;
  std::string output_path;
  std::string resource_root;
  std::optional<std::int64_t> at_ms;
  std::optional<RangeSpec> range_spec;
  bool keyframes = false;
  std::optional<std::pair<std::uint32_t, std::uint32_t>> contact_grid;
  std::optional<hal::ImageEncodeFormat> explicit_format;

  for (std::size_t i = 1; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      std::cout << "Usage: yacut inspect-video <file|draft.json> -o <out_path_or_dir>\n"
                   "  [--at <ms>] [--range <start:end:step>] [--keyframes]\n"
                   "  [--contact-sheet <cols>x<rows>] [--format png|jpg|webp]\n"
                   "  [--resource-root <dir>] [--json]\n";
      return ExitCode::ok;
    } else if ((arg == "-o" || arg == "--output") && i + 1 < args.size()) {
      output_path = args[++i];
    } else if (arg == "--at" && i + 1 < args.size()) {
      at_ms = parse_integer<std::int64_t>(args[++i]);
      if (!at_ms.has_value() || *at_ms < 0) {
        return emit_error(json_any, "inspect-video", "invalid_argument",
                          "invalid --at value (expected non-negative milliseconds)",
                          ExitCode::usage_error);
      }
    } else if (arg == "--range" && i + 1 < args.size()) {
      range_spec = parse_range(args[++i]);
      if (!range_spec.has_value()) {
        return emit_error(json_any, "inspect-video", "invalid_argument",
                          "invalid --range value (expected start:end:step in ms)",
                          ExitCode::usage_error);
      }
    } else if (arg == "--keyframes") {
      keyframes = true;
    } else if (arg == "--contact-sheet" && i + 1 < args.size()) {
      contact_grid = parse_grid(args[++i]);
      if (!contact_grid.has_value()) {
        return emit_error(json_any, "inspect-video", "invalid_argument",
                          "invalid --contact-sheet value (expected <cols>x<rows>)",
                          ExitCode::usage_error);
      }
    } else if (arg == "--format" && i + 1 < args.size()) {
      explicit_format = parse_image_format(args[++i]);
      if (!explicit_format.has_value()) {
        return emit_error(json_any, "inspect-video", "invalid_argument",
                          "unsupported --format (expected png|jpg|webp)",
                          ExitCode::usage_error);
      }
    } else if (arg == "--resource-root" && i + 1 < args.size()) {
      resource_root = args[++i];
    } else if (!arg.empty() && arg[0] == '-') {
      return emit_error(json_any, "inspect-video", "invalid_argument",
                        "unknown or incomplete option: " + arg, ExitCode::usage_error);
    } else if (input_path.empty()) {
      input_path = arg;
    } else {
      return emit_error(json_any, "inspect-video", "invalid_argument",
                        "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }

  if (input_path.empty() || output_path.empty()) {
    return emit_error(json_mode, "inspect-video", "missing_argument",
                      "inspect-video requires <file|draft.json> and -o <out_path_or_dir>",
                      ExitCode::usage_error);
  }

  const int mode_count = (at_ms.has_value() ? 1 : 0) + (range_spec.has_value() ? 1 : 0) +
                         (keyframes ? 1 : 0) + (contact_grid.has_value() ? 1 : 0);
  if (mode_count > 1) {
    return emit_error(json_mode, "inspect-video", "invalid_argument",
                      "--at, --range, --keyframes, and --contact-sheet are mutually exclusive",
                      ExitCode::usage_error);
  }

  const bool is_draft = is_json_file(input_path);
  if (is_draft && keyframes) {
    return emit_error(json_mode, "inspect-video", "invalid_argument",
                      "--keyframes is only supported for media files, not draft JSON",
                      ExitCode::usage_error);
  }

  std::vector<std::chrono::nanoseconds> range_timestamps;
  if (range_spec.has_value()) {
    for (std::int64_t t = range_spec->start_ms; t <= range_spec->end_ms; t += range_spec->step_ms) {
      range_timestamps.push_back(std::chrono::milliseconds(t));
    }
  }

  if (range_spec.has_value() || keyframes) {
    std::error_code dir_ec;
    std::filesystem::create_directories(path_from_utf8(output_path), dir_ec);
    if (dir_ec) {
      return emit_error(json_mode, "inspect-video", "io_error",
                        "failed to create output directory: " + output_path,
                        ExitCode::runtime_error);
    }
  }

  const hal::ImageEncodeFormat default_fmt =
      contact_grid.has_value() ? hal::ImageEncodeFormat::jpeg : hal::ImageEncodeFormat::png;
  const hal::ImageEncodeFormat format =
      explicit_format.value_or(infer_image_format(output_path, default_fmt));

  std::string mode_name = "single";
  std::vector<std::string> output_files;

  if (!is_draft) {
    core::BackendRegistry backends;
    register_platform_backends(backends);
    editor::MediaGrabberConfig grab_cfg{};
    grab_cfg.backends = &backends;
    auto opened = editor::MediaGrabber::open(input_path, grab_cfg);
    if (!opened) {
      return emit_error(json_mode, "inspect-video", error_code_slug(opened.error()),
                        std::string("failed to open media: ") +
                            std::string(core::error_message(opened.error())),
                        ExitCode::runtime_error);
    }
    editor::MediaGrabber& grabber = *opened.value();

    if (contact_grid.has_value()) {
      mode_name = "contact_sheet";
      editor::MediaContactSheetOptions cs{};
      cs.columns = contact_grid->first;
      cs.rows = contact_grid->second;
      cs.format = format;
      const core::Status st = grabber.save_contact_sheet(output_path, cs);
      if (!st.ok()) {
        return emit_error(json_mode, "inspect-video", error_code_slug(st.error()),
                          std::string("failed to save contact sheet: ") +
                              std::string(core::error_message(st.error())),
                          ExitCode::runtime_error);
      }
      output_files.push_back(output_path);
    } else if (keyframes) {
      mode_name = "keyframes";
      editor::MediaGrabSaveOptions save_opts{};
      save_opts.format = format;
      auto kf = grabber.save_keyframes(output_path, "keyframe_", {}, save_opts);
      if (!kf) {
        return emit_error(json_mode, "inspect-video", error_code_slug(kf.error()),
                          std::string("failed to extract keyframes: ") +
                              std::string(core::error_message(kf.error())),
                          ExitCode::runtime_error);
      }
      for (const auto& info : kf.value()) {
        output_files.push_back(info.path);
      }
    } else if (range_spec.has_value()) {
      mode_name = "range";
      editor::MediaGrabSaveOptions save_opts{};
      save_opts.format = format;
      auto batch = grabber.save_batch(range_timestamps, output_path, "frame_", save_opts);
      if (!batch) {
        return emit_error(json_mode, "inspect-video", error_code_slug(batch.error()),
                          std::string("failed to save frame range: ") +
                              std::string(core::error_message(batch.error())),
                          ExitCode::runtime_error);
      }
      output_files = std::move(batch.value());
    } else {
      mode_name = "single";
      editor::MediaGrabSaveOptions save_opts{};
      save_opts.format = format;
      const std::chrono::milliseconds pts(at_ms.value_or(0));
      const core::Status st = grabber.save(pts, output_path, save_opts);
      if (!st.ok()) {
        return emit_error(json_mode, "inspect-video", error_code_slug(st.error()),
                          std::string("failed to save frame: ") +
                              std::string(core::error_message(st.error())),
                          ExitCode::runtime_error);
      }
      output_files.push_back(output_path);
    }
  } else {
    std::string err_code;
    std::string err_msg;
    auto opened = open_draft_editor(input_path, resource_root, editor::EditorConfig{}, true,
                                    err_code, err_msg);
    if (!opened.has_value()) {
      return emit_error(json_mode, "inspect-video", err_code, err_msg, ExitCode::runtime_error);
    }
    editor::YACutEditor& ed = *opened->editor;
    const core::Status attach_st = ed.attach_grabber();
    if (!attach_st.ok()) {
      return emit_error(json_mode, "inspect-video", error_code_slug(attach_st.error()),
                        std::string("failed to attach grabber: ") +
                            std::string(core::error_message(attach_st.error())),
                        ExitCode::runtime_error);
    }

    editor::YACutGrabber& grabber = ed.grabber();
    core::Status op_status{};
    if (contact_grid.has_value()) {
      mode_name = "contact_sheet";
      editor::ContactSheetOptions cs{};
      cs.columns = contact_grid->first;
      cs.rows = contact_grid->second;
      cs.format = format;
      op_status = grabber.save_contact_sheet(output_path, cs);
      if (op_status.ok()) {
        output_files.push_back(output_path);
      }
    } else if (range_spec.has_value()) {
      mode_name = "range";
      editor::GrabSaveOptions save_opts{};
      save_opts.format = format;
      auto batch = grabber.save_batch(range_timestamps, output_path, "frame_", save_opts);
      if (batch) {
        output_files = std::move(batch.value());
      } else {
        op_status = batch.error();
      }
    } else {
      mode_name = "single";
      editor::GrabSaveOptions save_opts{};
      save_opts.format = format;
      const std::chrono::milliseconds pts(at_ms.value_or(0));
      op_status = grabber.save(pts, output_path, save_opts);
      if (op_status.ok()) {
        output_files.push_back(output_path);
      }
    }
    static_cast<void>(ed.detach_target());
    if (!op_status.ok()) {
      return emit_error(json_mode, "inspect-video", error_code_slug(op_status.error()),
                        std::string("failed to inspect draft video: ") +
                            std::string(core::error_message(op_status.error())),
                        ExitCode::runtime_error);
    }
  }

  if (json_mode) {
    emit_json_ok("inspect-video", {
                                      {"input", input_path},
                                      {"mode", mode_name},
                                      {"output", output_path},
                                      {"count", output_files.size()},
                                      {"files", output_files},
                                  });
  } else {
    std::cout << "Saved " << output_files.size() << " image(s) (" << mode_name << ") -> "
              << output_path << "\n";
  }
  return ExitCode::ok;
}

// ---- Subcommand: extract-audio ---------------------------------------------

ExitCode cmd_extract_audio(const std::vector<std::string>& args) {
  const bool json_any = has_json_flag(args);
  bool json_mode = false;
  std::string input_path;
  std::string output_path;
  std::string preset_name;
  std::string resource_root;
  std::optional<std::uint32_t> sample_rate;
  std::optional<std::uint32_t> channels;

  for (std::size_t i = 1; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      std::cout << "Usage: yacut extract-audio <file|draft.json> -o <out.wav|out.m4a>\n"
                   "  [--preset <id>] [--sample-rate <N>] [--channels <N>]\n"
                   "  [--resource-root <dir>] [--json]\n";
      return ExitCode::ok;
    } else if ((arg == "-o" || arg == "--output") && i + 1 < args.size()) {
      output_path = args[++i];
    } else if (arg == "--preset" && i + 1 < args.size()) {
      preset_name = args[++i];
    } else if (arg == "--sample-rate" && i + 1 < args.size()) {
      sample_rate = parse_integer<std::uint32_t>(args[++i]);
      if (!sample_rate.has_value() || *sample_rate == 0U) {
        return emit_error(json_any, "extract-audio", "invalid_argument",
                          "invalid --sample-rate value", ExitCode::usage_error);
      }
    } else if (arg == "--channels" && i + 1 < args.size()) {
      channels = parse_integer<std::uint32_t>(args[++i]);
      if (!channels.has_value() || *channels == 0U || *channels > 8U) {
        return emit_error(json_any, "extract-audio", "invalid_argument",
                          "invalid --channels value (expected 1..8)", ExitCode::usage_error);
      }
    } else if (arg == "--resource-root" && i + 1 < args.size()) {
      resource_root = args[++i];
    } else if (!arg.empty() && arg[0] == '-') {
      return emit_error(json_any, "extract-audio", "invalid_argument",
                        "unknown or incomplete option: " + arg, ExitCode::usage_error);
    } else if (input_path.empty()) {
      input_path = arg;
    } else {
      return emit_error(json_any, "extract-audio", "invalid_argument",
                        "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }

  if (input_path.empty() || output_path.empty()) {
    return emit_error(json_mode, "extract-audio", "missing_argument",
                      "extract-audio requires <file|draft.json> and -o <out.wav|out.m4a>",
                      ExitCode::usage_error);
  }

  std::optional<editor::ExportPreset> parsed_preset;
  if (!preset_name.empty()) {
    parsed_preset = editor::parse_export_preset(preset_name);
    if (!parsed_preset.has_value()) {
      return emit_error(json_mode, "extract-audio", "invalid_preset",
                        "unknown export preset: " + preset_name, ExitCode::usage_error);
    }
  }

  const std::string ext = file_extension_lower(output_path);
  const bool want_m4a =
      parsed_preset.has_value()
          ? (*parsed_preset == editor::ExportPreset::audio_podcast_m4a)
          : (ext == ".m4a");

  std::uint32_t effective_sr = want_m4a ? 48000U : 16000U;
  std::uint32_t effective_ch = want_m4a ? 2U : 1U;
  std::string format_label = want_m4a ? "m4a" : "wav";

  if (!is_json_file(input_path)) {
    editor::ExtractAudioOptions opts{};
    if (parsed_preset.has_value()) {
      const editor::ExportConfig pcfg = editor::make_export_config(*parsed_preset, output_path);
      opts.sample_rate = pcfg.audio.sample_rate;
      opts.channel_count = pcfg.audio.channel_count;
      opts.bitrate_bps = pcfg.audio.bitrate_bps;
      if (pcfg.container.format == "m4a" || pcfg.audio.codec == editor::AudioExportCodec::aac_lc) {
        opts.format = editor::AudioExtractFormat::m4a_aac;
        format_label = "m4a";
      } else if (pcfg.audio.codec == editor::AudioExportCodec::pcm_f32le) {
        opts.format = editor::AudioExtractFormat::wav_pcm_f32le;
        format_label = "wav";
      } else {
        opts.format = editor::AudioExtractFormat::wav_pcm_s16le;
        format_label = "wav";
      }
    } else if (want_m4a) {
      opts.format = editor::AudioExtractFormat::m4a_aac;
      opts.sample_rate = 48000U;
      opts.channel_count = 2U;
      opts.bitrate_bps = 192000U;
    } else {
      opts.format = editor::AudioExtractFormat::wav_pcm_s16le;
      opts.sample_rate = 16000U;
      opts.channel_count = 1U;
    }

    if (sample_rate.has_value()) {
      opts.sample_rate = *sample_rate;
    }
    if (channels.has_value()) {
      opts.channel_count = *channels;
    }
    effective_sr = opts.sample_rate;
    effective_ch = opts.channel_count;

    core::BackendRegistry backends;
    register_platform_backends(backends);
    opts.backends = &backends;

    const core::Status st = editor::extract_audio(input_path, output_path, opts);
    if (!st.ok()) {
      return emit_error(json_mode, "extract-audio", error_code_slug(st.error()),
                        std::string("failed to extract audio: ") +
                            std::string(core::error_message(st.error())),
                        ExitCode::runtime_error);
    }
  } else {
    editor::ExportConfig cfg{};
    if (parsed_preset.has_value()) {
      cfg = editor::make_export_config(*parsed_preset, output_path);
    } else if (want_m4a) {
      cfg = editor::make_export_config(editor::ExportPreset::audio_podcast_m4a, output_path);
    } else {
      cfg = editor::make_export_config(editor::ExportPreset::audio_asr_16k_wav, output_path);
    }
    cfg.video.enabled = false;
    cfg.audio.enabled = true;
    if (sample_rate.has_value()) {
      cfg.audio.sample_rate = *sample_rate;
    }
    if (channels.has_value()) {
      cfg.audio.channel_count = *channels;
    }
    effective_sr = cfg.audio.sample_rate;
    effective_ch = cfg.audio.channel_count;
    format_label = cfg.container.format;

    std::string err_code;
    std::string err_msg;
    auto opened = open_draft_editor(input_path, resource_root, editor::EditorConfig{}, true,
                                    err_code, err_msg);
    if (!opened.has_value()) {
      return emit_error(json_mode, "extract-audio", err_code, err_msg, ExitCode::runtime_error);
    }
    editor::YACutEditor& ed = *opened->editor;
    core::Status st = ed.attach_exporter(cfg);
    if (!st.ok()) {
      return emit_error(json_mode, "extract-audio", error_code_slug(st.error()),
                        std::string("failed to attach exporter: ") +
                            std::string(core::error_message(st.error())),
                        ExitCode::runtime_error);
    }
    st = ed.exporter().start();
    if (st.ok()) {
      st = ed.exporter().wait();
    }
    static_cast<void>(ed.detach_target());
    if (!st.ok()) {
      return emit_error(json_mode, "extract-audio", error_code_slug(st.error()),
                        std::string("failed to export draft audio: ") +
                            std::string(core::error_message(st.error())),
                        ExitCode::runtime_error);
    }
  }

  std::error_code size_ec;
  const std::uint64_t bytes_written = std::filesystem::file_size(path_from_utf8(output_path), size_ec);

  if (json_mode) {
    emit_json_ok("extract-audio", {
                                      {"input", input_path},
                                      {"output_path", output_path},
                                      {"format", format_label},
                                      {"sample_rate", effective_sr},
                                      {"channels", effective_ch},
                                      {"bytes_written", size_ec ? 0ULL : bytes_written},
                                  });
  } else {
    std::cout << "Extracted audio (" << format_label << ", " << effective_sr << " Hz, "
              << effective_ch << " ch, " << (size_ec ? 0ULL : bytes_written) << " bytes) -> "
              << output_path << "\n";
  }
  return ExitCode::ok;
}

// ---- Subcommand: validate --------------------------------------------------

ExitCode cmd_validate(const std::vector<std::string>& args) {
  const bool json_any = has_json_flag(args);
  bool json_mode = false;
  std::string draft_path;
  std::string resource_root;
  std::string workflow_name;
  std::string preset_name;

  for (std::size_t i = 1; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      std::cout << "Usage: yacut validate <draft.json> [--resource-root <dir>]\n"
                   "  [--workflow <id>] [--preset <id>] [--json]\n";
      return ExitCode::ok;
    } else if (arg == "--resource-root" && i + 1 < args.size()) {
      resource_root = args[++i];
    } else if (arg == "--workflow" && i + 1 < args.size()) {
      workflow_name = args[++i];
    } else if (arg == "--preset" && i + 1 < args.size()) {
      preset_name = args[++i];
    } else if (!arg.empty() && arg[0] == '-') {
      return emit_error(json_any, "validate", "invalid_argument",
                        "unknown or incomplete option: " + arg, ExitCode::usage_error);
    } else if (draft_path.empty()) {
      draft_path = arg;
    } else {
      return emit_error(json_any, "validate", "invalid_argument",
                        "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }

  if (draft_path.empty()) {
    return emit_error(json_mode, "validate", "missing_argument",
                      "missing required <draft.json> argument", ExitCode::usage_error);
  }

  editor::EditorConfig editor_cfg{};
  if (!workflow_name.empty()) {
    const auto wf = editor::parse_workflow_preset(workflow_name);
    if (!wf.has_value()) {
      return emit_error(json_mode, "validate", "invalid_preset",
                        "unknown workflow preset: " + workflow_name, ExitCode::usage_error);
    }
    editor_cfg = editor::make_editor_config(*wf);
  }

  editor::ExportConfig export_cfg{};
  if (!preset_name.empty()) {
    const auto ep = editor::parse_export_preset(preset_name);
    if (!ep.has_value()) {
      return emit_error(json_mode, "validate", "invalid_preset",
                        "unknown export preset: " + preset_name, ExitCode::usage_error);
    }
    export_cfg = editor::make_export_config(*ep);
  }

  std::string read_err;
  const std::optional<std::string> draft_json = read_text_file(draft_path, read_err);
  if (!draft_json.has_value()) {
    return emit_error(json_mode, "validate", "io_error", read_err, ExitCode::runtime_error);
  }

  const std::string res_root = resolve_resource_root(draft_path, resource_root);

  json issues = json::array();
  json errors = json::array();
  json warnings = json::array();
  json diagnostics = json::array();

  draft::ValidationOptions val_opts{};
  val_opts.resource_root = res_root;
  val_opts.check_asset_files = true;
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

    editor::PreflightEnvironment env = editor::default_preflight_environment();
    env.canvas_width = canvas_w;
    env.canvas_height = canvas_h;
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
      return emit_error(true, "validate", "validation_failed",
                        "draft validation failed with " + std::to_string(errors.size()) +
                            " error(s)",
                        ExitCode::validation_error, data);
    }
    std::cerr << "Validation failed (" << errors.size() << " error(s)):\n";
    for (const auto& e : errors) {
      const std::string path = e.value("path", "");
      std::cerr << "  [error] " << e.value("code", "");
      if (!path.empty()) {
        std::cerr << " (" << path << ")";
      }
      std::cerr << ": " << e.value("message", "") << "\n";
      const std::string hint = e.value("hint", "");
      if (!hint.empty()) {
        std::cerr << "          hint: " << hint << "\n";
      }
    }
    return ExitCode::validation_error;
  }

  if (json_mode) {
    emit_json_ok("validate", data);
  } else {
    std::cout << "Draft valid (" << canvas_w << "x" << canvas_h << ")";
    if (!warnings.empty()) {
      std::cout << " with " << warnings.size() << " warning(s)";
    }
    std::cout << ".\n";
  }
  return ExitCode::ok;
}

// ---- Subcommand: export ----------------------------------------------------

ExitCode emit_export_result(bool json_mode, bool ok, const json& payload, ExitCode code) {
  if (json_mode) {
    json line = payload;
    line["event"] = "result";
    line["ok"] = ok;
    line["command"] = "export";
    std::cout << line.dump() << "\n";
    std::cout.flush();
  }
  return code;
}

ExitCode cmd_export(const std::vector<std::string>& args) {
  const bool json_any = has_json_flag(args);
  bool json_mode = false;
  std::string draft_path;
  std::string output_path;
  std::string workflow_name;
  std::string preset_name;
  std::string resource_root;
  std::optional<std::uint32_t> width;
  std::optional<std::uint32_t> height;
  std::optional<core::RationalFps> fps;
  std::optional<std::uint64_t> bitrate;
  std::optional<std::int64_t> in_ms;
  std::optional<std::int64_t> out_ms;
  bool no_video = false;
  bool no_audio = false;
  bool cpu_only = false;

  for (std::size_t i = 1; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      std::cout << "Usage: yacut export <draft.json> -o <out> [--workflow <id>] [--preset <id>]\n"
                   "  [--width N] [--height N] [--fps N/D] [--bitrate N]\n"
                   "  [--in <ms>] [--out <ms>] [--no-video] [--no-audio] [--cpu]\n"
                   "  [--resource-root <dir>] [--json]\n";
      return ExitCode::ok;
    } else if ((arg == "-o" || arg == "--output") && i + 1 < args.size()) {
      output_path = args[++i];
    } else if (arg == "--workflow" && i + 1 < args.size()) {
      workflow_name = args[++i];
    } else if (arg == "--preset" && i + 1 < args.size()) {
      preset_name = args[++i];
    } else if (arg == "--width" && i + 1 < args.size()) {
      width = parse_integer<std::uint32_t>(args[++i]);
      if (!width.has_value() || *width == 0U) {
        return emit_error(json_any, "export", "invalid_argument", "invalid --width value",
                          ExitCode::usage_error);
      }
    } else if (arg == "--height" && i + 1 < args.size()) {
      height = parse_integer<std::uint32_t>(args[++i]);
      if (!height.has_value() || *height == 0U) {
        return emit_error(json_any, "export", "invalid_argument", "invalid --height value",
                          ExitCode::usage_error);
      }
    } else if (arg == "--fps" && i + 1 < args.size()) {
      fps = parse_fps(args[++i]);
      if (!fps.has_value()) {
        return emit_error(json_any, "export", "invalid_argument",
                          "invalid --fps value (expected N or N/D)", ExitCode::usage_error);
      }
    } else if (arg == "--bitrate" && i + 1 < args.size()) {
      bitrate = parse_integer<std::uint64_t>(args[++i]);
      if (!bitrate.has_value() || *bitrate == 0ULL) {
        return emit_error(json_any, "export", "invalid_argument", "invalid --bitrate value",
                          ExitCode::usage_error);
      }
    } else if (arg == "--in" && i + 1 < args.size()) {
      in_ms = parse_integer<std::int64_t>(args[++i]);
      if (!in_ms.has_value() || *in_ms < 0) {
        return emit_error(json_any, "export", "invalid_argument", "invalid --in value",
                          ExitCode::usage_error);
      }
    } else if (arg == "--out" && i + 1 < args.size()) {
      out_ms = parse_integer<std::int64_t>(args[++i]);
      if (!out_ms.has_value() || *out_ms < 0) {
        return emit_error(json_any, "export", "invalid_argument", "invalid --out value",
                          ExitCode::usage_error);
      }
    } else if (arg == "--no-video") {
      no_video = true;
    } else if (arg == "--no-audio") {
      no_audio = true;
    } else if (arg == "--cpu") {
      cpu_only = true;
    } else if (arg == "--resource-root" && i + 1 < args.size()) {
      resource_root = args[++i];
    } else if (!arg.empty() && arg[0] == '-') {
      return emit_error(json_any, "export", "invalid_argument",
                        "unknown or incomplete option: " + arg, ExitCode::usage_error);
    } else if (draft_path.empty()) {
      draft_path = arg;
    } else {
      return emit_error(json_any, "export", "invalid_argument",
                        "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }

  if (draft_path.empty() || output_path.empty()) {
    return emit_error(json_mode, "export", "missing_argument",
                      "export requires <draft.json> and -o <out>", ExitCode::usage_error);
  }
  if (in_ms.has_value() && out_ms.has_value() && *out_ms > 0 && *out_ms <= *in_ms) {
    return emit_error(json_mode, "export", "invalid_argument",
                      "--out must be greater than --in", ExitCode::usage_error);
  }

  editor::EditorConfig editor_cfg{};
  if (!workflow_name.empty()) {
    const auto wf = editor::parse_workflow_preset(workflow_name);
    if (!wf.has_value()) {
      return emit_error(json_mode, "export", "invalid_preset",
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
      return emit_error(json_mode, "export", "invalid_preset",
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
  if (in_ms.has_value()) export_cfg.export_in = std::chrono::milliseconds(*in_ms);
  if (out_ms.has_value()) export_cfg.export_out = std::chrono::milliseconds(*out_ms);
  if (no_video) export_cfg.video.enabled = false;
  if (no_audio) export_cfg.audio.enabled = false;

  std::string err_code;
  std::string err_msg;
  auto opened = open_draft_editor(draft_path, resource_root, editor_cfg, !cpu_only,
                                  err_code, err_msg);
  if (!opened.has_value()) {
    if (json_mode) {
      return emit_export_result(true, false,
                                {{"error", {{"code", err_code}, {"message", err_msg}}}},
                                ExitCode::runtime_error);
    }
    std::cerr << "Error [" << err_code << "]: " << err_msg << "\n";
    return ExitCode::runtime_error;
  }

  editor::YACutEditor& ed = *opened->editor;
  editor::PreflightEnvironment env = editor::default_preflight_environment();
  env.canvas_width = ed.canvas_width();
  env.canvas_height = ed.canvas_height();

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
          true, false,
          {
              {"error", {{"code", "preflight_failed"}, {"message", first_err}}},
              {"data", {{"diagnostics", preflight_diag}, {"warnings", warnings_json}}},
          },
          ExitCode::validation_error);
    }
    std::cerr << "Preflight failed:\n";
    for (const auto& d : preflight.diagnostics) {
      if (d.severity == editor::PreflightSeverity::error) {
        std::cerr << "  [error] " << d.code << ": " << d.message << "\n";
      }
    }
    return ExitCode::validation_error;
  }

  const core::Status attach_st = ed.attach_exporter(export_cfg);
  if (!attach_st.ok()) {
    const std::string msg = std::string("failed to attach exporter: ") +
                            std::string(core::error_message(attach_st.error()));
    if (json_mode) {
      return emit_export_result(
          true, false,
          {{"error", {{"code", error_code_slug(attach_st.error())}, {"message", msg}}}},
          ExitCode::runtime_error);
    }
    std::cerr << "Error: " << msg << "\n";
    return ExitCode::runtime_error;
  }

  std::mutex io_mutex;
  auto on_progress = [&](const editor::ExportSnapshot& snap) {
    const std::int64_t pts_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(snap.exported_pts).count();
    std::lock_guard<std::mutex> lock(io_mutex);
    if (json_mode) {
      const json evt = {
          {"event", "progress"},
          {"progress", snap.progress},
          {"frames", snap.committed_frames},
          {"pts_ms", pts_ms},
      };
      std::cout << evt.dump() << "\n";
      std::cout.flush();
    } else {
      std::cerr << "\rExporting: " << std::fixed << std::setprecision(1)
                << (snap.progress * 100.0) << "% (" << snap.committed_frames << " frames, "
                << pts_ms << " ms)" << std::flush;
    }
  };

  core::Status st = ed.exporter().start(on_progress);
  if (st.ok()) {
    st = ed.exporter().wait();
  }
  const editor::ExportSnapshot final_snap = ed.exporter().snapshot();
  static_cast<void>(ed.detach_target());

  if (!json_mode) {
    std::cerr << "\n";
  }

  if (!st.ok() || final_snap.state != editor::ExportState::completed) {
    const core::ErrorCode ec = !st.ok() ? st.error() : final_snap.error.error();
    const std::string msg =
        std::string("export failed: ") + std::string(core::error_message(ec));
    if (json_mode) {
      return emit_export_result(
          true, false,
          {{"error", {{"code", error_code_slug(ec)}, {"message", msg}}}},
          ExitCode::runtime_error);
    }
    std::cerr << "Error: " << msg << "\n";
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
    return emit_export_result(true, true, {{"data", data}}, ExitCode::ok);
  }

  std::cout << "Export completed: " << output_path << " (" << final_snap.bytes_written
            << " bytes, " << final_snap.committed_frames << " frames, video="
            << final_snap.active_video_backend << ", audio=" << final_snap.active_audio_backend
            << ")\n";
  return ExitCode::ok;
}

// ---- Subcommand: audio analyze ---------------------------------------------

ExitCode cmd_audio_analyze(const std::vector<std::string>& args) {
  const bool json_any = has_json_flag(args);
  bool json_mode = false;
  std::string file_path;
  editor::AudioAnalyzeOptions opts{};

  for (std::size_t i = 2; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      std::cout << "Usage: yacut audio analyze <file> [--silence-db N] [--min-silence-ms N]\n"
                   "  [--peak-ms N] [--json]\n";
      return ExitCode::ok;
    } else if (arg == "--silence-db" && i + 1 < args.size()) {
      const auto val = parse_float(args[++i]);
      if (!val.has_value() || *val > 0.0F) {
        return emit_error(json_any, "audio analyze", "invalid_argument",
                          "invalid --silence-db value (expected finite dBFS <= 0)",
                          ExitCode::usage_error);
      }
      opts.silence_threshold_db = *val;
    } else if (arg == "--min-silence-ms" && i + 1 < args.size()) {
      const auto val = parse_integer<std::uint32_t>(args[++i]);
      if (!val.has_value() || *val == 0U) {
        return emit_error(json_any, "audio analyze", "invalid_argument",
                          "invalid --min-silence-ms value (expected positive integer)",
                          ExitCode::usage_error);
      }
      opts.min_silence_ms = *val;
    } else if (arg == "--peak-ms" && i + 1 < args.size()) {
      const auto val = parse_integer<std::uint32_t>(args[++i]);
      if (!val.has_value() || *val == 0U) {
        return emit_error(json_any, "audio analyze", "invalid_argument",
                          "invalid --peak-ms value (expected positive integer)",
                          ExitCode::usage_error);
      }
      opts.peak_window_ms = *val;
    } else if (!arg.empty() && arg[0] == '-') {
      return emit_error(json_any, "audio analyze", "invalid_argument",
                        "unknown or incomplete option: " + arg, ExitCode::usage_error);
    } else if (file_path.empty()) {
      file_path = arg;
    } else {
      return emit_error(json_any, "audio analyze", "invalid_argument",
                        "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }

  if (file_path.empty()) {
    return emit_error(json_mode, "audio analyze", "missing_argument",
                      "missing required <file> argument", ExitCode::usage_error);
  }

  const core::Expected<editor::AudioAnalysisReport> result =
      editor::analyze_media_audio(file_path, opts);
  if (!result) {
    return emit_error(json_mode, "audio analyze", error_code_slug(result.error()),
                      std::string("failed to analyze audio: ") +
                          std::string(core::error_message(result.error())),
                      ExitCode::runtime_error);
  }

  const editor::AudioAnalysisReport& r = result.value();
  if (json_mode) {
    json peaks = json::array();
    for (const auto& bin : r.waveform_peaks) {
      peaks.push_back({
          {"start_ms", bin.start_ms},
          {"end_ms", bin.end_ms},
          {"peak_linear", bin.peak_linear},
          {"rms_db", bin.rms_db},
      });
    }
    json silences = json::array();
    for (const auto& seg : r.silence_segments) {
      silences.push_back({
          {"start_ms", seg.start_ms},
          {"end_ms", seg.end_ms},
          {"duration_ms", seg.duration_ms},
      });
    }
    emit_json_ok("audio analyze", {
                                      {"path", file_path},
                                      {"duration_ms", r.duration_ms},
                                      {"sample_rate", r.sample_rate},
                                      {"channels", r.channel_count},
                                      {"integrated_lufs", r.integrated_lufs},
                                      {"max_short_term_lufs", r.max_short_term_lufs},
                                      {"max_momentary_lufs", r.max_momentary_lufs},
                                      {"true_peak_dbtp", r.true_peak_dbtp},
                                      {"waveform_peaks", std::move(peaks)},
                                      {"silence_segments", std::move(silences)},
                                  });
    return ExitCode::ok;
  }

  std::cout << std::fixed << std::setprecision(2) << "Audio Analysis: " << file_path << "\n"
            << "  Duration: " << r.duration_ms << " ms | " << r.sample_rate << " Hz, "
            << r.channel_count << " ch\n"
            << "  Loudness: integrated=" << r.integrated_lufs
            << " LUFS, max_short_term=" << r.max_short_term_lufs
            << " LUFS, max_momentary=" << r.max_momentary_lufs
            << " LUFS, true_peak=" << r.true_peak_dbtp << " dBTP\n"
            << "  Waveform bins: " << r.waveform_peaks.size()
            << " | Silence segments: " << r.silence_segments.size() << "\n";
  return ExitCode::ok;
}

ExitCode cmd_audio(const std::vector<std::string>& args) {
  const bool json_mode = has_json_flag(args);
  if (args.size() < 2 || args[1] == "--help" || args[1] == "-h") {
    std::cout << "Usage: yacut audio analyze <file> [--silence-db N] [--min-silence-ms N]\n"
                 "  [--peak-ms N] [--json]\n";
    return ExitCode::ok;
  }
  if (args[1] == "analyze") {
    return cmd_audio_analyze(args);
  }
  return emit_error(json_mode, "audio", "invalid_argument",
                    "unknown audio subcommand: " + args[1], ExitCode::usage_error);
}

}  // namespace

ExitCode run_cli(const std::vector<std::string>& args) {
  if (args.empty()) {
    print_usage(std::cout);
    return ExitCode::usage_error;
  }

  const std::string& cmd = args[0];
  if (cmd == "--help" || cmd == "-h" || cmd == "help") {
    print_usage(std::cout);
    return ExitCode::ok;
  }
  if (cmd == "--version" || cmd == "-v" || cmd == "version") {
    if (has_json_flag(args)) {
      emit_json_ok("version", {{"version", core::version()}});
    } else {
      std::cout << "yacut " << core::version() << "\n";
    }
    return ExitCode::ok;
  }
  if (cmd == "presets") {
    return cmd_presets(args);
  }
  if (cmd == "probe") {
    return cmd_probe(args);
  }
  if (cmd == "inspect-video") {
    return cmd_inspect_video(args);
  }
  if (cmd == "extract-audio") {
    return cmd_extract_audio(args);
  }
  if (cmd == "validate") {
    return cmd_validate(args);
  }
  if (cmd == "export") {
    return cmd_export(args);
  }
  if (cmd == "audio") {
    return cmd_audio(args);
  }

  return emit_error(has_json_flag(args), cmd, "unknown_command",
                    "unknown command: " + cmd, ExitCode::usage_error);
}

}  // namespace yacut::cli
