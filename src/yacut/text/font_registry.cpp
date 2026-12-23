// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/text/font_registry.hpp"
#include "yacut/text/font_registry_internal.hpp"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace yacut::text {
namespace {

struct RegisteredFontEntry {
  std::string font_id;
  std::string file_path;
  std::uint32_t default_face_index = 0;
  FontFallbackRole fallback_role = FontFallbackRole::none;
  std::shared_ptr<const FontBuffer> preloaded_bytes;
};

struct LoadedCollection {
  bool loaded = false;
  core::ErrorCode error = core::ErrorCode::none;
  std::vector<FontFaceHandle> faces;
};

std::vector<std::pair<std::string, std::string>> scan_os_font_dirs() {
  std::vector<std::filesystem::path> dirs;
#if defined(_WIN32)
  dirs.emplace_back("C:/Windows/Fonts");
#elif defined(__APPLE__)
  dirs.emplace_back("/System/Library/Fonts");
  dirs.emplace_back("/Library/Fonts");
#elif defined(__OHOS__)
  dirs.emplace_back("/system/fonts");
#else
  if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
    dirs.emplace_back(std::filesystem::path(home) / ".local/share/fonts");
  }
  dirs.emplace_back("/usr/local/share/fonts");
  dirs.emplace_back("/usr/share/fonts");
#endif
  std::vector<std::pair<std::string, std::string>> out;
  std::error_code ec;
  for (const auto& dir : dirs) {
    if (!std::filesystem::is_directory(dir, ec) || ec) continue;
    for (auto it = std::filesystem::recursive_directory_iterator(
             dir, std::filesystem::directory_options::skip_permission_denied, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
      if (!it->is_regular_file(ec) || ec) continue;
      if (!detail::is_supported_font_extension(detail::ascii_lower(it->path().extension().string()))) {
        continue;
      }
      const auto u8 = it->path().u8string();
      std::string path_str(reinterpret_cast<const char*>(u8.data()), u8.size());
      std::string id = "__sys__:" + detail::ascii_lower(it->path().filename().string());
      out.emplace_back(std::move(id), std::move(path_str));
      if (out.size() >= 64U) break;
    }
  }
  return out;
}

}  // namespace

struct FontRegistrySnapshot::State {
  FontDiscoveryMode discovery_mode = FontDiscoveryMode::bundled_only;
  mutable std::unordered_map<std::string, RegisteredFontEntry> entries;
  std::vector<std::string> ordered_ids;
  std::vector<std::string> latin_fallbacks;
  std::vector<std::string> cjk_fallbacks;
  std::vector<std::string> emoji_fallbacks;

  mutable std::mutex mu;
  mutable std::condition_variable cv;
  mutable std::unordered_map<std::string, LoadedCollection> cache;
  mutable std::unordered_set<std::string> in_flight;
  mutable bool system_scanned = false;
  mutable std::vector<std::string> system_font_ids;

  core::Expected<std::vector<FontFaceHandle>> load_collection(const std::string& font_id) const {
    RegisteredFontEntry entry_copy;
    {
      std::unique_lock<std::mutex> lock(mu);
      const auto it = entries.find(font_id);
      if (it == entries.end()) return core::ErrorCode::not_registered;
      entry_copy = it->second;

      while (true) {
        if (const auto cit = cache.find(font_id); cit != cache.end() && cit->second.loaded) {
          if (cit->second.error != core::ErrorCode::none) return cit->second.error;
          return cit->second.faces;
        }
        if (in_flight.find(font_id) == in_flight.end()) {
          in_flight.insert(font_id);
          break;
        }
        cv.wait(lock);
      }
    }

    // 锁外执行磁盘 IO 与 HarfBuzz 解析。
    std::shared_ptr<const FontBuffer> buffer = entry_copy.preloaded_bytes;
    core::ErrorCode err = core::ErrorCode::none;
    if (!buffer) {
      auto disk = detail::read_font_file_disk(entry_copy.file_path);
      if (!disk) err = disk.error();
      else buffer = std::make_shared<const FontBuffer>(std::move(disk.value()));
    }
    std::vector<FontFaceHandle> faces;
    if (err == core::ErrorCode::none) {
      auto built = detail::build_faces_from_buffer(font_id, buffer);
      if (!built) err = built.error();
      else faces = std::move(built.value());
    }

    {
      std::lock_guard<std::mutex> lock(mu);
      cache[font_id] = LoadedCollection{true, err, faces};
      in_flight.erase(font_id);
    }
    cv.notify_all();
    if (err != core::ErrorCode::none) return err;
    return faces;
  }

  void ensure_system_fonts_discovered() const {
    if (discovery_mode != FontDiscoveryMode::system_fallback) return;
    {
      std::lock_guard<std::mutex> lock(mu);
      if (system_scanned) return;
    }
    auto discovered = scan_os_font_dirs();
    std::lock_guard<std::mutex> lock(mu);
    if (system_scanned) return;
    system_scanned = true;
    for (auto& [id, path] : discovered) {
      if (entries.find(id) == entries.end()) {
        entries.emplace(id, RegisteredFontEntry{id, std::move(path), 0U,
                                                FontFallbackRole::none, nullptr});
        system_font_ids.push_back(id);
      }
    }
  }
};

FontRegistrySnapshot::FontRegistrySnapshot(std::shared_ptr<State> state) noexcept
    : state_(std::move(state)) {}

FontDiscoveryMode FontRegistrySnapshot::discovery_mode() const noexcept {
  return state_ ? state_->discovery_mode : FontDiscoveryMode::bundled_only;
}

core::Status FontRegistrySnapshot::preload_all(core::CancelView cancel,
                                               std::uint64_t token_epoch) const {
  if (!state_) return core::ErrorCode::not_ready;
  for (const auto& id : state_->ordered_ids) {
    if (cancel.cancelled(token_epoch)) return core::ErrorCode::cancelled;
    static_cast<void>(state_->load_collection(id));
  }
  return core::ErrorCode::none;
}

core::Expected<FontFaceHandle> FontRegistrySnapshot::load_or_get(
    std::string_view font_id, std::uint32_t face_index) const {
  if (!state_) return core::ErrorCode::not_ready;
  auto col = state_->load_collection(std::string(font_id));
  if (!col) return col.error();
  const auto& faces = col.value();
  return face_index < faces.size() ? faces[face_index] : faces.front();
}

core::Expected<std::vector<FontFaceHandle>> FontRegistrySnapshot::enumerate_collection(
    std::string_view font_id) const {
  if (!state_) return core::ErrorCode::not_ready;
  return state_->load_collection(std::string(font_id));
}

std::optional<FontFaceHandle> FontRegistrySnapshot::try_get_loaded(
    std::string_view font_id, std::uint32_t face_index) const {
  if (!state_) return std::nullopt;
  std::lock_guard<std::mutex> lock(state_->mu);
  const auto it = state_->cache.find(std::string(font_id));
  if (it == state_->cache.end() || !it->second.loaded ||
      it->second.error != core::ErrorCode::none || it->second.faces.empty()) {
    return std::nullopt;
  }
  const auto& faces = it->second.faces;
  return face_index < faces.size() ? faces[face_index] : faces.front();
}

FontResolveResult FontRegistrySnapshot::resolve_grapheme(std::u32string_view grapheme_cluster,
                                                         const FontResolveRequest& req) const {
  FontResolveResult out;
  if (!state_ || grapheme_cluster.empty()) return out;

  bool prefer_emoji = false;
  bool prefer_text = false;
  const char32_t primary_cp = grapheme_cluster.front();
  for (char32_t cp : grapheme_cluster) {
    if (cp == 0xFE0FU) prefer_emoji = true;
    else if (cp == 0xFE0EU) prefer_text = true;
  }
  if (!prefer_text && detail::is_emoji_like_codepoint(primary_cp)) prefer_emoji = true;

  auto try_id = [&](std::string_view id, bool req_color) -> std::optional<FontFaceHandle> {
    if (id.empty()) return std::nullopt;
    std::uint32_t def_idx = 0;
    {
      std::lock_guard<std::mutex> lock(state_->mu);
      const auto it = state_->entries.find(std::string(id));
      if (it == state_->entries.end()) return std::nullopt;
      def_idx = it->second.default_face_index;
    }
    auto res = load_or_get(id, def_idx);
    if (res && res.value() && (!req_color || res.value().metadata().has_color_table) &&
        res.value().has_glyph(primary_cp)) {
      return res.value();
    }
    return std::nullopt;
  };
  auto try_list = [&](const std::vector<std::string>& ids) -> std::optional<FontFaceHandle> {
    for (const auto& id : ids) {
      if (auto f = try_id(id, false)) return f;
    }
    return std::nullopt;
  };

  if (auto f = try_id(req.span_font_asset_id, prefer_emoji)) { out.face = std::move(*f); return out; }
  if (auto f = try_id(req.clip_font_asset_id, prefer_emoji)) { out.face = std::move(*f); return out; }
  if (prefer_emoji) {
    if (auto f = try_list(state_->emoji_fallbacks)) { out.face = std::move(*f); return out; }
  }

  if (!req.font_family.empty()) {
    const std::string target = detail::ascii_lower(req.font_family);
    FontFaceHandle best;
    int best_score = 1000000;
    for (const auto& id : state_->ordered_ids) {
      auto col = state_->load_collection(id);
      if (!col) continue;
      for (const auto& face : col.value()) {
        if (detail::ascii_lower(face.metadata().family_name) != target || !face.has_glyph(primary_cp)) {
          continue;
        }
        const int score = std::abs(static_cast<int>(face.metadata().weight) -
                                   static_cast<int>(req.font_weight)) +
                          (face.metadata().italic == req.italic ? 0 : 200);
        if (score < best_score) { best_score = score; best = face; }
      }
    }
    if (best) { out.face = std::move(best); return out; }
  }

  if (detail::is_cjk_codepoint(primary_cp)) {
    if (auto f = try_list(state_->cjk_fallbacks)) { out.face = std::move(*f); return out; }
  }
  if (auto f = try_list(state_->latin_fallbacks)) { out.face = std::move(*f); return out; }
  if (auto f = try_list(state_->cjk_fallbacks)) { out.face = std::move(*f); return out; }
  if (auto f = try_list(state_->emoji_fallbacks)) { out.face = std::move(*f); return out; }
  if (auto f = try_list(state_->ordered_ids)) { out.face = std::move(*f); return out; }

  if (state_->discovery_mode == FontDiscoveryMode::system_fallback) {
    state_->ensure_system_fonts_discovered();
    std::vector<std::string> sys_ids;
    {
      std::lock_guard<std::mutex> lock(state_->mu);
      sys_ids = state_->system_font_ids;
    }
    if (auto f = try_list(sys_ids)) { out.face = std::move(*f); return out; }
  }

  out.missing_glyph = true;
  for (std::string_view fallback_id : {req.span_font_asset_id, req.clip_font_asset_id}) {
    if (!fallback_id.empty()) {
      if (auto f = load_or_get(fallback_id)) { out.face = std::move(f.value()); return out; }
    }
  }
  if (!state_->ordered_ids.empty()) {
    if (auto f = load_or_get(state_->ordered_ids.front())) out.face = std::move(f.value());
  }
  return out;
}

std::vector<std::string> FontRegistrySnapshot::registered_font_ids() const {
  return state_ ? state_->ordered_ids : std::vector<std::string>{};
}

struct FontRegistry::Impl {
  mutable std::mutex mu;
  FontDiscoveryMode mode = FontDiscoveryMode::bundled_only;
  std::unordered_map<std::string, RegisteredFontEntry> entries;
  std::vector<std::string> ordered_ids;
};

FontRegistry::FontRegistry(FontDiscoveryMode mode) : impl_(std::make_unique<Impl>()) {
  impl_->mode = mode;
}

FontRegistry::~FontRegistry() = default;

void FontRegistry::set_discovery_mode(FontDiscoveryMode mode) {
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->mode = mode;
}

FontDiscoveryMode FontRegistry::discovery_mode() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->mode;
}

core::Status FontRegistry::register_font_path(std::string font_id, std::string file_path,
                                              std::uint32_t face_index,
                                              FontFallbackRole fallback_role) {
  if (font_id.empty() || file_path.empty()) return core::ErrorCode::invalid_argument;
  if (detail::has_woff2_extension(file_path)) return core::ErrorCode::unsupported_format;
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (impl_->entries.find(font_id) == impl_->entries.end()) impl_->ordered_ids.push_back(font_id);
  RegisteredFontEntry entry{font_id, std::move(file_path), face_index, fallback_role, nullptr};
  impl_->entries.insert_or_assign(std::move(font_id), std::move(entry));
  return core::ErrorCode::none;
}

core::Status FontRegistry::register_font_bytes(std::string font_id, FontBuffer bytes,
                                               std::uint32_t face_index,
                                               FontFallbackRole fallback_role) {
  if (font_id.empty() || bytes.empty() || bytes.size() > kMaxFontFileBytes) {
    return core::ErrorCode::invalid_argument;
  }
  if (detail::has_woff2_magic(bytes)) return core::ErrorCode::unsupported_format;
  auto shared = std::make_shared<const FontBuffer>(std::move(bytes));
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (impl_->entries.find(font_id) == impl_->entries.end()) impl_->ordered_ids.push_back(font_id);
  RegisteredFontEntry entry{font_id, {}, face_index, fallback_role, std::move(shared)};
  impl_->entries.insert_or_assign(std::move(font_id), std::move(entry));
  return core::ErrorCode::none;
}

FontRegistrySnapshot FontRegistry::clone_snapshot() const {
  auto state = std::make_shared<FontRegistrySnapshot::State>();
  std::lock_guard<std::mutex> lock(impl_->mu);
  state->discovery_mode = impl_->mode;
  state->entries = impl_->entries;
  state->ordered_ids = impl_->ordered_ids;
  for (const auto& id : state->ordered_ids) {
    const auto role = state->entries.at(id).fallback_role;
    if (role == FontFallbackRole::latin) state->latin_fallbacks.push_back(id);
    else if (role == FontFallbackRole::cjk) state->cjk_fallbacks.push_back(id);
    else if (role == FontFallbackRole::emoji) state->emoji_fallbacks.push_back(id);
  }
  return FontRegistrySnapshot(std::move(state));
}

}  // namespace yacut::text
