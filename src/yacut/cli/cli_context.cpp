// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "cli_internal.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <mutex>
#include <thread>
#include <utility>

#include "yacut/draft/draft_asset.hpp"
#include "yacut/sdk.hpp"

namespace yacut::cli {

// ---- CliCancelSource::Impl & ScopedCancelHook ------------------------------

struct CliCancelSource::Impl {
  mutable std::mutex mutex;
  std::condition_variable cv;
  std::atomic<bool> cancelled{false};
  std::uint64_t next_hook_id = 1;
  std::uint64_t active_hook_id = 0;
  std::function<void()> hook;
  bool invoking = false;
  std::thread::id invoking_thread{};
};

struct CliCancelHookAccess {
  static std::uint64_t attach(const std::shared_ptr<CliCancelSource>& source,
                              std::function<void()> hook) {
    if (!source || !source->impl_ || !hook) {
      return 0;
    }
    auto& impl = *source->impl_;
    std::function<void()> immediate_hook;
    std::uint64_t assigned_id = 0;
    {
      std::lock_guard<std::mutex> lock(impl.mutex);
      if (impl.cancelled.load(std::memory_order_acquire)) {
        immediate_hook = std::move(hook);
      } else {
        assigned_id = impl.next_hook_id++;
        impl.active_hook_id = assigned_id;
        impl.hook = std::move(hook);
      }
    }
    if (immediate_hook) {
      try {
        immediate_hook();
      } catch (...) {
        // Cancel hooks are best-effort and must not escape cancel registration.
        return 0;
      }
      return 0;
    }
    return assigned_id;
  }

  static void detach(const std::shared_ptr<CliCancelSource>& source, std::uint64_t hook_id) {
    if (!source || !source->impl_ || hook_id == 0) {
      return;
    }
    auto& impl = *source->impl_;
    std::unique_lock<std::mutex> lock(impl.mutex);
    if (impl.active_hook_id == hook_id) {
      impl.hook = {};
      impl.active_hook_id = 0;
    }
    // Wait for any in-flight cancel() callback on another thread to return
    // before the caller destroys local objects referenced by the hook.
    impl.cv.wait(lock, [&]() {
      return !impl.invoking || impl.invoking_thread == std::this_thread::get_id();
    });
  }
};

CliCancelSource::CliCancelSource() : impl_(std::make_shared<Impl>()) {}
CliCancelSource::~CliCancelSource() = default;

void CliCancelSource::cancel() noexcept {
  if (!impl_) {
    return;
  }
  auto& impl = *impl_;
  std::function<void()> to_invoke;
  {
    std::lock_guard<std::mutex> lock(impl.mutex);
    impl.cancelled.store(true, std::memory_order_release);
    if (impl.hook) {
      to_invoke = std::move(impl.hook);
      impl.hook = {};
      impl.active_hook_id = 0;
      impl.invoking = true;
      impl.invoking_thread = std::this_thread::get_id();
    }
  }
  if (to_invoke) {
    try {
      to_invoke();
    } catch (...) {
      // Cancel hooks are best-effort inside noexcept cancel().
      (void)0;
    }
    {
      std::lock_guard<std::mutex> lock(impl.mutex);
      impl.invoking = false;
      impl.invoking_thread = std::thread::id{};
    }
    impl.cv.notify_all();
  }
}

bool CliCancelSource::is_cancelled() const noexcept {
  return impl_ && impl_->cancelled.load(std::memory_order_acquire);
}

ScopedCancelHook::ScopedCancelHook(std::shared_ptr<CliCancelSource> source,
                                   std::function<void()> hook)
    : source_(std::move(source)) {
  hook_id_ = CliCancelHookAccess::attach(source_, std::move(hook));
}

ScopedCancelHook::~ScopedCancelHook() { CliCancelHookAccess::detach(source_, hook_id_); }

// ---- CliContext ------------------------------------------------------------

CliContext::CliContext(CliResult& result, const CliRunOptions& options,
                       std::string effective_working_dir, std::string effective_sandbox_root,
                       bool effective_default_json,
                       std::shared_ptr<CliCancelSource> cancel_source)
    : result_(result),
      on_stdout_(options.on_stdout),
      on_stderr_(options.on_stderr),
      capture_output_(options.capture_output),
      working_dir_(std::move(effective_working_dir)),
      sandbox_root_(std::move(effective_sandbox_root)),
      default_json_(effective_default_json),
      cancel_source_(std::move(cancel_source)) {}

void CliContext::write_stdout(std::string_view text) {
  if (text.empty()) {
    return;
  }
  std::lock_guard<std::mutex> lock(io_mutex_);
  if (capture_output_) {
    result_.stdout_text.append(text.data(), text.size());
  }
  if (on_stdout_) {
    on_stdout_(text);
  }
}

void CliContext::write_stderr(std::string_view text) {
  if (text.empty()) {
    return;
  }
  std::lock_guard<std::mutex> lock(io_mutex_);
  if (capture_output_) {
    result_.stderr_text.append(text.data(), text.size());
  }
  if (on_stderr_) {
    on_stderr_(text);
  }
}

bool CliContext::is_cancelled() const noexcept {
  return cancel_source_ && cancel_source_->is_cancelled();
}

bool CliContext::effective_json(const std::vector<std::string>& args) const {
  return default_json_ || has_json_flag(args);
}

namespace {

bool is_path_within_root(const std::filesystem::path& target,
                         const std::filesystem::path& root) {
  std::error_code ec;
  std::filesystem::path norm_root = std::filesystem::weakly_canonical(root, ec);
  if (ec) {
    norm_root = root.lexically_normal();
  }
  ec.clear();
  std::filesystem::path norm_target = std::filesystem::weakly_canonical(target, ec);
  if (ec) {
    norm_target = target.lexically_normal();
  }
  const std::filesystem::path rel = norm_target.lexically_relative(norm_root);
  if (rel.empty()) {
    return false;
  }
  const auto first = rel.begin();
  return first != rel.end() && *first != "..";
}

class CliAssetOpener final : public draft::AssetOpener {
 public:
  core::Status open(std::string_view, std::string_view path) override {
    std::error_code ec;
    const std::filesystem::path fs_path = path_from_utf8(path);
    if (std::filesystem::is_regular_file(fs_path, ec) && !ec) {
      return {};
    }
    ec.clear();
    if (std::filesystem::is_directory(fs_path, ec) && !ec) {
      if (std::filesystem::is_regular_file(fs_path / "manifest.json", ec) ||
          std::filesystem::is_regular_file(fs_path / "package.json", ec)) {
        return {};
      }
    }
    return core::ErrorCode::container_open_failed;
  }
};

}  // namespace

std::optional<std::string> CliContext::resolve_path(std::string_view raw_path,
                                                    std::string& out_err_code,
                                                    std::string& out_err_msg) const {
  if (raw_path.empty()) {
    out_err_code = "invalid_argument";
    out_err_msg = "empty path argument";
    return std::nullopt;
  }

  std::filesystem::path p = path_from_utf8(raw_path);
  if (p.is_relative() && !working_dir_.empty()) {
    p = (path_from_utf8(working_dir_) / p).lexically_normal();
  }

  if (!sandbox_root_.empty()) {
    std::filesystem::path candidate = p;
    if (candidate.is_relative()) {
      std::error_code ec;
      const std::filesystem::path abs = std::filesystem::absolute(candidate, ec);
      if (!ec) {
        candidate = abs;
      }
    }
    std::filesystem::path root = path_from_utf8(sandbox_root_);
    if (root.is_relative() && !working_dir_.empty()) {
      root = (path_from_utf8(working_dir_) / root).lexically_normal();
    }
    if (!is_path_within_root(candidate, root)) {
      out_err_code = "path_outside_sandbox";
      out_err_msg = "path escapes sandbox_root: " + std::string(raw_path);
      return std::nullopt;
    }
    return utf8_from_path(candidate);
  }

  if (working_dir_.empty()) {
    return std::string(raw_path);
  }
  return utf8_from_path(p);
}

void CliContext::emit_json_ok(std::string_view command, const json& data) {
  const json envelope = {
      {"ok", true},
      {"command", command},
      {"data", data},
  };
  write_stdout(envelope.dump() + "\n");
}

ExitCode CliContext::emit_error(bool json_mode, std::string_view command, std::string_view code,
                                std::string_view message, ExitCode exit_code,
                                const std::optional<json>& extra_data) {
  if (json_mode) {
    json envelope = {
        {"ok", false},
        {"command", command},
        {"error", {{"code", code}, {"message", message}}},
    };
    if (extra_data.has_value()) {
      envelope["data"] = *extra_data;
    }
    write_stdout(envelope.dump() + "\n");
  } else {
    write_stderr("Error [" + std::string(code) + "]: " + std::string(message) + "\n");
  }
  return exit_code;
}

ExitCode CliContext::emit_cancelled(bool json_mode, std::string_view command) {
  return emit_error(json_mode, command, "cancelled", "command cancelled", ExitCode::cancelled);
}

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

std::string resolve_resource_root(std::string_view draft_path, const std::string& explicit_root) {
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
    case core::ErrorCode::session_invalidated: return "session_invalidated";
    case core::ErrorCode::render_failed: return "render_failed";
    case core::ErrorCode::surface_lost: return "surface_lost";
    case core::ErrorCode::device_lost: return "device_lost";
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

// ---- Platform backend registration & draft editor opener -------------------

void register_platform_backends(core::BackendRegistry& registry) {
  static_cast<void>(yacut::register_default_backends(registry));
}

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

}  // namespace yacut::cli
