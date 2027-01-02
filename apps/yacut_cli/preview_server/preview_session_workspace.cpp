// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "preview_server/preview_session.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "preview_server/platform_process.hpp"
#include "preview_server/ws_protocol.hpp"
#include "yacut/editor/media_probe.hpp"

namespace yacut::preview_server {
namespace {
using json = nlohmann::json;
}  // namespace

bool PreviewSession::handle_workspace_ws_command(ClientId client_id, std::string_view cmd,
                                                 const std::string& raw_json) {
  if (cmd != "workspace_create_blank_draft" && cmd != "workspace_add_media" &&
      cmd != "draft_append_media") {
    return false;
  }
  const json j = json::parse(raw_json, nullptr, /*allow_exceptions=*/false);
  if (j.is_discarded() || !j.is_object()) {
    return true;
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
      return true;
    }
    std::error_code ec;
    const std::filesystem::path ws_path = path_from_utf8(ws_dir);
    if (!std::filesystem::is_directory(ws_path, ec) || ec) {
      return true;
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
      return true;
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
                  {"timeline", {{"start", 0}, {"end", "auto"}}},
              }})},
         }})},
    };
    {
      std::ofstream ofs(out_draft, std::ios::binary | std::ios::trunc);
      if (!ofs) {
        std::lock_guard<std::mutex> mlock(metadata_mutex_);
        last_error_ = "Failed to write blank draft: " + path_to_utf8(out_draft);
        broadcast_state();
        return true;
      }
      ofs << blank_draft.dump(2) << "\n";
    }
    static_cast<void>(load_draft(path_to_utf8(out_draft), path_to_utf8(ws_path)));
    return true;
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
      return true;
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
    return true;
  }

  if (cmd == "draft_append_media") {
    std::string mode = "import_only";
    if (j.contains("mode") && j["mode"].is_string()) {
      const std::string m = j["mode"].get<std::string>();
      if (m == "append_to_draft" || m == "import_only") {
        mode = m;
      }
    }

    std::string draft_p;
    std::string res_root;
    {
      std::lock_guard<std::mutex> mlock(metadata_mutex_);
      draft_p = draft_path_;
      res_root = resource_root_;
    }
    if (res_root.empty() && !draft_p.empty()) {
      const auto p = path_from_utf8(draft_p);
      if (p.has_parent_path()) {
        res_root = path_to_utf8(p.parent_path());
      }
    }
    if (res_root.empty()) {
      return true;
    }

    std::thread([this, client_id, mode = std::move(mode), draft_p = std::move(draft_p),
                 res_root = std::move(res_root)]() {
      std::error_code ec;
      const std::filesystem::path ws_path = path_from_utf8(res_root);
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
      struct ImportedMedia {
        std::filesystem::path abs_path;
        std::string rel_posix;
      };
      std::vector<ImportedMedia> imported;
      imported.reserve(selected.size());

      for (const std::string& raw_src : selected) {
        const std::filesystem::path src_p = path_from_utf8(raw_src);
        if (!std::filesystem::is_regular_file(src_p, ec) || ec) continue;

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
        std::string rel_posix = path_to_utf8(
            ec ? (std::filesystem::path("media") / final_p.filename()) : rel_from_ws);
        std::replace(rel_posix.begin(), rel_posix.end(), '\\', '/');
        imported.push_back(ImportedMedia{std::move(final_p), std::move(rel_posix)});
      }

      if (imported.empty()) {
        return;
      }

      json files_arr = json::array();
      for (const auto& item : imported) {
        files_arr.push_back(item.rel_posix);
      }

      if (mode == "import_only") {
        json resp = {
            {"type", "media_imported"},
            {"mode", "import_only"},
            {"count", imported.size()},
            {"files", files_arr},
        };
        ws_.send_text(client_id, resp.dump());
        return;
      }

      // mode == "append_to_draft"
      bool appended = false;
      if (!draft_p.empty()) {
        const std::filesystem::path draft_fs_path = path_from_utf8(draft_p);
        std::string ext_lower = path_to_utf8(draft_fs_path.extension());
        std::transform(ext_lower.begin(), ext_lower.end(), ext_lower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (ext_lower == ".json" && std::filesystem::is_regular_file(draft_fs_path, ec) && !ec) {
          std::ifstream ifs(draft_fs_path, std::ios::binary);
          if (ifs) {
            std::ostringstream oss;
            oss << ifs.rdbuf();
            json draft_doc = json::parse(oss.str(), nullptr, /*allow_exceptions=*/false);
            if (!draft_doc.is_discarded() && draft_doc.is_object()) {
              if (!draft_doc.contains("assets") || !draft_doc["assets"].is_object()) {
                draft_doc["assets"] = json::object();
              }
              if (!draft_doc.contains("tracks") || !draft_doc["tracks"].is_array()) {
                draft_doc["tracks"] = json::array();
              }

              auto& assets_obj = draft_doc["assets"];
              auto& tracks_arr = draft_doc["tracks"];

              std::int64_t v_cursor_ms = 0;
              std::int64_t a_cursor_ms = 0;
              int v_main_idx = -1;
              int a_main_idx = -1;
              std::unordered_set<std::string> existing_clip_ids;

              for (std::size_t ti = 0; ti < tracks_arr.size(); ++ti) {
                const auto& tr = tracks_arr[ti];
                if (!tr.is_object()) continue;
                const std::string tid =
                    (tr.contains("id") && tr["id"].is_string()) ? tr["id"].get<std::string>() : "";
                if (tid == "v_main") v_main_idx = static_cast<int>(ti);
                if (tid == "a_main") a_main_idx = static_cast<int>(ti);
                if (tr.contains("clips") && tr["clips"].is_array()) {
                  for (const auto& cl : tr["clips"]) {
                    if (!cl.is_object()) continue;
                    if (cl.contains("id") && cl["id"].is_string()) {
                      existing_clip_ids.insert(cl["id"].get<std::string>());
                    }
                    if (cl.contains("timeline") && cl["timeline"].is_object() &&
                        cl["timeline"].contains("end") && cl["timeline"]["end"].is_number()) {
                      const auto end_ms = cl["timeline"]["end"].get<std::int64_t>();
                      if (tid == "v_main" && end_ms > v_cursor_ms) v_cursor_ms = end_ms;
                      if (tid == "a_main" && end_ms > a_cursor_ms) a_cursor_ms = end_ms;
                    }
                  }
                }
              }

              json new_video_clips = json::array();
              json new_audio_clips = json::array();
              int asset_idx = 1;
              int cv_idx = 1;
              int ca_idx = 1;

              for (const auto& item : imported) {
                while (assets_obj.contains("m" + std::to_string(asset_idx))) {
                  ++asset_idx;
                }
                const std::string asset_id = "m" + std::to_string(asset_idx++);
                assets_obj[asset_id] = item.rel_posix;

                const auto probed = yacut::editor::probe_media(path_to_utf8(item.abs_path));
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
                }

                if (kind == yacut::editor::MediaKind::audio) {
                  while (existing_clip_ids.count("ca" + std::to_string(ca_idx)) > 0) {
                    ++ca_idx;
                  }
                  const std::string clip_id = "ca" + std::to_string(ca_idx++);
                  existing_clip_ids.insert(clip_id);
                  new_audio_clips.push_back({
                      {"id", clip_id},
                      {"type", "audio"},
                      {"asset", asset_id},
                      {"timeline", {{"start", a_cursor_ms}, {"end", a_cursor_ms + dur_ms}}},
                      {"source", {{"in", 0}}},
                  });
                  a_cursor_ms += dur_ms;
                } else if (kind == yacut::editor::MediaKind::image) {
                  while (existing_clip_ids.count("cv" + std::to_string(cv_idx)) > 0) {
                    ++cv_idx;
                  }
                  const std::string clip_id = "cv" + std::to_string(cv_idx++);
                  existing_clip_ids.insert(clip_id);
                  new_video_clips.push_back({
                      {"id", clip_id},
                      {"type", "image"},
                      {"asset", asset_id},
                      {"timeline", {{"start", v_cursor_ms}, {"end", v_cursor_ms + dur_ms}}},
                  });
                  v_cursor_ms += dur_ms;
                } else {
                  while (existing_clip_ids.count("cv" + std::to_string(cv_idx)) > 0) {
                    ++cv_idx;
                  }
                  const std::string clip_id = "cv" + std::to_string(cv_idx++);
                  existing_clip_ids.insert(clip_id);
                  new_video_clips.push_back({
                      {"id", clip_id},
                      {"type", "video"},
                      {"asset", asset_id},
                      {"timeline", {{"start", v_cursor_ms}, {"end", v_cursor_ms + dur_ms}}},
                      {"source", {{"in", 0}}},
                  });
                  v_cursor_ms += dur_ms;
                }
              }

              if (!new_video_clips.empty()) {
                if (v_main_idx >= 0) {
                  auto& tr = tracks_arr[static_cast<std::size_t>(v_main_idx)];
                  if (!tr.contains("clips") || !tr["clips"].is_array()) {
                    tr["clips"] = json::array();
                  }
                  for (auto& cl : new_video_clips) {
                    tr["clips"].push_back(std::move(cl));
                  }
                } else {
                  tracks_arr.push_back({
                      {"id", "v_main"},
                      {"name", "主画面"},
                      {"kind", "video"},
                      {"clips", std::move(new_video_clips)},
                  });
                }
              }

              if (!new_audio_clips.empty()) {
                if (a_main_idx >= 0) {
                  auto& tr = tracks_arr[static_cast<std::size_t>(a_main_idx)];
                  if (!tr.contains("clips") || !tr["clips"].is_array()) {
                    tr["clips"] = json::array();
                  }
                  for (auto& cl : new_audio_clips) {
                    tr["clips"].push_back(std::move(cl));
                  }
                } else {
                  tracks_arr.push_back({
                      {"id", "a_main"},
                      {"name", "音轨"},
                      {"kind", "audio"},
                      {"clips", std::move(new_audio_clips)},
                  });
                }
              }

              const std::int64_t max_new_end = std::max(v_cursor_ms, a_cursor_ms);
              for (auto& tr : tracks_arr) {
                if (!tr.is_object() || !tr.contains("clips") || !tr["clips"].is_array()) continue;
                for (auto& cl : tr["clips"]) {
                  if (!cl.is_object()) continue;
                  if (cl.contains("asset") && cl["asset"].is_string() &&
                      cl["asset"].get<std::string>() == "bg_mist" &&
                      cl.contains("timeline") && cl["timeline"].is_object() &&
                      cl["timeline"].contains("end") && cl["timeline"]["end"].is_number()) {
                    const auto cur_end = cl["timeline"]["end"].get<std::int64_t>();
                    if (max_new_end > cur_end) {
                      cl["timeline"]["end"] = max_new_end;
                    }
                  }
                }
              }

              std::ofstream ofs(draft_fs_path, std::ios::binary | std::ios::trunc);
              if (ofs) {
                ofs << draft_doc.dump(2) << "\n";
                ofs.close();
                static_cast<void>(load_draft(draft_p, path_to_utf8(ws_path)));
                appended = true;
              }
            }
          }
        }
      }

      json resp = {
          {"type", "media_imported"},
          {"mode", appended ? "append_to_draft" : "import_only"},
          {"count", imported.size()},
          {"files", files_arr},
      };
      ws_.send_text(client_id, resp.dump());
    }).detach();
    return true;
  }

  return false;
}

}  // namespace yacut::preview_server
