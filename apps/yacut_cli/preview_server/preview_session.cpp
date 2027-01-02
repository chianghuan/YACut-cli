// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "preview_server/preview_session.hpp"
#include "preview_server/platform_process.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <utility>

#include <nlohmann/json.hpp>

#include "preview_common/preview_host.hpp"
#include "yacut/sdk.hpp"

#if defined(_WIN32)
#include "yacut/platform/windows/wasapi_audio_output.hpp"
#elif defined(__APPLE__)
#include "yacut/platform/macos/coreaudio_output.hpp"
#endif

namespace yacut::preview_server {

namespace {

using json = nlohmann::json;

std::filesystem::path path_from_utf8(const std::string& utf8) {
  const std::u8string u8(utf8.begin(), utf8.end());
  return std::filesystem::path(u8);
}

struct PreviewDims {
  float scale = 1.0F;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
};

PreviewDims compute_preview_dims(std::uint32_t canvas_w, std::uint32_t canvas_h,
                                 std::uint32_t max_edge) noexcept {
  PreviewDims out{};
  if (canvas_w == 0 || canvas_h == 0) {
    return out;
  }
  const std::uint32_t max_dim = std::max(canvas_w, canvas_h);
  float scale = 1.0F;
  if (max_edge > 0 && max_dim > max_edge) {
    scale = static_cast<float>(max_edge) / static_cast<float>(max_dim);
  }
  out.scale = std::clamp(scale, 0.1F, 1.0F);
  auto align_even = [](std::uint32_t v) noexcept -> std::uint32_t {
    return std::max<std::uint32_t>(2U, v & ~1U);
  };
  out.width = align_even(
      static_cast<std::uint32_t>(std::lround(static_cast<float>(canvas_w) * out.scale)));
  out.height = align_even(
      static_cast<std::uint32_t>(std::lround(static_cast<float>(canvas_h) * out.scale)));
  return out;
}

const char* change_level_to_string(yacut::draft::DraftChangeLevel level) noexcept {
  switch (level) {
    case yacut::draft::DraftChangeLevel::none:
      return "none";
    case yacut::draft::DraftChangeLevel::l1_params:
      return "l1_params";
    case yacut::draft::DraftChangeLevel::l2_topology:
      return "l2_topology";
    case yacut::draft::DraftChangeLevel::l3_media:
      return "l3_media";
  }
  return "l3_media";
}

}  // namespace

PreviewSession::PreviewSession(WsServer& ws, SessionConfig config,
                               std::function<void()> on_shutdown_request)
    : ws_(ws),
      config_(config),
      on_shutdown_request_(std::move(on_shutdown_request)),
      thumbnails_(std::make_unique<ThumbnailService>()),
      exporter_(std::make_unique<ExportRunner>(
          [this](const std::string& payload) { ws_.broadcast_text(payload); })),
      preview_max_edge_(config.max_edge),
      preview_fps_(config.fps) {
  surface_ = std::make_shared<WebStreamVideoSurface>(
      nullptr, config_.jpeg_quality,
      [this](const std::uint8_t* data, std::size_t size) { ws_.broadcast_binary(data, size); },
      [this]() -> std::uint8_t { return current_state_code(); });
}

PreviewSession::~PreviewSession() { shutdown(); }

std::uint8_t PreviewSession::current_state_code() const noexcept {
  return last_state_code_.load(std::memory_order_relaxed);
}

const char* PreviewSession::state_code_to_string(std::uint8_t code) noexcept {
  switch (code) {
    case 1U:
      return "playing";
    case 2U:
      return "paused";
    case 3U:
      return "scrubbing";
    case 0U:
    default:
      return "stopped";
  }
}

std::uint8_t PreviewSession::transport_to_code(yacut::core::TransportState st,
                                               bool scrubbing) noexcept {
  if (scrubbing) {
    return 3U;
  }
  switch (st) {
    case yacut::core::TransportState::stopped:
      return 0U;
    case yacut::core::TransportState::playing:
      return 1U;
    case yacut::core::TransportState::paused:
      return 2U;
  }
  return 0U;
}

std::shared_ptr<yacut::hal::IAudioOutput> PreviewSession::create_platform_audio_output(
    yacut::editor::YACutEditor& editor) {
#if defined(_WIN32)
  (void)editor;
  return std::make_shared<yacut::platform::windows::DesktopAudioOutput>();
#elif defined(__APPLE__)
  (void)editor;
  return std::make_shared<yacut::platform::macos::DesktopAudioOutput>();
#else
  const auto devices = editor.backends().available(yacut::core::BackendKind::audio_device);
  for (const auto& info : devices) {
    auto created = editor.backends().create(yacut::core::BackendKind::audio_device, info.name);
    if (created && created.value()) {
      auto* wrapper = dynamic_cast<yacut::hal::AudioOutputBackend*>(created.value().get());
      if (wrapper != nullptr) {
        std::unique_ptr<yacut::hal::IAudioOutput> out = wrapper->take_output();
        if (out) {
          return std::shared_ptr<yacut::hal::IAudioOutput>(std::move(out));
        }
      }
    }
  }
  return nullptr;
#endif
}

std::unique_ptr<yacut::hal::IImageEncoder> PreviewSession::create_image_encoder(
    yacut::editor::YACutEditor& editor) {
  const auto encoders = editor.backends().available(yacut::core::BackendKind::image_encoder);
  for (const auto& info : encoders) {
    auto created = editor.backends().create(yacut::core::BackendKind::image_encoder, info.name);
    if (created && created.value()) {
      if (dynamic_cast<yacut::hal::IImageEncoder*>(created.value().get()) != nullptr) {
        return std::unique_ptr<yacut::hal::IImageEncoder>(
            static_cast<yacut::hal::IImageEncoder*>(created.value().release()));
      }
    }
  }
  return nullptr;
}

bool PreviewSession::load_draft(const std::string& draft_path, const std::string& resource_root,
                                const std::string& note) {
  auto set_error_and_broadcast = [&](std::string err) {
    {
      std::lock_guard<std::mutex> mlock(metadata_mutex_);
      last_error_ = std::move(err);
    }
    broadcast_state();
  };

  std::lock_guard<std::mutex> lock(engine_mutex_);

  if (draft_path.empty()) {
    set_error_and_broadcast("draft_path is empty");
    return false;
  }

  std::filesystem::path fs_path = path_from_utf8(draft_path);
  std::string effective_draft_path = draft_path;
  std::string effective_root = resource_root;
  std::string workspace_fallback_warning;
  std::string draft_json;
  std::string resolved_root;
  bool is_empty_workspace = false;

  auto validate_draft_v1_text = [](const std::string& text, const std::string& label,
                                   std::string& err_out) -> bool {
    if (text.empty()) {
      err_out = "Draft file is empty: " + label;
      return false;
    }
    const json parsed = json::parse(text, nullptr, /*allow_exceptions=*/false);
    if (parsed.is_discarded() || !parsed.is_object()) {
      err_out = "Invalid JSON syntax — not a valid YACut draft: " + label;
      return false;
    }
    const bool has_valid_version = parsed.contains("version") &&
                                   parsed["version"].is_number_integer() &&
                                   parsed["version"].get<int>() == 1;
    const bool has_canvas = parsed.contains("canvas") && parsed["canvas"].is_object();
    const bool has_tracks = parsed.contains("tracks") && parsed["tracks"].is_array();
    if (!has_valid_version || !has_canvas || !has_tracks) {
      err_out = "Not a valid YACut Draft v1 file (requires version=1, canvas, and tracks): " + label;
      return false;
    }
    return true;
  };

  constexpr const char* kEmptyWorkspaceDraftJson =
      R"({"version":1,"canvas":{"width":1920,"height":1080},"assets":{},"tracks":[]})";

  std::error_code ec;
  if (std::filesystem::is_directory(fs_path, ec) && !ec) {
    // Ensure standard YACut workspace subdirectories exist.
    std::filesystem::create_directories(fs_path / "effects", ec);
    std::filesystem::create_directories(fs_path / "media", ec);
    std::filesystem::create_directories(fs_path / "subtitles", ec);
    ec.clear();

    resolved_root = effective_root.empty() ? path_to_utf8(fs_path) : effective_root;
    const std::filesystem::path candidate = fs_path / "draft.json";
    if (std::filesystem::is_regular_file(candidate, ec) && !ec) {
      std::string candidate_text;
      {
        std::ifstream ifs(candidate, std::ios::binary);
        if (ifs) {
          candidate_text.assign(std::istreambuf_iterator<char>(ifs),
                                std::istreambuf_iterator<char>());
        }
      }
      std::string val_err;
      if (validate_draft_v1_text(candidate_text, path_to_utf8(candidate), val_err)) {
        draft_json = std::move(candidate_text);
        fs_path = candidate;
        effective_draft_path = path_to_utf8(candidate);
      } else {
        // Preserve the original invalid draft.json untouched and open an in-memory empty draft.
        draft_json = kEmptyWorkspaceDraftJson;
        effective_draft_path = path_to_utf8(fs_path);
        is_empty_workspace = true;
        workspace_fallback_warning =
            "Existing draft.json in workspace is invalid (kept untouched; opened empty workspace): " +
            val_err;
      }
    } else {
      // Workspace directory has no draft.json yet — open an in-memory empty workspace draft.
      draft_json = kEmptyWorkspaceDraftJson;
      effective_draft_path = path_to_utf8(fs_path);
      is_empty_workspace = true;
    }
  } else {
    if (!std::filesystem::is_regular_file(fs_path, ec) || ec) {
      set_error_and_broadcast("File not found: " + effective_draft_path);
      return false;
    }

    if (yacut::preview_common::has_json_suffix(fs_path)) {
      {
        std::ifstream ifs(fs_path, std::ios::binary);
        if (!ifs) {
          set_error_and_broadcast("Failed to open draft file: " + effective_draft_path);
          return false;
        }
        draft_json.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
      }
      std::string val_err;
      if (!validate_draft_v1_text(draft_json, effective_draft_path, val_err)) {
        set_error_and_broadcast(val_err);
        return false;
      }
      resolved_root = effective_root.empty()
                          ? yacut::preview_common::resolve_resource_root(fs_path)
                          : effective_root;
    } else {
      yacut::preview_common::PreviewOptions opts{};
      opts.fps = config_.fps;
      opts.prefer_gpu = config_.prefer_gpu;
      opts.input_path = fs_path;
      const auto prepared = yacut::preview_common::prepare_draft(opts);
      if (!prepared.has_value()) {
        set_error_and_broadcast("Failed to probe media file: " + effective_draft_path);
        return false;
      }
      draft_json = prepared->draft_json;
      resolved_root = effective_root.empty() ? prepared->resource_root : effective_root;
    }
  }

  // Cleanly detach any previous editor instance.
  detach_editor_locked();
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    loaded_ = false;
  }
  suspended_ = false;
  surface_->clear_last_packet();

  // Empty workspace (no draft.json yet, or preserved invalid draft.json): enter guided
  // workspace-ready state cleanly without throwing "Draft has no playable clips".
  if (is_empty_workspace) {
    {
      std::lock_guard<std::mutex> mlock(metadata_mutex_);
      loaded_ = true;
      draft_path_ = effective_draft_path;
      resource_root_ = resolved_root;
      duration_ns_ = 0;
      fps_ = static_cast<double>(config_.fps);
      canvas_width_ = 1920;
      canvas_height_ = 1080;
      preview_max_edge_ = config_.max_edge;
      preview_width_ = 0;
      preview_height_ = 0;
      preview_fps_ = config_.fps;
      if (!workspace_fallback_warning.empty()) {
        last_error_ = workspace_fallback_warning;
      } else {
        last_error_.reset();
      }
    }
    hibernated_ = false;
    last_pts_ns_.store(0, std::memory_order_relaxed);
    last_state_code_.store(0U, std::memory_order_relaxed);
    broadcast_state();
    return true;
  }

  auto opener = std::make_shared<yacut::preview_common::DesktopAssetOpener>();
  yacut::editor::EditorConfig editor_cfg{};
  editor_cfg.resource_root = resolved_root;
  editor_cfg.asset_opener = opener;
  editor_cfg.fps = yacut::core::RationalFps{config_.fps, 1};
  editor_cfg.prefer_gpu = config_.prefer_gpu;

  auto created = yacut::editor::YACutEditor::create(std::move(editor_cfg));
  if (!created) {
    set_error_and_broadcast("Failed to create YACutEditor");
    return false;
  }
  editor_ = std::move(created.value());
  static_cast<void>(yacut::register_default_backends(editor_->backends()));

  auto img_encoder = create_image_encoder(*editor_);
  if (!img_encoder) {
    editor_.reset();
    set_error_and_broadcast("No hal::IImageEncoder backend available");
    return false;
  }
  surface_->set_encoder(std::move(img_encoder));

  const yacut::core::Status load_st = editor_->load(draft_json);
  if (!load_st.ok()) {
    editor_.reset();
    set_error_and_broadcast(
        "Failed to load draft (error code " + std::to_string(static_cast<int>(load_st.error())) +
        ")");
    return false;
  }

  if (editor_->duration().count() <= 0) {
    editor_.reset();
    set_error_and_broadcast("Draft has no playable clips (duration is 0)");
    return false;
  }

  const std::uint32_t w = editor_->canvas_width();
  const std::uint32_t h = editor_->canvas_height();
  const std::int64_t dur = editor_->duration().count();
  const auto rfps = editor_->fps();
  const double fps = (rfps.den > 0) ? (static_cast<double>(rfps.num) / static_cast<double>(rfps.den))
                                    : static_cast<double>(config_.fps);

  const PreviewDims pdims = compute_preview_dims(w, h, config_.max_edge);
  player_config_ = yacut::editor::PlayerConfig{};
  player_config_.preview_scale = pdims.scale;
  player_config_.fps = yacut::core::RationalFps{config_.fps, 1U};
  player_config_.allow_silent_audio_fallback = true;

  surface_->set_viewport_size(w, h);
  audio_output_ = create_platform_audio_output(*editor_);

  yacut::core::Status attach_st = editor_->attach_surface(surface_, audio_output_, player_config_);
  if (!attach_st.ok() && attach_st.error() == yacut::core::ErrorCode::audio_failed) {
    audio_output_.reset();
    attach_st = editor_->attach_surface(surface_, nullptr, player_config_);
  }
  if (!attach_st.ok()) {
    editor_.reset();
    set_error_and_broadcast("Failed to attach preview surface (error code " +
                            std::to_string(static_cast<int>(attach_st.error())) + ")");
    return false;
  }

  float vol = 1.0F;
  bool mut = false;
  double spd = 1.0;
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    loaded_ = true;
    draft_path_ = effective_draft_path;
    resource_root_ = resolved_root;
    duration_ns_ = dur;
    fps_ = fps;
    canvas_width_ = w;
    canvas_height_ = h;
    preview_max_edge_ = config_.max_edge;
    preview_width_ = pdims.width;
    preview_height_ = pdims.height;
    preview_fps_ = config_.fps;
    if (!workspace_fallback_warning.empty()) {
      last_error_ = workspace_fallback_warning;
    } else {
      last_error_.reset();
    }
    vol = volume_;
    mut = muted_;
    spd = speed_;
  }
  hibernated_ = false;
  last_pts_ns_.store(0, std::memory_order_relaxed);
  last_state_code_.store(2U, std::memory_order_relaxed);  // paused at 0

  auto& player = editor_->player();
  static_cast<void>(player.set_volume(vol));
  static_cast<void>(player.set_mute(mut));
  static_cast<void>(player.set_speed(spd));
  install_progress_callback_locked();

  // Synchronously present the first frame at t=0.
  static_cast<void>(player.seek(std::chrono::nanoseconds::zero()));

  if (thumbnails_) {
    thumbnails_->configure_from_document(editor_->document(), resolved_root, dur / 1'000'000, fps);
  }
  if (yacut::preview_common::has_json_suffix(fs_path)) {
    record_draft_file_stamp(fs_path);
    record_draft_history_snapshot(draft_path, resource_root, "open", note);
  } else {
    std::lock_guard<std::mutex> wlock(watch_mutex_);
    watch_has_stamp_ = false;
    watch_pending_ = false;
  }
  broadcast_state();
  broadcast_timeline();
  broadcast_agent_status("updated");
  return true;
}

void PreviewSession::record_draft_file_stamp(const std::filesystem::path& fs_path) {
  std::error_code ec1;
  std::error_code ec2;
  const auto mtime = std::filesystem::last_write_time(fs_path, ec1);
  const auto size = std::filesystem::file_size(fs_path, ec2);
  std::lock_guard<std::mutex> wlock(watch_mutex_);
  if (!ec1 && !ec2) {
    watch_loaded_mtime_ = mtime;
    watch_loaded_size_ = size;
    watch_has_stamp_ = true;
    watch_pending_ = false;
  }
}

void PreviewSession::broadcast_reload_error(std::string_view error) {
  json j;
  j["type"] = "reload_error";
  j["error"] = error;
  ws_.broadcast_text(j.dump());
}

bool PreviewSession::reload_current_draft() {
  std::string path;
  std::string root;
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    path = draft_path_;
    root = resource_root_;
  }
  if (path.empty()) {
    broadcast_reload_error("No draft loaded");
    return false;
  }
  const std::filesystem::path fs_path = path_from_utf8(path);
  if (!yacut::preview_common::has_json_suffix(fs_path)) {
    return false;
  }

  std::string draft_json;
  {
    std::ifstream ifs(fs_path, std::ios::binary);
    if (!ifs) {
      broadcast_reload_error("Failed to open draft file: " + path);
      return false;
    }
    draft_json.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
  }
  if (draft_json.empty()) {
    broadcast_reload_error("Draft file is empty");
    return false;
  }

  const json parsed = json::parse(draft_json, nullptr, /*allow_exceptions=*/false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    broadcast_reload_error("Invalid JSON syntax in draft file");
    return false;
  }

  bool fallback_full_load = false;
  std::int64_t clamped_pts = 0;
  std::string level_str = "l3_media";
  {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    bool is_loaded = false;
    std::uint32_t old_w = 0;
    std::uint32_t old_h = 0;
    float vol = 1.0F;
    bool mut = false;
    double spd = 1.0;
    {
      std::lock_guard<std::mutex> mlock(metadata_mutex_);
      is_loaded = loaded_;
      old_w = canvas_width_;
      old_h = canvas_height_;
      vol = volume_;
      mut = muted_;
      spd = speed_;
    }

    if (!editor_ || !is_loaded || hibernated_) {
      fallback_full_load = true;
    } else {
      auto& player_before = editor_->player();
      if (scrubbing_) {
        static_cast<void>(player_before.end_scrub());
        scrubbing_ = false;
        scrub_was_playing_ = false;
      }
      const auto snap = player_before.snapshot();
      const bool was_playing = (snap.state == yacut::core::TransportState::playing);
      const std::int64_t saved_pts_ns = snap.playhead.count();
      if (was_playing) {
        static_cast<void>(player_before.pause());
      }

      const yacut::core::Status load_st = editor_->load(draft_json);
      if (!load_st.ok()) {
        if (was_playing) {
          static_cast<void>(player_before.play());
          last_state_code_.store(1U, std::memory_order_relaxed);
        }
        broadcast_reload_error("Failed to reload draft (error code " +
                               std::to_string(static_cast<int>(load_st.error())) + ")");
        return false;
      }

      level_str = change_level_to_string(editor_->last_change_level());
      const std::uint32_t w = editor_->canvas_width();
      const std::uint32_t h = editor_->canvas_height();
      const std::int64_t dur = editor_->duration().count();
      const auto rfps = editor_->fps();
      const double fps =
          (rfps.den > 0) ? (static_cast<double>(rfps.num) / static_cast<double>(rfps.den))
                         : static_cast<double>(config_.fps);
      const PreviewDims pdims = compute_preview_dims(w, h, config_.max_edge);

      const bool viewport_changed =
          (w != old_w) || (h != old_h) ||
          (std::abs(pdims.scale - player_config_.preview_scale) > 1e-4F);
      if (viewport_changed) {
        surface_->set_viewport_size(w, h);
        editor_->player().set_progress_callback({});
        static_cast<void>(editor_->detach_surface());
        audio_output_.reset();
        audio_output_ = create_platform_audio_output(*editor_);
        player_config_.preview_scale = pdims.scale;
        yacut::core::Status attach_st =
            editor_->attach_surface(surface_, audio_output_, player_config_);
        if (!attach_st.ok() && attach_st.error() == yacut::core::ErrorCode::audio_failed) {
          audio_output_.reset();
          attach_st = editor_->attach_surface(surface_, nullptr, player_config_);
        }
        if (!attach_st.ok()) {
          broadcast_reload_error("Failed to re-attach preview surface (error code " +
                                 std::to_string(static_cast<int>(attach_st.error())) + ")");
          return false;
        }
        auto& reattached_player = editor_->player();
        static_cast<void>(reattached_player.set_volume(vol));
        static_cast<void>(reattached_player.set_mute(mut));
        static_cast<void>(reattached_player.set_speed(spd));
        install_progress_callback_locked();
      }

      {
        std::lock_guard<std::mutex> mlock(metadata_mutex_);
        duration_ns_ = dur;
        fps_ = fps;
        canvas_width_ = w;
        canvas_height_ = h;
        preview_width_ = pdims.width;
        preview_height_ = pdims.height;
        last_error_.reset();
      }

      clamped_pts = std::clamp<std::int64_t>(saved_pts_ns, 0, std::max<std::int64_t>(0, dur));
      auto& player = editor_->player();
      static_cast<void>(player.seek(std::chrono::nanoseconds{clamped_pts}));
      last_pts_ns_.store(clamped_pts, std::memory_order_relaxed);
      if (was_playing) {
        static_cast<void>(player.play());
        last_state_code_.store(1U, std::memory_order_relaxed);
      } else {
        last_state_code_.store(2U, std::memory_order_relaxed);
      }

      if (thumbnails_) {
        thumbnails_->configure_from_document(editor_->document(), root, dur / 1'000'000, fps);
      }
    }
  }

  if (fallback_full_load) {
    if (!load_draft(path, root)) {
      broadcast_reload_error("Failed to reload draft");
      return false;
    }
    clamped_pts = last_pts_ns_.load(std::memory_order_relaxed);
    json reloaded;
    reloaded["type"] = "draft_reloaded";
    reloaded["pts_ns"] = clamped_pts;
    reloaded["change_level"] = level_str;
    ws_.broadcast_text(reloaded.dump());
    return true;
  }

  broadcast_state();
  broadcast_timeline();
  record_draft_history_snapshot(path, root, "update", {});
  json reloaded;
  reloaded["type"] = "draft_reloaded";
  reloaded["pts_ns"] = clamped_pts;
  reloaded["change_level"] = level_str;
  ws_.broadcast_text(reloaded.dump());
  return true;
}

void PreviewSession::poll_watch() {
  std::string path;
  bool is_loaded = false;
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    path = draft_path_;
    is_loaded = loaded_;
  }
  if (path.empty() || !is_loaded) {
    return;
  }
  const std::filesystem::path fs_path = path_from_utf8(path);
  if (!yacut::preview_common::has_json_suffix(fs_path)) {
    return;
  }

  std::error_code ec1;
  std::error_code ec2;
  const auto mtime = std::filesystem::last_write_time(fs_path, ec1);
  const auto size = std::filesystem::file_size(fs_path, ec2);
  if (ec1 || ec2) {
    return;
  }

  bool trigger_reload = false;
  const auto now = std::chrono::steady_clock::now();
  {
    std::lock_guard<std::mutex> wlock(watch_mutex_);
    if (!watch_has_stamp_) {
      watch_loaded_mtime_ = mtime;
      watch_loaded_size_ = size;
      watch_has_stamp_ = true;
      watch_pending_ = false;
      return;
    }
    if (mtime == watch_loaded_mtime_ && size == watch_loaded_size_) {
      watch_pending_ = false;
      return;
    }
    if (!watch_pending_ || mtime != watch_pending_mtime_ || size != watch_pending_size_) {
      watch_pending_ = true;
      watch_pending_mtime_ = mtime;
      watch_pending_size_ = size;
      watch_pending_since_ = now;
      return;
    }
    if ((now - watch_pending_since_) >= std::chrono::milliseconds(250)) {
      watch_pending_ = false;
      watch_loaded_mtime_ = mtime;
      watch_loaded_size_ = size;
      trigger_reload = true;
    }
  }

  if (trigger_reload) {
    static_cast<void>(reload_current_draft());
  }
}

bool PreviewSession::set_canvas_aspect(std::uint32_t width, std::uint32_t height,
                                       std::string& error_out) {
  if (width < 2U || height < 2U || width > 8192U || height > 8192U || (width % 2U) != 0U ||
      (height % 2U) != 0U) {
    error_out = "Canvas width and height must be positive even integers (2..8192)";
    broadcast_reload_error(error_out);
    return false;
  }

  std::string path;
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    path = draft_path_;
  }
  if (path.empty()) {
    error_out = "No draft loaded";
    broadcast_reload_error(error_out);
    return false;
  }
  const std::filesystem::path fs_path = path_from_utf8(path);
  if (!yacut::preview_common::has_json_suffix(fs_path)) {
    error_out = "Current preview source is not a JSON draft";
    broadcast_reload_error(error_out);
    return false;
  }

  std::string raw;
  {
    std::ifstream ifs(fs_path, std::ios::binary);
    if (!ifs) {
      error_out = "Failed to open draft file for aspect update: " + path;
      broadcast_reload_error(error_out);
      return false;
    }
    raw.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
  }

  json doc = json::parse(raw, nullptr, /*allow_exceptions=*/false);
  if (doc.is_discarded() || !doc.is_object()) {
    error_out = "Failed to parse draft JSON for aspect update";
    broadcast_reload_error(error_out);
    return false;
  }

  if (!doc.contains("canvas") || !doc["canvas"].is_object()) {
    doc["canvas"] = json::object();
  }
  doc["canvas"]["width"] = width;
  doc["canvas"]["height"] = height;

  const std::string serialized = doc.dump(2) + "\n";
  {
    std::ofstream ofs(fs_path, std::ios::binary | std::ios::trunc);
    if (!ofs) {
      error_out = "Failed to write updated draft file: " + path;
      broadcast_reload_error(error_out);
      return false;
    }
    ofs.write(serialized.data(), static_cast<std::streamsize>(serialized.size()));
    ofs.flush();
    if (!ofs) {
      error_out = "Failed to flush updated draft file: " + path;
      broadcast_reload_error(error_out);
      return false;
    }
  }

  record_draft_file_stamp(fs_path);
  return reload_current_draft();
}

void PreviewSession::install_progress_callback_locked() {
  if (!editor_) {
    return;
  }
  editor_->player().set_progress_callback([this](const yacut::core::TransportSnapshot& snap) {
    const std::uint8_t prev = last_state_code_.load(std::memory_order_relaxed);
    const bool is_scrub = (prev == 3U);
    const std::uint8_t code = transport_to_code(snap.state, is_scrub);
    last_pts_ns_.store(snap.playhead.count(), std::memory_order_relaxed);
    if (!is_scrub) {
      last_state_code_.store(code, std::memory_order_relaxed);
    }

    const auto now = std::chrono::steady_clock::now();
    bool should_broadcast = false;
    {
      std::lock_guard<std::mutex> pb_lock(progress_broadcast_mutex_);
      const bool state_changed = (code != last_broadcast_state_code_);
      if (state_changed || (now - last_progress_broadcast_) >= std::chrono::milliseconds(100)) {
        last_progress_broadcast_ = now;
        last_broadcast_state_code_ = code;
        should_broadcast = true;
      }
    }
    if (should_broadcast) {
      // Safe: build_state_json_impl() only acquires leaf metadata_mutex_, never engine_mutex_.
      ws_.broadcast_text(build_state_json_impl());
    }
  });
}

void PreviewSession::apply_preview_settings(std::optional<std::uint32_t> max_edge,
                                            std::optional<std::uint32_t> fps) {
  std::lock_guard<std::mutex> lock(engine_mutex_);

  if (max_edge.has_value()) {
    const std::uint32_t val = *max_edge;
    config_.max_edge = (val == 0U) ? 0U : std::clamp<std::uint32_t>(val, 320U, 4096U);
  }
  if (fps.has_value() && *fps > 0U) {
    config_.fps = std::clamp<std::uint32_t>(*fps, 12U, 120U);
  }

  std::uint32_t w = 0;
  std::uint32_t h = 0;
  bool is_loaded = false;
  float vol = 1.0F;
  bool mut = false;
  double spd = 1.0;
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    is_loaded = loaded_;
    w = canvas_width_;
    h = canvas_height_;
    vol = volume_;
    mut = muted_;
    spd = speed_;
  }

  const PreviewDims pdims = compute_preview_dims(w, h, config_.max_edge);
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    preview_max_edge_ = config_.max_edge;
    preview_width_ = pdims.width;
    preview_height_ = pdims.height;
    preview_fps_ = config_.fps;
  }

  if (!editor_ || !is_loaded || suspended_) {
    broadcast_state();
    return;
  }

  auto& player_before = editor_->player();
  if (scrubbing_) {
    static_cast<void>(player_before.end_scrub());
    scrubbing_ = false;
    scrub_was_playing_ = false;
  }
  const auto snap = player_before.snapshot();
  const bool was_playing = (snap.state == yacut::core::TransportState::playing);
  const auto resume_pts = snap.playhead;
  if (was_playing) {
    static_cast<void>(player_before.pause());
  }
  player_before.set_progress_callback({});
  static_cast<void>(editor_->detach_surface());
  audio_output_.reset();
  audio_output_ = create_platform_audio_output(*editor_);

  player_config_.preview_scale = pdims.scale;
  player_config_.fps = yacut::core::RationalFps{config_.fps, 1U};
  yacut::core::Status attach_st = editor_->attach_surface(surface_, audio_output_, player_config_);
  if (!attach_st.ok() && attach_st.error() == yacut::core::ErrorCode::audio_failed) {
    audio_output_.reset();
    attach_st = editor_->attach_surface(surface_, nullptr, player_config_);
  }
  if (!attach_st.ok()) {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    last_error_ = "Failed to apply preview settings (error code " +
                  std::to_string(static_cast<int>(attach_st.error())) + ")";
    broadcast_state();
    return;
  }

  auto& player = editor_->player();
  static_cast<void>(player.set_volume(vol));
  static_cast<void>(player.set_mute(mut));
  static_cast<void>(player.set_speed(spd));
  install_progress_callback_locked();
  static_cast<void>(player.seek(resume_pts));
  last_pts_ns_.store(resume_pts.count(), std::memory_order_relaxed);
  if (was_playing) {
    static_cast<void>(player.play());
    last_state_code_.store(1U, std::memory_order_relaxed);
  } else {
    last_state_code_.store(2U, std::memory_order_relaxed);
  }
  broadcast_state();
}

void PreviewSession::on_client_connect(ClientId client_id) {
  std::string wake_draft;
  std::string wake_root;
  {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    if (hibernated_) {
      hibernated_ = false;
      std::lock_guard<std::mutex> mlock(metadata_mutex_);
      wake_draft = draft_path_;
      wake_root = resource_root_;
    }
  }
  if (!wake_draft.empty()) {
    static_cast<void>(load_draft(wake_draft, wake_root));
  }

  std::string state_json;
  std::string notes_json;
  std::string timeline_json;
  std::vector<std::uint8_t> cached_frame;
  {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    state_json = build_state_json_impl();
    notes_json = build_review_notes_json_impl();
    if (thumbnails_) {
      timeline_json = thumbnails_->timeline_json();
    }
    if (surface_) {
      cached_frame = surface_->last_packet();
    }
  }
  ws_.send_text(client_id, state_json);
  ws_.send_text(client_id, notes_json);
  if (!timeline_json.empty()) {
    ws_.send_text(client_id, timeline_json);
  }
  if (exporter_) {
    ws_.send_text(client_id, exporter_->status_json());
    ws_.send_text(client_id, ExportRunner::capabilities_json());
  }
  if (!cached_frame.empty()) {
    ws_.send_binary(client_id, cached_frame.data(), cached_frame.size());
  }
}

void PreviewSession::on_all_clients_disconnected() {
  std::lock_guard<std::mutex> lock(engine_mutex_);
  bool is_loaded = false;
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    is_loaded = loaded_;
  }
  if (!editor_ || !is_loaded || suspended_) {
    return;
  }
  auto& player = editor_->player();
  if (scrubbing_) {
    static_cast<void>(player.end_scrub());
    scrubbing_ = false;
    scrub_was_playing_ = false;
  }
  if (player.snapshot().state == yacut::core::TransportState::playing) {
    static_cast<void>(player.pause());
  }
  last_state_code_.store(2U, std::memory_order_relaxed);
}

void PreviewSession::detach_editor_locked() {
  if (!editor_) {
    return;
  }
  if (scrubbing_) {
    static_cast<void>(editor_->player().end_scrub());
    scrubbing_ = false;
    scrub_was_playing_ = false;
  }
  editor_->player().set_progress_callback({});
  static_cast<void>(editor_->detach_surface());
  editor_.reset();
}

void PreviewSession::hibernate() {
  std::lock_guard<std::mutex> lock(engine_mutex_);
  if (ws_.client_count() > 0 || !editor_) {
    return;
  }
  detach_editor_locked();
  if (surface_) {
    surface_->clear_last_packet();
    surface_->set_encoder(nullptr);
  }
  if (thumbnails_) {
    thumbnails_->release_grabbers();
  }
  audio_output_.reset();
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    loaded_ = false;
  }
  last_state_code_.store(0U, std::memory_order_relaxed);
  suspended_ = false;
  hibernated_ = true;
}

void PreviewSession::shutdown() {
  if (exporter_) {
    exporter_->shutdown();
  }
  std::lock_guard<std::mutex> lock(engine_mutex_);
  detach_editor_locked();
  if (surface_) {
    surface_->stop();
  }
  if (thumbnails_) {
    thumbnails_->release_grabbers();
  }
  audio_output_.reset();
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    loaded_ = false;
  }
  suspended_ = false;
  hibernated_ = false;
}

std::string PreviewSession::build_state_json() const { return build_state_json_impl(); }

std::string PreviewSession::build_state_json_impl() const {
  json j;
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    j["type"] = "state";
    j["loaded"] = loaded_;
    j["draft_path"] = draft_path_;
    j["resource_root"] = resource_root_;
    j["duration_ns"] = duration_ns_;
    j["fps"] = fps_;
    j["width"] = canvas_width_;
    j["height"] = canvas_height_;
    j["preview_max_edge"] = preview_max_edge_;
    j["preview_width"] = preview_width_;
    j["preview_height"] = preview_height_;
    j["preview_fps"] = preview_fps_;
    j["volume"] = volume_;
    j["muted"] = muted_;
    j["speed"] = speed_;
    if (last_error_.has_value()) {
      j["error"] = *last_error_;
    } else {
      j["error"] = nullptr;
    }
  }
  j["state"] = state_code_to_string(current_state_code());
  j["pts_ns"] = last_pts_ns_.load(std::memory_order_relaxed);
  return j.dump();
}

void PreviewSession::broadcast_state() { ws_.broadcast_text(build_state_json_impl()); }

}  // namespace yacut::preview_server
