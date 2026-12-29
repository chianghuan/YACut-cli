// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/text/font_registry.hpp"
#include "yacut/text/font_registry_internal.hpp"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "yacut/core/font_family_utils.hpp"
#include "yacut/core/platform/atomic_file.hpp"

namespace yacut::text {
namespace {

constexpr std::string_view kBuiltinLatinId = "__builtin_latin__";
constexpr std::string_view kBuiltinCjkId = "__builtin_cjk__";
constexpr std::size_t kMaxNegativeCodepointCache = 4096U;
constexpr std::size_t kMaxDirFallbackProbesPerQuery = 128U;

struct RegisteredFontEntry {
  std::string font_id;
  std::string file_path;
  std::uint32_t default_face_index = 0;
  FontFallbackRole fallback_role = FontFallbackRole::none;
  FontSourceKind source = FontSourceKind::draft_asset;
  std::shared_ptr<const FontBuffer> preloaded_bytes;
};

struct LoadedCollection {
  bool loaded = false;
  core::ErrorCode error = core::ErrorCode::none;
  std::vector<FontFaceHandle> faces;
};

int score_face_style(const FontFaceHandle& face, std::uint16_t req_weight, bool req_italic) noexcept {
  return std::abs(static_cast<int>(face.metadata().weight) - static_cast<int>(req_weight)) +
         (face.metadata().italic == req_italic ? 0 : 200);
}

}  // namespace

struct FontRegistrySnapshot::State {
  FontDiscoveryMode discovery_mode = FontDiscoveryMode::bundled_only;
  mutable std::unordered_map<std::string, RegisteredFontEntry> entries;
  std::vector<std::string> ordered_ids;
  std::vector<std::string> latin_fallbacks;
  std::vector<std::string> cjk_fallbacks;
  std::vector<std::string> emoji_fallbacks;
  std::vector<std::string> builtin_latin_ids;
  std::vector<std::string> builtin_cjk_ids;
  std::vector<std::string> all_builtin_ids;

  mutable std::mutex mu;
  mutable std::condition_variable cv;
  mutable std::unordered_map<std::string, LoadedCollection> cache;
  mutable std::unordered_set<std::string> in_flight;
  mutable std::unordered_map<std::string, std::optional<FontFaceHandle>> system_family_cache;
  mutable std::vector<FontFaceHandle> system_resolved_faces;
  mutable std::unordered_set<char32_t> system_negative_cps;

  std::string ensure_system_path_entry(const std::string& file_path) const {
    std::string sys_id = "__sys__:";
    sys_id.append(file_path);
    std::lock_guard<std::mutex> lock(mu);
    if (entries.find(sys_id) == entries.end()) {
      entries.emplace(sys_id, RegisteredFontEntry{sys_id, file_path, 0U, FontFallbackRole::none,
                                                  FontSourceKind::system_fallback, nullptr});
    }
    return sys_id;
  }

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
      if (!disk) {
        err = disk.error();
      } else {
        buffer = std::make_shared<const FontBuffer>(std::move(disk.value()));
      }
    }
    std::vector<FontFaceHandle> faces;
    if (err == core::ErrorCode::none) {
      auto built = detail::build_faces_from_buffer(font_id, buffer);
      if (!built) {
        err = built.error();
      } else {
        faces = std::move(built.value());
      }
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

  std::optional<FontFaceHandle> pick_face_from_system_match(const detail::SystemFontMatch& match,
                                                            char32_t primary_cp,
                                                            std::uint16_t req_weight,
                                                            bool req_italic) const {
    if (match.file_path.empty()) return std::nullopt;
    const std::string sys_id = ensure_system_path_entry(match.file_path);
    auto col = load_collection(sys_id);
    if (!col) return std::nullopt;
    const auto& faces = col.value();

    auto usable = [&](const FontFaceHandle& f) -> bool {
      return f && f.metadata().has_scalable_glyphs &&
             (primary_cp == 0U || f.has_glyph(primary_cp));
    };

    if (!match.postscript_name.empty()) {
      const std::string target_ps = detail::ascii_lower(match.postscript_name);
      for (const auto& f : faces) {
        if (detail::ascii_lower(f.metadata().postscript_name) == target_ps && usable(f)) {
          return f;
        }
      }
    }
    if (match.face_index < faces.size() && usable(faces[match.face_index])) {
      return faces[match.face_index];
    }
    FontFaceHandle best;
    int best_score = 1000000;
    const std::string target_fam = detail::ascii_lower(match.family_name);
    for (const auto& f : faces) {
      if (!usable(f)) continue;
      int score = score_face_style(f, req_weight, req_italic);
      if (!target_fam.empty() && detail::ascii_lower(f.metadata().family_name) != target_fam) {
        score += 500;
      }
      if (score < best_score) {
        best_score = score;
        best = f;
      }
    }
    return best ? std::optional<FontFaceHandle>(std::move(best)) : std::nullopt;
  }

  std::optional<FontFaceHandle> resolve_system_family(std::string_view family, char32_t primary_cp,
                                                      std::uint16_t req_weight,
                                                      bool req_italic) const {
    if (discovery_mode != FontDiscoveryMode::system_fallback ||
        core::is_generic_css_font_family(family)) {
      return std::nullopt;
    }
    std::ostringstream key_oss;
    key_oss << detail::ascii_lower(family) << '|' << req_weight << '|' << (req_italic ? '1' : '0');
    const std::string cache_key = key_oss.str();

    std::optional<FontFaceHandle> cached_face;
    bool hit = false;
    {
      std::lock_guard<std::mutex> lock(mu);
      if (const auto it = system_family_cache.find(cache_key); it != system_family_cache.end()) {
        hit = true;
        cached_face = it->second;
      }
    }
    if (!hit) {
      if (const auto match = detail::locate_system_font_for_family(family, req_weight, req_italic)) {
        cached_face = pick_face_from_system_match(*match, /*primary_cp=*/0U, req_weight, req_italic);
      }
      std::lock_guard<std::mutex> lock(mu);
      system_family_cache.emplace(cache_key, cached_face);
    }
    if (cached_face && cached_face->has_glyph(primary_cp)) {
      return cached_face;
    }
    return std::nullopt;
  }

  std::optional<FontFaceHandle> resolve_system_cluster(std::u32string_view cluster,
                                                       char32_t primary_cp,
                                                       std::uint16_t req_weight,
                                                       bool req_italic) const {
    if (discovery_mode != FontDiscoveryMode::system_fallback) return std::nullopt;
    {
      std::lock_guard<std::mutex> lock(mu);
      for (const auto& face : system_resolved_faces) {
        if (face && face.metadata().has_scalable_glyphs && face.has_glyph(primary_cp)) {
          return face;
        }
      }
      if (system_negative_cps.find(primary_cp) != system_negative_cps.end()) {
        return std::nullopt;
      }
    }

    auto remember_resolved = [&](const FontFaceHandle& face) {
      std::lock_guard<std::mutex> lock(mu);
      const std::uint64_t cid = face.cache_key_id();
      const bool exists = std::any_of(system_resolved_faces.begin(), system_resolved_faces.end(),
                                      [cid](const FontFaceHandle& f) { return f.cache_key_id() == cid; });
      if (!exists) {
        system_resolved_faces.push_back(face);
      }
    };

    if (const auto match = detail::locate_system_font_for_cluster(cluster, req_weight, req_italic)) {
      if (auto face = pick_face_from_system_match(*match, primary_cp, req_weight, req_italic)) {
        remember_resolved(*face);
        return face;
      }
    }

    // Native OS locator either unavailable or returned a non-scalable bitmap font:
    // probe script-prioritized OS font paths without the legacy 64-file truncation.
    const std::vector<std::string> candidates = detail::scan_os_font_paths_ordered(primary_cp);
    std::size_t probed = 0;
    for (const std::string& path : candidates) {
      if (probed >= kMaxDirFallbackProbesPerQuery) break;
      ++probed;
      detail::SystemFontMatch dir_match{path, 0U, {}, {}};
      if (auto face = pick_face_from_system_match(dir_match, primary_cp, req_weight, req_italic)) {
        remember_resolved(*face);
        return face;
      }
    }

    {
      std::lock_guard<std::mutex> lock(mu);
      if (system_negative_cps.size() < kMaxNegativeCodepointCache) {
        system_negative_cps.insert(primary_cp);
      }
    }
    return std::nullopt;
  }
};

FontRegistrySnapshot::FontRegistrySnapshot(std::shared_ptr<State> state) noexcept
    : state_(std::move(state)) {}

FontDiscoveryMode FontRegistrySnapshot::discovery_mode() const noexcept {
  return state_ ? state_->discovery_mode : FontDiscoveryMode::bundled_only;
}

std::size_t FontRegistrySnapshot::bundled_default_font_count() const noexcept {
  return state_ ? state_->all_builtin_ids.size() : 0U;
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

  auto try_id = [&](std::string_view id, bool req_color,
                    FontSourceKind* out_src) -> std::optional<FontFaceHandle> {
    if (id.empty()) return std::nullopt;
    std::uint32_t def_idx = 0;
    FontSourceKind entry_src = FontSourceKind::draft_asset;
    {
      std::lock_guard<std::mutex> lock(state_->mu);
      const auto it = state_->entries.find(std::string(id));
      if (it == state_->entries.end()) return std::nullopt;
      def_idx = it->second.default_face_index;
      entry_src = it->second.source;
    }
    auto col = state_->load_collection(std::string(id));
    if (!col || col.value().empty()) return std::nullopt;
    const auto& faces = col.value();

    auto matches = [&](const FontFaceHandle& f) -> bool {
      return f && f.metadata().has_scalable_glyphs &&
             (!req_color || f.metadata().has_color_table) && f.has_glyph(primary_cp);
    };

    const FontFaceHandle& primary_face = def_idx < faces.size() ? faces[def_idx] : faces.front();
    if (matches(primary_face)) {
      if (out_src != nullptr) *out_src = entry_src;
      return primary_face;
    }
    for (const auto& sibling : faces) {
      if (matches(sibling)) {
        if (out_src != nullptr) *out_src = entry_src;
        return sibling;
      }
    }
    return std::nullopt;
  };

  auto try_list = [&](const std::vector<std::string>& ids,
                      FontSourceKind* out_src) -> std::optional<FontFaceHandle> {
    for (const auto& id : ids) {
      if (auto f = try_id(id, false, out_src)) return f;
    }
    return std::nullopt;
  };

  auto match_family_in = [&](const std::vector<std::string>& ids, std::string_view target_lower,
                             FontSourceKind expected_src) -> std::optional<FontFaceHandle> {
    FontFaceHandle best;
    int best_score = 1000000;
    for (const auto& id : ids) {
      auto col = state_->load_collection(id);
      if (!col) continue;
      for (const auto& face : col.value()) {
        if (!face.metadata().has_scalable_glyphs ||
            detail::ascii_lower(face.metadata().family_name) != target_lower ||
            !face.has_glyph(primary_cp)) {
          continue;
        }
        const int score = score_face_style(face, req.font_weight, req.italic);
        if (score < best_score) {
          best_score = score;
          best = face;
        }
      }
    }
    (void)expected_src;
    return best ? std::optional<FontFaceHandle>(std::move(best)) : std::nullopt;
  };

  FontSourceKind resolved_src = FontSourceKind::none;

  // 1 & 2. Explicit span / clip draft font_asset
  if (auto f = try_id(req.span_font_asset_id, prefer_emoji, &resolved_src)) {
    out.face = std::move(*f);
    out.source = resolved_src;
    return out;
  }
  if (auto f = try_id(req.clip_font_asset_id, prefer_emoji, &resolved_src)) {
    out.face = std::move(*f);
    out.source = resolved_src;
    return out;
  }
  if (prefer_emoji) {
    if (auto f = try_list(state_->emoji_fallbacks, &resolved_src)) {
      out.face = std::move(*f);
      out.source = resolved_src;
      return out;
    }
  }

  // 3. Explicit font_family (draft assets -> bundled OFL defaults -> OS system family)
  if (!req.font_family.empty() && !core::is_generic_css_font_family(req.font_family)) {
    const std::string target = detail::ascii_lower(req.font_family);
    if (auto f = match_family_in(state_->ordered_ids, target, FontSourceKind::draft_asset)) {
      out.face = std::move(*f);
      out.source = FontSourceKind::draft_asset;
      return out;
    }
    if (auto f = match_family_in(state_->all_builtin_ids, target, FontSourceKind::builtin_default)) {
      out.face = std::move(*f);
      out.source = FontSourceKind::builtin_default;
      return out;
    }
    if (auto f = state_->resolve_system_family(req.font_family, primary_cp, req.font_weight,
                                               req.italic)) {
      out.face = std::move(*f);
      out.source = FontSourceKind::system_fallback;
      return out;
    }
  }

  // 4. Draft registered fallback roles & remaining draft assets
  const bool is_cjk = detail::is_cjk_codepoint(primary_cp);
  if (is_cjk) {
    if (auto f = try_list(state_->cjk_fallbacks, &resolved_src)) {
      out.face = std::move(*f);
      out.source = resolved_src;
      return out;
    }
  }
  if (auto f = try_list(state_->latin_fallbacks, &resolved_src)) {
    out.face = std::move(*f);
    out.source = resolved_src;
    return out;
  }
  if (auto f = try_list(state_->cjk_fallbacks, &resolved_src)) {
    out.face = std::move(*f);
    out.source = resolved_src;
    return out;
  }
  if (auto f = try_list(state_->emoji_fallbacks, &resolved_src)) {
    out.face = std::move(*f);
    out.source = resolved_src;
    return out;
  }
  if (auto f = try_list(state_->ordered_ids, &resolved_src)) {
    out.face = std::move(*f);
    out.source = resolved_src;
    return out;
  }

  // 5. Bundled SIL OFL-1.1 default EN + ZH fallback fonts (always ahead of OS fallback!)
  if (is_cjk) {
    if (auto f = try_list(state_->builtin_cjk_ids, &resolved_src)) {
      out.face = std::move(*f);
      out.source = FontSourceKind::builtin_default;
      return out;
    }
    if (auto f = try_list(state_->builtin_latin_ids, &resolved_src)) {
      out.face = std::move(*f);
      out.source = FontSourceKind::builtin_default;
      return out;
    }
  } else {
    if (auto f = try_list(state_->builtin_latin_ids, &resolved_src)) {
      out.face = std::move(*f);
      out.source = FontSourceKind::builtin_default;
      return out;
    }
    if (auto f = try_list(state_->builtin_cjk_ids, &resolved_src)) {
      out.face = std::move(*f);
      out.source = FontSourceKind::builtin_default;
      return out;
    }
  }

  // 6. OS native any-language system font fallback
  if (auto f = state_->resolve_system_cluster(grapheme_cluster, primary_cp, req.font_weight,
                                              req.italic)) {
    out.face = std::move(*f);
    out.source = FontSourceKind::system_fallback;
    return out;
  }

  out.missing_glyph = true;
  out.source = FontSourceKind::none;
  for (std::string_view fallback_id : {req.span_font_asset_id, req.clip_font_asset_id}) {
    if (!fallback_id.empty()) {
      if (auto f = load_or_get(fallback_id)) {
        out.face = std::move(f.value());
        return out;
      }
    }
  }
  if (!state_->ordered_ids.empty()) {
    if (auto f = load_or_get(state_->ordered_ids.front())) {
      out.face = std::move(f.value());
      return out;
    }
  }
  if (!state_->all_builtin_ids.empty()) {
    if (auto f = load_or_get(state_->all_builtin_ids.front())) {
      out.face = std::move(f.value());
    }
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
  std::vector<std::string> builtin_ids;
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
  RegisteredFontEntry entry{font_id, std::move(file_path), face_index, fallback_role,
                            FontSourceKind::draft_asset, nullptr};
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
  RegisteredFontEntry entry{font_id, {}, face_index, fallback_role, FontSourceKind::draft_asset,
                            std::move(shared)};
  impl_->entries.insert_or_assign(std::move(font_id), std::move(entry));
  return core::ErrorCode::none;
}

void FontRegistry::clear_draft_fonts() {
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->ordered_ids.clear();
  for (auto it = impl_->entries.begin(); it != impl_->entries.end();) {
    if (it->second.source == FontSourceKind::draft_asset) {
      it = impl_->entries.erase(it);
    } else {
      ++it;
    }
  }
}

std::size_t FontRegistry::register_bundled_default_fonts(std::string_view explicit_dir) {
  const std::filesystem::path dir = detail::discover_bundled_fonts_dir(explicit_dir);
  if (dir.empty()) {
    return bundled_default_font_count();
  }
  std::error_code ec;
  const std::filesystem::path latin_file = dir / "Inter-Variable.ttf";
  const std::filesystem::path cjk_file = dir / "NotoSansSC-Regular.otf";
  const bool has_latin = std::filesystem::is_regular_file(latin_file, ec) && !ec;
  ec.clear();
  const bool has_cjk = std::filesystem::is_regular_file(cjk_file, ec) && !ec;

  std::lock_guard<std::mutex> lock(impl_->mu);
  auto add_builtin = [&](std::string_view id_sv, const std::filesystem::path& p,
                         FontFallbackRole role) {
    const std::string id(id_sv);
    if (std::find(impl_->builtin_ids.begin(), impl_->builtin_ids.end(), id) ==
        impl_->builtin_ids.end()) {
      impl_->builtin_ids.push_back(id);
    }
    impl_->entries.insert_or_assign(
        id, RegisteredFontEntry{id, core::path_to_utf8(p), 0U, role,
                                FontSourceKind::builtin_default, nullptr});
  };
  if (has_latin) add_builtin(kBuiltinLatinId, latin_file, FontFallbackRole::latin);
  if (has_cjk) add_builtin(kBuiltinCjkId, cjk_file, FontFallbackRole::cjk);
  return impl_->builtin_ids.size();
}

std::size_t FontRegistry::bundled_default_font_count() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->builtin_ids.size();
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
  for (const auto& id : impl_->builtin_ids) {
    const auto it = state->entries.find(id);
    if (it == state->entries.end()) continue;
    state->all_builtin_ids.push_back(id);
    if (it->second.fallback_role == FontFallbackRole::latin) {
      state->builtin_latin_ids.push_back(id);
    } else if (it->second.fallback_role == FontFallbackRole::cjk) {
      state->builtin_cjk_ids.push_back(id);
    }
  }
  return FontRegistrySnapshot(std::move(state));
}

}  // namespace yacut::text
