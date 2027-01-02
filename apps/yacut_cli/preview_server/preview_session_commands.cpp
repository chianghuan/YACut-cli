// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "preview_server/preview_session.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>
#include <utility>

#include <nlohmann/json.hpp>

#include "preview_server/platform_process.hpp"
#include "yacut/editor/media_probe.hpp"
#include "preview_server/ws_protocol.hpp"

namespace yacut::preview_server {

namespace {

using json = nlohmann::json;

}  // namespace

void PreviewSession::on_text_message(ClientId client_id, const std::string& message) {
  const json j = json::parse(message, nullptr, /*allow_exceptions=*/false);
  if (j.is_discarded()) {
    {
      std::lock_guard<std::mutex> mlock(metadata_mutex_);
      last_error_ = "Invalid JSON command";
    }
    ws_.send_text(client_id, build_state_json_impl());
    return;
  }

  if (!j.is_object()) {
    return;
  }

  std::string cmd;
  if (j.contains("type") && j["type"].is_string()) {
    cmd = j["type"].get<std::string>();
  } else if (j.contains("cmd") && j["cmd"].is_string()) {
    cmd = j["cmd"].get<std::string>();
  } else {
    return;
  }

  if (cmd == "unload") {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    detach_editor_locked();
    {
      std::lock_guard<std::mutex> mlock(metadata_mutex_);
      loaded_ = false;
      draft_path_.clear();
      resource_root_.clear();
      duration_ns_ = 0;
      preview_width_ = 0;
      preview_height_ = 0;
      last_error_.reset();
    }
    suspended_ = false;
    hibernated_ = false;
    surface_->clear_last_packet();
    last_pts_ns_.store(0, std::memory_order_relaxed);
    last_state_code_.store(0U, std::memory_order_relaxed);
    broadcast_state();
    return;
  }

  if (cmd == "load") {
    std::string draft_path;
    if (j.contains("draft_path") && j["draft_path"].is_string()) {
      draft_path = j["draft_path"].get<std::string>();
    } else if (j.contains("path") && j["path"].is_string()) {
      draft_path = j["path"].get<std::string>();
    }
    std::string res_root;
    if (j.contains("resource_root") && j["resource_root"].is_string()) {
      res_root = j["resource_root"].get<std::string>();
    }
    static_cast<void>(load_draft(draft_path, res_root));
    return;
  }

  if (cmd == "shutdown") {
    if (on_shutdown_request_) {
      on_shutdown_request_();
    }
    return;
  }

  if (cmd == "get_state") {
    ws_.send_text(client_id, build_state_json_impl());
    return;
  }

  if (cmd == "get_review_notes") {
    ws_.send_text(client_id, build_review_notes_json_impl());
    notify_agent_reading_notes();
    return;
  }

  if (cmd == "set_review_notes") {
    if (j.contains("notes") && j["notes"].is_array()) {
      {
        std::lock_guard<std::mutex> mlock(metadata_mutex_);
        review_notes_json_ = j["notes"].dump();
      }
      broadcast_review_notes();
    }
    return;
  }

  if (cmd == "clear_review_notes") {
    {
      std::lock_guard<std::mutex> mlock(metadata_mutex_);
      review_notes_json_ = "[]";
    }
    broadcast_review_notes();
    return;
  }

  if (cmd == "set_preview_settings") {
    std::optional<std::uint32_t> max_edge;
    std::optional<std::uint32_t> fps;
    if (j.contains("max_edge") && j["max_edge"].is_number_integer()) {
      const auto v = j["max_edge"].get<std::int64_t>();
      max_edge = static_cast<std::uint32_t>(std::max<std::int64_t>(0, v));
    }
    if (j.contains("fps") && j["fps"].is_number_integer()) {
      const auto v = j["fps"].get<std::int64_t>();
      if (v > 0) {
        fps = static_cast<std::uint32_t>(v);
      }
    }
    apply_preview_settings(max_edge, fps);
    return;
  }

  if (cmd == "cancel_export") {
    if (exporter_) {
      exporter_->cancel();
    }
    return;
  }

  if (cmd == "get_draft_json") {
    std::string path;
    {
      std::lock_guard<std::mutex> mlock(metadata_mutex_);
      path = draft_path_;
    }
    json resp;
    resp["type"] = "draft_json";
    resp["draft_path"] = path;
    resp["content"] = "";
    resp["error"] = nullptr;

    if (path.empty()) {
      resp["error"] = "No draft loaded";
    } else {
      const auto fs_path = path_from_utf8(path);
      std::error_code ec;
      const auto fsize = std::filesystem::file_size(fs_path, ec);
      constexpr std::uintmax_t kMaxDraftBytes = 8U * 1024U * 1024U;
      if (ec) {
        resp["error"] = "Unable to access draft file";
      } else if (fsize > kMaxDraftBytes) {
        resp["error"] = "File is too large to display as JSON";
      } else {
        std::ifstream ifs(fs_path, std::ios::binary);
        if (!ifs) {
          resp["error"] = "Failed to open draft file";
        } else {
          std::ostringstream oss;
          oss << ifs.rdbuf();
          const std::string raw = oss.str();
          const json parsed = json::parse(raw, nullptr, /*allow_exceptions=*/false);
          if (parsed.is_discarded()) {
            resp["error"] = "Current file is not a valid JSON draft";
          } else {
            resp["content"] = parsed.dump(2);
          }
        }
      }
    }
    ws_.send_text(client_id, resp.dump());
    return;
  }

  if (cmd == "browse_save_path") {
    std::string def_path;
    std::string def_ext = "mp4";
    if (j.contains("default_path") && j["default_path"].is_string()) {
      def_path = j["default_path"].get<std::string>();
    }
    if (j.contains("format") && j["format"].is_string() && !j["format"].get<std::string>().empty()) {
      def_ext = j["format"].get<std::string>();
    }
    if (def_path.empty()) {
      std::lock_guard<std::mutex> mlock(metadata_mutex_);
      if (!draft_path_.empty()) {
        const auto p = path_from_utf8(draft_path_);
        const auto dir = p.has_parent_path() ? p.parent_path() : std::filesystem::current_path();
        const std::string stem = path_to_utf8(p.stem());
        def_path = path_to_utf8(
            dir / path_from_utf8((stem.empty() ? "export" : stem + "_export") + "." + def_ext));
      }
    }
    std::thread([this, client_id, def_path = std::move(def_path), def_ext = std::move(def_ext)]() {
      const auto chosen = show_save_file_dialog(def_path, def_ext);
      json resp;
      resp["type"] = "browse_save_path_result";
      resp["cancelled"] = !chosen.has_value();
      resp["path"] = chosen.value_or("");
      ws_.send_text(client_id, resp.dump());
    }).detach();
    return;
  }

  if (cmd == "browse_open_path") {
    std::string init_path;
    if (j.contains("initial_path") && j["initial_path"].is_string()) {
      init_path = j["initial_path"].get<std::string>();
    }
    if (init_path.empty()) {
      std::lock_guard<std::mutex> mlock(metadata_mutex_);
      init_path = draft_path_;
    }
    std::thread([this, client_id, init_path = std::move(init_path)]() {
      const auto chosen = show_open_file_dialog(init_path);
      json resp;
      resp["type"] = "browse_open_path_result";
      resp["cancelled"] = !chosen.has_value();
      resp["path"] = chosen.value_or("");
      ws_.send_text(client_id, resp.dump());
    }).detach();
    return;
  }

  if (cmd == "browse_open_folder") {
    std::string init_path;
    if (j.contains("initial_path") && j["initial_path"].is_string()) {
      init_path = j["initial_path"].get<std::string>();
    }
    if (init_path.empty()) {
      std::lock_guard<std::mutex> mlock(metadata_mutex_);
      init_path = resource_root_.empty() ? draft_path_ : resource_root_;
    }
    std::thread([this, client_id, init_path = std::move(init_path)]() {
      const auto chosen = show_open_folder_dialog(init_path);
      json resp;
      resp["type"] = "browse_open_folder_result";
      resp["cancelled"] = !chosen.has_value();
      resp["path"] = chosen.value_or("");
      bool has_draft = false;
      std::string draft_file;
      if (chosen.has_value() && !chosen->empty()) {
        std::error_code ec;
        const auto candidate = path_from_utf8(*chosen) / "draft.json";
        if (std::filesystem::is_regular_file(candidate, ec) && !ec) {
          has_draft = true;
          draft_file = path_to_utf8(candidate);
        }
      }
      resp["has_draft_json"] = has_draft;
      resp["draft_path"] = draft_file;
      ws_.send_text(client_id, resp.dump());
    }).detach();
    return;
  }

  if (cmd == "workspace_create_blank_draft") {
    std::string ws_dir;
    if (j.contains("workspace_dir") && j["workspace_dir"].is_string()) {
      ws_dir = j["workspace_dir"].get<std::string>();
    }
    if (ws_dir.empty()) {
      std::lock_guard<std::mutex> mlock(metadata_mutex_);
      ws_dir = resource_root_.empty() ? draft_path_ : resource_root_;
    }
    if (ws_dir.empty()) {
      return;
    }
    std::error_code ec;
    const std::filesystem::path ws_path = path_from_utf8(ws_dir);
    if (!std::filesystem::is_directory(ws_path, ec) || ec) {
      return;
    }
    std::filesystem::create_directories(ws_path / "effects", ec);
    std::filesystem::create_directories(ws_path / "media", ec);
    std::filesystem::create_directories(ws_path / "subtitles", ec);

    // Resolve bundled ambient_mist.yafx relative to executable or repo tree.
    std::filesystem::path src_yafx;
    std::filesystem::path cur = get_self_exe_path().parent_path();
    for (int depth = 0; depth < 6 && !cur.empty(); ++depth) {
      for (const char* rel : {"assets/effects/generators/ambient_mist.yafx",
                              "share/yacut/effects/generators/ambient_mist.yafx"}) {
        const auto cand = cur / rel;
        if (std::filesystem::is_regular_file(cand, ec) && !ec) {
          src_yafx = cand;
          break;
        }
      }
      if (!src_yafx.empty()) break;
      if (cur == cur.parent_path()) break;
      cur = cur.parent_path();
    }
    if (src_yafx.empty()) {
      {
        std::lock_guard<std::mutex> mlock(metadata_mutex_);
        last_error_ = "Bundled ambient_mist.yafx not found alongside yacut executable.";
      }
      broadcast_state();
      return;
    }

    const std::filesystem::path dst_yafx = ws_path / "effects" / "ambient_mist.yafx";
    if (!std::filesystem::exists(dst_yafx, ec)) {
      std::filesystem::copy_file(src_yafx, dst_yafx, std::filesystem::copy_options::overwrite_existing,
                                 ec);
    }

    std::filesystem::path out_draft = ws_path / "draft.json";
    if (std::filesystem::exists(out_draft, ec)) {
      out_draft = ws_path / "draft_blank.json";
    }

    json blank_draft = {
        {"version", 1},
        {"canvas", {{"width", 1920}, {"height", 1080}}},
        {"assets", {{"bg_mist", "effects/ambient_mist.yafx"}}},
        {"tracks",
         json::array({{
             {"id", "v_bg"},
             {"name", "动态背景"},
             {"kind", "video"},
             {"clips",
              json::array({{
                  {"id", "c_bg"},
                  {"type", "graphic"},
                  {"asset", "bg_mist"},
                  {"timeline", {{"start", 0}, {"end", 60000}}},
              }})},
         }})},
    };
    {
      std::ofstream ofs(out_draft, std::ios::binary | std::ios::trunc);
      if (!ofs) {
        std::lock_guard<std::mutex> mlock(metadata_mutex_);
        last_error_ = "Failed to write blank draft: " + path_to_utf8(out_draft);
        broadcast_state();
        return;
      }
      ofs << blank_draft.dump(2) << "\n";
    }
    static_cast<void>(load_draft(path_to_utf8(out_draft), path_to_utf8(ws_path)));
    return;
  }

  if (cmd == "workspace_add_media") {
    std::string ws_dir;
    if (j.contains("workspace_dir") && j["workspace_dir"].is_string()) {
      ws_dir = j["workspace_dir"].get<std::string>();
    }
    if (ws_dir.empty()) {
      std::lock_guard<std::mutex> mlock(metadata_mutex_);
      ws_dir = resource_root_.empty() ? draft_path_ : resource_root_;
    }
    if (ws_dir.empty()) {
      return;
    }
    std::thread([this, ws_dir = std::move(ws_dir)]() {
      std::error_code ec;
      const std::filesystem::path ws_path = path_from_utf8(ws_dir);
      if (!std::filesystem::is_directory(ws_path, ec) || ec) {
        return;
      }
      const std::filesystem::path media_dir = ws_path / "media";
      std::filesystem::create_directories(ws_path / "effects", ec);
      std::filesystem::create_directories(media_dir, ec);
      std::filesystem::create_directories(ws_path / "subtitles", ec);

      const auto selected = show_open_media_files_dialog(path_to_utf8(media_dir));
      if (selected.empty()) {
        return;
      }

      const auto canon_media = std::filesystem::weakly_canonical(media_dir, ec);
      json assets_obj = json::object();
      json video_clips = json::array();
      json audio_clips = json::array();
      std::int64_t v_cursor_ms = 0;
      std::int64_t a_cursor_ms = 0;
      std::uint32_t canvas_w = 1920;
      std::uint32_t canvas_h = 1080;
      bool got_canvas_size = false;
      int idx = 0;

      for (const std::string& raw_src : selected) {
        const std::filesystem::path src_p = path_from_utf8(raw_src);
        if (!std::filesystem::is_regular_file(src_p, ec) || ec) continue;

        // Keep file in place if it is already inside <workspace>/media/, otherwise copy it there.
        std::filesystem::path final_p;
        const auto canon_src = std::filesystem::weakly_canonical(src_p, ec);
        std::filesystem::path rel_check = std::filesystem::relative(canon_src, canon_media, ec);
        const bool already_in_media =
            !ec && !rel_check.empty() && rel_check.native().rfind(L"..", 0) != 0;
        if (already_in_media) {
          final_p = canon_src;
        } else {
          std::filesystem::path dst_p = media_dir / src_p.filename();
          if (std::filesystem::exists(dst_p, ec)) {
            const auto stem = src_p.stem();
            const auto ext = src_p.extension();
            for (int suffix = 1; suffix < 1000; ++suffix) {
              const auto cand =
                  media_dir / (stem.wstring() + L"_" + std::to_wstring(suffix) + ext.wstring());
              if (!std::filesystem::exists(cand, ec)) {
                dst_p = cand;
                break;
              }
            }
          }
          std::filesystem::copy_file(src_p, dst_p, std::filesystem::copy_options::none, ec);
          if (ec) continue;
          final_p = dst_p;
        }

        const auto rel_from_ws = std::filesystem::relative(final_p, ws_path, ec);
        std::string rel_posix = path_to_utf8(ec ? (std::filesystem::path("media") / final_p.filename())
                                                : rel_from_ws);
        std::replace(rel_posix.begin(), rel_posix.end(), '\\', '/');

        const auto probed = yacut::editor::probe_media(path_to_utf8(final_p));
        yacut::editor::MediaKind kind = yacut::editor::MediaKind::video;
        std::int64_t dur_ms = 5000;
        if (probed.has_value()) {
          const auto& info = probed.value();
          kind = info.kind;
          const auto probed_ms =
              std::chrono::duration_cast<std::chrono::milliseconds>(info.duration).count();
          if (kind == yacut::editor::MediaKind::image) {
            dur_ms = 5000;
          } else if (probed_ms > 0) {
            dur_ms = probed_ms;
          }
          if (!got_canvas_size && info.width > 0 && info.height > 0) {
            canvas_w = info.width;
            canvas_h = info.height;
            got_canvas_size = true;
          }
        }

        ++idx;
        const std::string asset_id = "m" + std::to_string(idx);
        assets_obj[asset_id] = rel_posix;

        if (kind == yacut::editor::MediaKind::audio) {
          audio_clips.push_back({
              {"id", "ca" + std::to_string(idx)},
              {"type", "audio"},
              {"asset", asset_id},
              {"timeline", {{"start", a_cursor_ms}, {"end", a_cursor_ms + dur_ms}}},
              {"source", {{"in", 0}}},
          });
          a_cursor_ms += dur_ms;
        } else if (kind == yacut::editor::MediaKind::image) {
          video_clips.push_back({
              {"id", "cv" + std::to_string(idx)},
              {"type", "image"},
              {"asset", asset_id},
              {"timeline", {{"start", v_cursor_ms}, {"end", v_cursor_ms + dur_ms}}},
          });
          v_cursor_ms += dur_ms;
        } else {
          video_clips.push_back({
              {"id", "cv" + std::to_string(idx)},
              {"type", "video"},
              {"asset", asset_id},
              {"timeline", {{"start", v_cursor_ms}, {"end", v_cursor_ms + dur_ms}}},
              {"source", {{"in", 0}}},
          });
          v_cursor_ms += dur_ms;
        }
      }

      if (video_clips.empty() && audio_clips.empty()) {
        return;
      }

      json tracks = json::array();
      if (!video_clips.empty()) {
        tracks.push_back({
            {"id", "v_main"},
            {"name", "主画面"},
            {"kind", "video"},
            {"clips", video_clips},
        });
      }
      if (!audio_clips.empty()) {
        tracks.push_back({
            {"id", "a_main"},
            {"name", "音轨"},
            {"kind", "audio"},
            {"clips", audio_clips},
        });
      }

      json draft_doc = {
          {"version", 1},
          {"canvas", {{"width", canvas_w}, {"height", canvas_h}}},
          {"assets", assets_obj},
          {"tracks", tracks},
      };

      std::filesystem::path out_draft = ws_path / "draft.json";
      if (std::filesystem::exists(out_draft, ec)) {
        out_draft = ws_path / "draft_media.json";
      }
      {
        std::ofstream ofs(out_draft, std::ios::binary | std::ios::trunc);
        if (!ofs) return;
        ofs << draft_doc.dump(2) << "\n";
      }
      static_cast<void>(load_draft(path_to_utf8(out_draft), path_to_utf8(ws_path)));
    }).detach();
    return;
  }

  if (cmd == "start_export") {
    if (!exporter_) {
      return;
    }
    ExportRequest req{};
    if (j.contains("preset") && j["preset"].is_string()) {
      req.preset = j["preset"].get<std::string>();
    }
    if (j.contains("output_path") && j["output_path"].is_string()) {
      req.output_path = j["output_path"].get<std::string>();
    }
    if (j.contains("resolution") && j["resolution"].is_string()) {
      req.resolution = j["resolution"].get<std::string>();
    }
    if (j.contains("fps") && j["fps"].is_number_integer()) {
      const auto v = j["fps"].get<std::int64_t>();
      if (v > 0) {
        req.fps = static_cast<std::uint32_t>(v);
      }
    }
    if (j.contains("codec") && j["codec"].is_string()) {
      req.codec = j["codec"].get<std::string>();
    }
    if (j.contains("quality") && j["quality"].is_string()) {
      req.quality = j["quality"].get<std::string>();
    }
    if (j.contains("format") && j["format"].is_string()) {
      req.format = j["format"].get<std::string>();
    }
    if (j.contains("subtitle_mode") && j["subtitle_mode"].is_string()) {
      req.subtitle_mode = j["subtitle_mode"].get<std::string>();
    }
    if (j.contains("subtitle_sidecar") && j["subtitle_sidecar"].is_string()) {
      req.subtitle_sidecar = j["subtitle_sidecar"].get<std::string>();
    }

    std::unique_ptr<yacut::editor::YACutEditor> cloned;
    std::string draft_path_copy;
    std::string err;
    {
      std::lock_guard<std::mutex> lock(engine_mutex_);
      bool is_loaded = false;
      {
        std::lock_guard<std::mutex> mlock(metadata_mutex_);
        is_loaded = loaded_;
        draft_path_copy = draft_path_;
      }
      if (!editor_ || !is_loaded) {
        err = "No draft loaded";
      } else {
        auto cloned_res = editor_->clone();
        if (!cloned_res) {
          err = "Failed to clone editor for export";
        } else {
          cloned = std::move(cloned_res.value());
        }
      }
    }

    if (!err.empty() || !exporter_->start(std::move(cloned), draft_path_copy, req, err)) {
      json err_j;
      err_j["type"] = "export_status";
      err_j["state"] = "failed";
      err_j["progress"] = 0.0;
      err_j["error"] = err.empty() ? "Export failed to start" : err;
      ws_.send_text(client_id, err_j.dump());
    }
    return;
  }

  if (cmd == "get_clip_bounds") {
    std::string track_id;
    if (j.contains("track_id") && j["track_id"].is_string()) {
      track_id = j["track_id"].get<std::string>();
    }
    std::string clip_id;
    if (j.contains("clip_id") && j["clip_id"].is_string()) {
      clip_id = j["clip_id"].get<std::string>();
    }
    std::int64_t pts_ns = last_pts_ns_.load(std::memory_order_relaxed);
    if (j.contains("pts_ns") && j["pts_ns"].is_number()) {
      pts_ns = j["pts_ns"].get<std::int64_t>();
    }
    std::int64_t req_id = 0;
    if (j.contains("req_id") && j["req_id"].is_number()) {
      req_id = j["req_id"].get<std::int64_t>();
    }

    std::optional<yacut::editor::ClipBounds> result;
    std::uint32_t canvas_w = 0;
    std::uint32_t canvas_h = 0;
    {
      std::lock_guard<std::mutex> lock(engine_mutex_);
      bool is_loaded = false;
      {
        std::lock_guard<std::mutex> mlock(metadata_mutex_);
        is_loaded = loaded_;
        canvas_w = canvas_width_;
        canvas_h = canvas_height_;
      }
      if (editor_ && is_loaded && !hibernated_) {
        result = editor_->query_clip_bounds(track_id, clip_id, yacut::core::Timestamp{pts_ns});
      }
    }

    json resp;
    resp["type"] = "clip_bounds";
    resp["req_id"] = req_id;
    resp["track_id"] = track_id;
    resp["clip_id"] = clip_id;
    resp["pts_ns"] = pts_ns;

    if (!result.has_value() || result->bounds.clipped_empty || canvas_w == 0U || canvas_h == 0U) {
      resp["visible"] = false;
      resp["clipped_empty"] = result.has_value() ? result->bounds.clipped_empty : false;
      resp["corners"] = json::array();
      resp["aabb"] = nullptr;
      resp["anchor"] = nullptr;
      resp["rotation_deg"] = 0.0;
    } else {
      const double cw = static_cast<double>(canvas_w);
      const double ch = static_cast<double>(canvas_h);
      const auto& b = result->bounds;
      json corners = json::array();
      for (const auto& c : b.corners) {
        corners.push_back({{"x", c.x / cw}, {"y", c.y / ch}});
      }
      resp["visible"] = true;
      resp["clipped_empty"] = false;
      resp["corners"] = std::move(corners);
      resp["aabb"] = {
          {"min_x", b.min_x / cw},
          {"min_y", b.min_y / ch},
          {"max_x", b.max_x / cw},
          {"max_y", b.max_y / ch},
      };
      resp["anchor"] = {{"x", b.anchor.x / cw}, {"y", b.anchor.y / ch}};
      resp["rotation_deg"] = b.rotation_deg;
    }
    ws_.send_text(client_id, resp.dump());
    return;
  }

  if (cmd == "hit_test") {
    std::int64_t req_id = 0;
    if (j.contains("req_id") && j["req_id"].is_number()) {
      req_id = j["req_id"].get<std::int64_t>();
    }
    std::int64_t pts_ns = last_pts_ns_.load(std::memory_order_relaxed);
    if (j.contains("pts_ns") && j["pts_ns"].is_number()) {
      pts_ns = j["pts_ns"].get<std::int64_t>();
    }
    double norm_x = -1.0;
    double norm_y = -1.0;
    if (j.contains("x") && j["x"].is_number()) {
      norm_x = j["x"].get<double>();
    }
    if (j.contains("y") && j["y"].is_number()) {
      norm_y = j["y"].get<double>();
    }

    std::optional<yacut::editor::ClipBounds> hit_result;
    std::optional<yacut::editor::ClipBounds> bounds_result;
    std::uint32_t canvas_w = 0;
    std::uint32_t canvas_h = 0;
    {
      std::lock_guard<std::mutex> lock(engine_mutex_);
      bool is_loaded = false;
      {
        std::lock_guard<std::mutex> mlock(metadata_mutex_);
        is_loaded = loaded_;
        canvas_w = canvas_width_;
        canvas_h = canvas_height_;
      }
      if (editor_ && is_loaded && !hibernated_ && norm_x >= 0.0 && norm_x <= 1.0 &&
          norm_y >= 0.0 && norm_y <= 1.0) {
        const yacut::core::Timestamp ts{pts_ns};
        hit_result = editor_->hit_test(ts, norm_x, norm_y);
        if (hit_result.has_value()) {
          bounds_result =
              editor_->query_clip_bounds(hit_result->track_id, hit_result->clip_id, ts);
        }
      }
    }

    json resp;
    resp["type"] = "hit_test_result";
    resp["req_id"] = req_id;
    resp["pts_ns"] = pts_ns;

    const auto& final_bounds = bounds_result.has_value() ? bounds_result : hit_result;
    if (!final_bounds.has_value() || final_bounds->bounds.clipped_empty || canvas_w == 0U ||
        canvas_h == 0U) {
      resp["hit"] = false;
      resp["track_id"] = "";
      resp["clip_id"] = "";
      resp["corners"] = json::array();
      resp["aabb"] = nullptr;
      resp["anchor"] = nullptr;
      resp["rotation_deg"] = 0.0;
    } else {
      const double cw = static_cast<double>(canvas_w);
      const double ch = static_cast<double>(canvas_h);
      const auto& b = final_bounds->bounds;
      json corners = json::array();
      for (const auto& c : b.corners) {
        corners.push_back({{"x", c.x / cw}, {"y", c.y / ch}});
      }
      resp["hit"] = true;
      resp["track_id"] = final_bounds->track_id;
      resp["clip_id"] = final_bounds->clip_id;
      resp["corners"] = std::move(corners);
      resp["aabb"] = {
          {"min_x", b.min_x / cw},
          {"min_y", b.min_y / ch},
          {"max_x", b.max_x / cw},
          {"max_y", b.max_y / ch},
      };
      resp["anchor"] = {{"x", b.anchor.x / cw}, {"y", b.anchor.y / ch}};
      resp["rotation_deg"] = b.rotation_deg;
    }
    ws_.send_text(client_id, resp.dump());
    return;
  }

  if (cmd == "save_annotation_snapshot") {
    std::string note_id;
    if (j.contains("note_id") && j["note_id"].is_string()) {
      note_id = j["note_id"].get<std::string>();
    }
    std::string png_base64;
    if (j.contains("png_base64") && j["png_base64"].is_string()) {
      png_base64 = j["png_base64"].get<std::string>();
    }

    json resp;
    resp["type"] = "annotation_snapshot_saved";
    resp["note_id"] = note_id;
    resp["annotated_image_path"] = "";
    resp["ok"] = false;
    resp["error"] = nullptr;

    std::string_view b64_view = png_base64;
    if (b64_view.rfind("data:", 0) == 0) {
      const std::size_t comma = b64_view.find(',');
      if (comma != std::string_view::npos) {
        b64_view.remove_prefix(comma + 1U);
      }
    }

    std::vector<std::uint8_t> png_bytes;
    if (b64_view.empty() || !base64_decode(b64_view, png_bytes) || png_bytes.empty()) {
      resp["error"] = "Invalid or empty png_base64 payload";
      ws_.send_text(client_id, resp.dump());
      return;
    }

    std::string safe_id;
    safe_id.reserve(note_id.size());
    for (const char c : note_id) {
      if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
          c == '_' || c == '-') {
        safe_id.push_back(c);
      } else {
        safe_id.push_back('_');
      }
    }
    if (safe_id.empty()) {
      safe_id = "note";
    }

    std::error_code ec;
    const std::filesystem::path snap_dir =
        std::filesystem::temp_directory_path(ec) / "yacut_review_snapshots";
    if (ec) {
      resp["error"] = "Failed to locate temp directory";
      ws_.send_text(client_id, resp.dump());
      return;
    }
    std::filesystem::create_directories(snap_dir, ec);
    if (ec) {
      resp["error"] = "Failed to create snapshot directory";
      ws_.send_text(client_id, resp.dump());
      return;
    }

    const std::filesystem::path out_path = snap_dir / path_from_utf8(safe_id + ".png");
    std::ofstream ofs(out_path, std::ios::binary | std::ios::trunc);
    if (!ofs) {
      resp["error"] = "Failed to open snapshot output file";
      ws_.send_text(client_id, resp.dump());
      return;
    }
    ofs.write(reinterpret_cast<const char*>(png_bytes.data()),
              static_cast<std::streamsize>(png_bytes.size()));
    ofs.flush();
    if (!ofs) {
      resp["error"] = "Failed to write snapshot PNG";
      ws_.send_text(client_id, resp.dump());
      return;
    }

    resp["ok"] = true;
    resp["annotated_image_path"] = path_to_utf8(out_path);
    ws_.send_text(client_id, resp.dump());
    return;
  }

  if (cmd == "set_canvas_aspect") {
    std::int64_t width = 0;
    std::int64_t height = 0;
    if (j.contains("width") && j["width"].is_number_integer()) {
      width = j["width"].get<std::int64_t>();
    }
    if (j.contains("height") && j["height"].is_number_integer()) {
      height = j["height"].get<std::int64_t>();
    }
    if (width <= 0 || height <= 0 || width > 8192 || height > 8192) {
      broadcast_reload_error("Canvas width and height must be positive even integers (2..8192)");
      return;
    }
    std::string err;
    static_cast<void>(
        set_canvas_aspect(static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height),
                          err));
    return;
  }

  std::lock_guard<std::mutex> lock(engine_mutex_);

  if (cmd == "set_speed") {
    if (j.contains("speed") && j["speed"].is_number()) {
      const double spd = std::clamp(j["speed"].get<double>(), 0.25, 4.0);
      bool is_loaded = false;
      {
        std::lock_guard<std::mutex> mlock(metadata_mutex_);
        speed_ = spd;
        is_loaded = loaded_;
      }
      if (editor_ && is_loaded && !suspended_) {
        static_cast<void>(editor_->player().set_speed(spd));
      }
      broadcast_state();
    }
    return;
  }

  if (cmd == "set_volume") {
    if (j.contains("volume") && j["volume"].is_number()) {
      const float vol = std::clamp(j["volume"].get<float>(), 0.0F, 2.0F);
      bool is_loaded = false;
      {
        std::lock_guard<std::mutex> mlock(metadata_mutex_);
        volume_ = vol;
        is_loaded = loaded_;
      }
      if (editor_ && is_loaded && !suspended_) {
        static_cast<void>(editor_->player().set_volume(vol));
      }
      broadcast_state();
    }
    return;
  }

  if (cmd == "set_mute") {
    if (j.contains("muted") && j["muted"].is_boolean()) {
      const bool mut = j["muted"].get<bool>();
      bool is_loaded = false;
      {
        std::lock_guard<std::mutex> mlock(metadata_mutex_);
        muted_ = mut;
        is_loaded = loaded_;
      }
      if (editor_ && is_loaded && !suspended_) {
        static_cast<void>(editor_->player().set_mute(mut));
      }
      broadcast_state();
    }
    return;
  }

  bool is_loaded = false;
  std::int64_t dur = 0;
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    is_loaded = loaded_;
    dur = duration_ns_;
  }
  if (!editor_ || !is_loaded) {
    // Ignore playback/transport commands quietly while no draft is loaded instead of
    // raising a noisy "No draft loaded" error banner.
    ws_.send_text(client_id, build_state_json_impl());
    return;
  }

  auto& player = editor_->player();
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    last_error_.reset();
  }

  if (cmd == "play") {
    if (scrubbing_) {
      static_cast<void>(player.end_scrub());
      scrubbing_ = false;
      scrub_was_playing_ = false;
    }
    const auto snap = player.snapshot();
    if (dur > 0 && snap.playhead.count() >= dur) {
      static_cast<void>(player.seek(std::chrono::nanoseconds::zero()));
      last_pts_ns_.store(0, std::memory_order_relaxed);
    }
    const yacut::core::Status st = player.play();
    if (!st.ok()) {
      std::lock_guard<std::mutex> mlock(metadata_mutex_);
      last_error_ = "play failed (error code " + std::to_string(static_cast<int>(st.error())) + ")";
    } else {
      last_state_code_.store(1U, std::memory_order_relaxed);
    }
    broadcast_state();
    return;
  }

  if (cmd == "pause") {
    if (scrubbing_) {
      static_cast<void>(player.end_scrub());
      scrubbing_ = false;
      scrub_was_playing_ = false;
    }
    static_cast<void>(player.pause());
    last_pts_ns_.store(player.snapshot().playhead.count(), std::memory_order_relaxed);
    last_state_code_.store(2U, std::memory_order_relaxed);
    broadcast_state();
    return;
  }

  if (cmd == "seek") {
    if (j.contains("pts_ns") && j["pts_ns"].is_number()) {
      const std::int64_t raw_ns = j["pts_ns"].get<std::int64_t>();
      const std::int64_t clamped = std::clamp<std::int64_t>(raw_ns, 0, dur);
      static_cast<void>(player.seek(std::chrono::nanoseconds{clamped}));
      last_pts_ns_.store(clamped, std::memory_order_relaxed);
      const auto snap = player.snapshot();
      last_state_code_.store(transport_to_code(snap.state, scrubbing_), std::memory_order_relaxed);
      broadcast_state();
    }
    return;
  }

  if (cmd == "scrub_begin") {
    if (!scrubbing_) {
      scrub_was_playing_ = (player.snapshot().state == yacut::core::TransportState::playing);
      scrubbing_ = true;
      last_state_code_.store(3U, std::memory_order_relaxed);
      static_cast<void>(player.begin_scrub());
      broadcast_state();
    }
    return;
  }

  if (cmd == "scrub_to") {
    if (j.contains("pts_ns") && j["pts_ns"].is_number()) {
      const std::int64_t raw_ns = j["pts_ns"].get<std::int64_t>();
      const std::int64_t clamped = std::clamp<std::int64_t>(raw_ns, 0, dur);
      if (!scrubbing_) {
        scrub_was_playing_ = (player.snapshot().state == yacut::core::TransportState::playing);
        scrubbing_ = true;
        static_cast<void>(player.begin_scrub());
      }
      last_state_code_.store(3U, std::memory_order_relaxed);
      last_pts_ns_.store(clamped, std::memory_order_relaxed);
      static_cast<void>(player.scrub_to(std::chrono::nanoseconds{clamped}));
    }
    return;
  }

  if (cmd == "scrub_end") {
    std::optional<std::chrono::nanoseconds> final_pos;
    if (j.contains("pts_ns") && j["pts_ns"].is_number()) {
      const std::int64_t raw_ns = j["pts_ns"].get<std::int64_t>();
      const std::int64_t clamped = std::clamp<std::int64_t>(raw_ns, 0, dur);
      final_pos = std::chrono::nanoseconds{clamped};
      last_pts_ns_.store(clamped, std::memory_order_relaxed);
    }
    if (scrubbing_) {
      scrubbing_ = false;
      static_cast<void>(player.end_scrub(final_pos));
      const bool resume = std::exchange(scrub_was_playing_, false);
      if (resume) {
        static_cast<void>(player.play());
        last_state_code_.store(1U, std::memory_order_relaxed);
      } else {
        last_state_code_.store(2U, std::memory_order_relaxed);
      }
      broadcast_state();
    } else if (final_pos.has_value()) {
      static_cast<void>(player.seek(*final_pos));
      broadcast_state();
    }
    return;
  }
}

std::string PreviewSession::build_review_notes_json_impl() const {
  json j;
  std::string raw_notes;
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    j["type"] = "review_notes";
    j["draft_path"] = draft_path_;
    j["resource_root"] = resource_root_;
    raw_notes = review_notes_json_;
  }
  const json parsed = json::parse(raw_notes, nullptr, /*allow_exceptions=*/false);
  j["notes"] = (!parsed.is_discarded() && parsed.is_array()) ? parsed : json::array();
  return j.dump();
}

void PreviewSession::broadcast_review_notes() {
  ws_.broadcast_text(build_review_notes_json_impl());
}

void PreviewSession::broadcast_timeline() {
  if (thumbnails_) {
    ws_.broadcast_text(thumbnails_->timeline_json());
  }
}

void PreviewSession::broadcast_agent_status(std::string_view status, std::size_t note_count) {
  json j;
  j["type"] = "agent_status";
  j["status"] = status;
  if (note_count > 0) {
    j["note_count"] = note_count;
  }
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    j["draft_path"] = draft_path_;
  }
  ws_.broadcast_text(j.dump());
}

void PreviewSession::notify_agent_reading_notes() {
  std::string raw_notes;
  {
    std::lock_guard<std::mutex> mlock(metadata_mutex_);
    raw_notes = review_notes_json_;
  }
  const json parsed = json::parse(raw_notes, nullptr, /*allow_exceptions=*/false);
  if (!parsed.is_discarded() && parsed.is_array() && !parsed.empty()) {
    broadcast_agent_status("editing", parsed.size());
  }
}

HttpResponse PreviewSession::handle_http_api(std::string_view method, std::string_view path,
                                             std::string_view query, std::string_view body) {
  if (method == "GET" && path == "/api/state") {
    return {200, "OK", "application/json", build_state_json_impl()};
  }

  if (method == "GET" && path == "/api/timeline") {
    return {200, "OK", "application/json",
            thumbnails_ ? thumbnails_->timeline_json()
                        : R"({"type":"timeline","duration_ms":0,"fps":30.0,"tracks":[]})"};
  }

  if (method == "GET" && path == "/api/thumb") {
    const auto parse_i64 = [](const std::string& s, std::int64_t fallback) noexcept -> std::int64_t {
      std::int64_t val = fallback;
      if (!s.empty()) {
        std::from_chars(s.data(), s.data() + s.size(), val);
      }
      return val;
    };
    const std::string asset = extract_query_param(query, "asset");
    const std::int64_t t_ms = parse_i64(extract_query_param(query, "t_ms"), 0);
    const std::int64_t h_raw = parse_i64(extract_query_param(query, "h"), 90);
    const std::uint32_t height = static_cast<std::uint32_t>(std::clamp<std::int64_t>(h_raw, 48, 180));
    const std::int64_t tol_ms = parse_i64(extract_query_param(query, "tol_ms"), -1);
    if (!thumbnails_) {
      return {503, "Service Unavailable", "application/json",
              R"({"ok":false,"error":"ThumbnailService unavailable"})"};
    }
    const auto jpeg = thumbnails_->get_thumbnail_jpeg(asset, t_ms, height, tol_ms);
    if (!jpeg.has_value() || jpeg->empty()) {
      return {404, "Not Found", "application/json",
              R"({"ok":false,"error":"Thumbnail not available"})"};
    }
    std::string bin(reinterpret_cast<const char*>(jpeg->data()), jpeg->size());
    return {200, "OK", "image/jpeg", std::move(bin)};
  }

  if (method == "GET" && path == "/api/waveform") {
    const auto parse_i64 = [](const std::string& s, std::int64_t fallback) noexcept -> std::int64_t {
      std::int64_t val = fallback;
      if (!s.empty()) {
        std::from_chars(s.data(), s.data() + s.size(), val);
      }
      return val;
    };
    const std::string asset = extract_query_param(query, "asset");
    const std::int64_t bins_raw = parse_i64(extract_query_param(query, "bins"), 512);
    const std::uint32_t bins =
        static_cast<std::uint32_t>(std::clamp<std::int64_t>(bins_raw, 32, 4096));
    if (!thumbnails_) {
      return {503, "Service Unavailable", "application/json",
              R"({"ok":false,"error":"ThumbnailService unavailable"})"};
    }
    const auto wf = thumbnails_->get_waveform(asset, bins);
    if (!wf.has_value() || wf->peaks.empty()) {
      return {404, "Not Found", "application/json",
              R"({"ok":false,"error":"Waveform not available"})"};
    }
    json resp;
    resp["asset"] = asset;
    resp["duration_ms"] = wf->duration_ms;
    resp["bins"] = static_cast<std::uint32_t>(wf->peaks.size());
    json peaks = json::array();
    for (const float p : wf->peaks) {
      peaks.push_back(std::round(static_cast<double>(p) * 10000.0) / 10000.0);
    }
    resp["peaks"] = std::move(peaks);
    return {200, "OK", "application/json", resp.dump()};
  }

  if (method == "GET" && path == "/api/review-notes") {
    const std::string payload = build_review_notes_json_impl();
    notify_agent_reading_notes();
    return {200, "OK", "application/json", payload};
  }

  if (method == "POST" && path == "/api/clear-notes") {
    {
      std::lock_guard<std::mutex> mlock(metadata_mutex_);
      review_notes_json_ = "[]";
    }
    broadcast_review_notes();
    return {200, "OK", "application/json", R"({"ok":true,"notes":[]})"};
  }

  if (method == "POST" && path == "/api/load") {
    const json req = json::parse(body, nullptr, /*allow_exceptions=*/false);
    if (req.is_discarded()) {
      return {400, "Bad Request", "application/json",
              R"({"ok":false,"error":"Invalid JSON body"})"};
    }
    if (!req.is_object()) {
      return {400, "Bad Request", "application/json",
              R"({"ok":false,"error":"JSON body must be an object"})"};
    }
    std::string draft_path;
    if (req.contains("draft_path") && req["draft_path"].is_string()) {
      draft_path = req["draft_path"].get<std::string>();
    } else if (req.contains("path") && req["path"].is_string()) {
      draft_path = req["path"].get<std::string>();
    }
    std::string res_root;
    if (req.contains("resource_root") && req["resource_root"].is_string()) {
      res_root = req["resource_root"].get<std::string>();
    }
    const bool ok = load_draft(draft_path, res_root);
    return {ok ? 200 : 400, ok ? "OK" : "Bad Request", "application/json", build_state_json_impl()};
  }

  if (method == "POST" && path == "/api/browse-save-path") {
    const json req = json::parse(body, nullptr, /*allow_exceptions=*/false);
    std::string def_path;
    std::string def_ext = "mp4";
    if (!req.is_discarded() && req.is_object()) {
      if (req.contains("default_path") && req["default_path"].is_string()) {
        def_path = req["default_path"].get<std::string>();
      }
      if (req.contains("format") && req["format"].is_string() && !req["format"].get<std::string>().empty()) {
        def_ext = req["format"].get<std::string>();
      }
    }
    if (def_path.empty()) {
      std::lock_guard<std::mutex> mlock(metadata_mutex_);
      if (!draft_path_.empty()) {
        const auto p = path_from_utf8(draft_path_);
        const auto dir = p.has_parent_path() ? p.parent_path() : std::filesystem::current_path();
        const std::string stem = path_to_utf8(p.stem());
        def_path = path_to_utf8(dir / path_from_utf8((stem.empty() ? "export" : stem + "_export") + "." + def_ext));
      }
    }
    const auto chosen = show_save_file_dialog(def_path, def_ext);
    json resp;
    resp["ok"] = true;
    resp["cancelled"] = !chosen.has_value();
    resp["path"] = chosen.value_or("");
    return {200, "OK", "application/json", resp.dump()};
  }

  if (method == "POST" && path == "/api/shutdown") {
    if (on_shutdown_request_) {
      on_shutdown_request_();
    }
    return {200, "OK", "application/json", R"({"ok":true})"};
  }

  return {404, "Not Found", "application/json", R"({"ok":false,"error":"Unknown API endpoint"})"};
}

}  // namespace yacut::preview_server
