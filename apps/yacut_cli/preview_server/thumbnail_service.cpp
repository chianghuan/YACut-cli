// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "preview_server/thumbnail_service.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <utility>

#include <nlohmann/json.hpp>

#include "preview_server/platform_process.hpp"
#include "yacut/editor/media_audio_analyze.hpp"
#include "yacut/sdk.hpp"

namespace yacut::preview_server {

namespace {

using json = nlohmann::json;
namespace fs = std::filesystem;

std::string basename_label(const std::string& raw_path) {
  if (raw_path.empty()) {
    return {};
  }
  const std::size_t pos = raw_path.find_last_of("/\\");
  std::string name = (pos == std::string::npos) ? raw_path : raw_path.substr(pos + 1U);
  if (const std::size_t dot = name.rfind('.'); dot != std::string::npos && dot > 0U) {
    const std::string ext = name.substr(dot);
    if (ext == ".yafx" || ext == ".cube") {
      return name.substr(0, dot);
    }
  }
  return name;
}

std::string resolve_asset_path(const std::string& resource_root, const std::string& rel_path) {
  if (rel_path.empty()) {
    return {};
  }
  const fs::path p = path_from_utf8(rel_path);
  std::error_code ec;
  if (p.is_absolute()) {
    const fs::path canon = fs::weakly_canonical(p, ec);
    return path_to_utf8(ec ? p : canon);
  }
  const fs::path combined = path_from_utf8(resource_root) / p;
  const fs::path canon = fs::weakly_canonical(combined, ec);
  return path_to_utf8(ec ? combined : canon);
}

std::string fnv1a64_hex(std::string_view input) {
  std::uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : input) {
    h ^= static_cast<std::uint64_t>(c);
    h *= 1099511628211ULL;
  }
  char buf[17]{};
  std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
  return std::string(buf);
}

std::string compute_file_fingerprint(const std::string& media_path) {
  std::error_code ec;
  const fs::path p = path_from_utf8(media_path);
  const auto sz = fs::file_size(p, ec);
  const std::uint64_t size_val = ec ? 0ULL : static_cast<std::uint64_t>(sz);
  ec.clear();
  const auto wt = fs::last_write_time(p, ec);
  const std::int64_t mtime_val =
      ec ? 0LL : std::chrono::duration_cast<std::chrono::seconds>(wt.time_since_epoch()).count();
  return fnv1a64_hex(media_path + "|" + std::to_string(size_val) + "|" + std::to_string(mtime_val));
}

const char* track_kind_str(yacut::draft::TrackKind k) noexcept {
  switch (k) {
    case yacut::draft::TrackKind::video:
      return "video";
    case yacut::draft::TrackKind::audio:
      return "audio";
    case yacut::draft::TrackKind::subtitle:
      return "subtitle";
  }
  return "video";
}

const char* clip_kind_str(yacut::draft::ClipKind k) noexcept {
  switch (k) {
    case yacut::draft::ClipKind::video:
      return "video";
    case yacut::draft::ClipKind::image:
      return "image";
    case yacut::draft::ClipKind::audio:
      return "audio";
    case yacut::draft::ClipKind::text:
      return "text";
    case yacut::draft::ClipKind::adjustment:
      return "adjustment";
    case yacut::draft::ClipKind::generator:
      return "graphic";
  }
  return "video";
}

}  // namespace

ThumbnailService::ThumbnailService() : disk_cache_dir_(get_home_dir() / ".yacut" / "thumb_cache") {
  static_cast<void>(yacut::register_default_backends(backends_));
  const auto encoders = backends_.available(yacut::core::BackendKind::image_encoder);
  for (const auto& info : encoders) {
    auto created = backends_.create(yacut::core::BackendKind::image_encoder, info.name);
    if (created && created.value() &&
        dynamic_cast<yacut::hal::IImageEncoder*>(created.value().get()) != nullptr) {
      encoder_.reset(static_cast<yacut::hal::IImageEncoder*>(created.value().release()));
      break;
    }
  }
}

ThumbnailService::~ThumbnailService() { release_grabbers(); }

void ThumbnailService::release_grabbers() {
  std::unordered_map<std::string, std::shared_ptr<GrabberSlot>> old;
  {
    std::lock_guard<std::mutex> lock(grabbers_mutex_);
    old.swap(grabbers_);
  }
  for (auto& [id, slot] : old) {
    std::lock_guard<std::mutex> slock(slot->mutex);
    if (slot->grabber) {
      slot->grabber->close();
      slot->grabber.reset();
    }
  }
}

void ThumbnailService::configure_from_document(const yacut::draft::DraftDocument& doc,
                                               const std::string& resource_root,
                                               std::int64_t duration_ms, double fps) {
  release_grabbers();

  std::unordered_map<std::string, AssetEntry> new_assets;
  std::unordered_map<std::string, std::string> asset_labels;

  json out;
  out["type"] = "timeline";
  out["duration_ms"] = duration_ms;
  out["fps"] = fps;
  out["tracks"] = json::array();

  if (doc.media) {
    out["canvas"] = {{"width", doc.media->canvas.width}, {"height", doc.media->canvas.height}};
    for (const auto& [asset_id, asset] : doc.media->assets) {
      if (!asset.path.empty()) {
        const std::string abs = resolve_asset_path(resource_root, asset.path);
        new_assets[asset_id] = AssetEntry{abs, compute_file_fingerprint(abs)};
        asset_labels[asset_id] = basename_label(asset.path);
      } else {
        asset_labels[asset_id] = asset_id;
      }
    }
  }

  auto lookup_label = [&](const std::string& id) -> std::string {
    if (const auto it = asset_labels.find(id); it != asset_labels.end() && !it->second.empty()) {
      return it->second;
    }
    return basename_label(id);
  };

  auto is_effect_bypassed = [&](const std::string& fx_id) -> bool {
    if (!doc.params || fx_id.empty()) {
      return false;
    }
    const auto it = doc.params->effects.find(fx_id);
    return it != doc.params->effects.end() && it->second.bypass;
  };

  if (doc.topology) {
    const std::int64_t resolved_auto_end_ms = yacut::draft::resolve_auto_end_ms(*doc.topology);
    std::int64_t max_end_ms = duration_ms;
    for (const auto& trk : doc.topology->tracks) {
      json j_track;
      j_track["id"] = trk.id;
      if (!trk.name.empty()) {
        j_track["name"] = trk.name;
      }
      j_track["kind"] = track_kind_str(trk.kind);
      if (trk.is_guide) {
        j_track["guide"] = true;
      }
      if (trk.matte.has_value() &&
          (!trk.matte->track_id.empty() || !trk.matte->from_effect_id.empty())) {
        json j_matte = json::object();
        if (!trk.matte->track_id.empty()) {
          j_matte["track"] = trk.matte->track_id;
        }
        if (!trk.matte->from_effect_id.empty()) {
          j_matte["from_effect"] = trk.matte->from_effect_id;
        }
        if (!trk.matte->port_name.empty()) {
          j_matte["port"] = trk.matte->port_name;
        } else if (trk.matte->port != 0U) {
          j_matte["port"] = std::to_string(static_cast<unsigned>(trk.matte->port));
        }
        j_matte["mode"] = yacut::core::mask_mode_name(trk.matte->mode);
        j_track["matte"] = std::move(j_matte);
      }
      j_track["clips"] = json::array();
      j_track["transitions"] = json::array();

      for (const auto& clip : trk.clips) {
        const std::int64_t resolved_end_ms =
            yacut::draft::resolve_clip_end_ms(clip, resolved_auto_end_ms);
        max_end_ms = std::max(max_end_ms, resolved_end_ms);

        std::string label;
        if (clip.kind == yacut::draft::ClipKind::text && !clip.text.empty()) {
          label = clip.text;
        } else if (!clip.asset_id.empty()) {
          label = lookup_label(clip.asset_id);
        } else {
          label = clip.id;
        }

        json j_effects = json::array();
        for (const auto& fx : clip.effects) {
          json j_fx;
          j_fx["id"] = fx.id;
          j_fx["asset"] = fx.asset_id;
          j_fx["label"] = !fx.asset_id.empty() ? lookup_label(fx.asset_id) : fx.id;
          j_fx["bypass"] = is_effect_bypassed(fx.id);
          j_fx["local_span"] = fx.is_local_span();
          j_effects.push_back(std::move(j_fx));
        }

        json j_clip;
        j_clip["id"] = clip.id;
        j_clip["type"] = clip_kind_str(clip.kind);
        j_clip["asset"] = clip.asset_id;
        j_clip["label"] = label;
        j_clip["start_ms"] = clip.timeline_start_ms;
        j_clip["end_ms"] = resolved_end_ms;
        if (clip.auto_end) {
          j_clip["auto_end"] = true;
        }
        j_clip["source_in_ms"] = clip.source_in_ms;
        j_clip["speed"] = clip.speed;
        j_clip["reversed"] = clip.reversed;
        j_clip["effects"] = std::move(j_effects);
        j_track["clips"].push_back(std::move(j_clip));
      }

      for (const auto& tr : trk.transitions) {
        json j_tr;
        j_tr["id"] = tr.id;
        j_tr["from_clip"] = tr.from_clip;
        j_tr["to_clip"] = tr.to_clip;
        j_tr["asset"] = tr.asset_id;
        j_tr["label"] = !tr.asset_id.empty() ? lookup_label(tr.asset_id) : tr.id;
        j_tr["duration_ms"] = tr.duration_ms;
        j_tr["bypass"] = is_effect_bypassed(tr.id);
        j_track["transitions"].push_back(std::move(j_tr));
      }

      out["tracks"].push_back(std::move(j_track));
    }
    out["duration_ms"] = max_end_ms;
  }

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    assets_ = std::move(new_assets);
    timeline_json_ = out.dump();
  }
}

std::string ThumbnailService::timeline_json() const {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return timeline_json_;
}

std::shared_ptr<ThumbnailService::GrabberSlot> ThumbnailService::acquire_grabber_slot(
    const std::string& asset_id, const std::string& media_path) {
  std::lock_guard<std::mutex> glock(grabbers_mutex_);
  if (const auto it = grabbers_.find(asset_id);
      it != grabbers_.end() && it->second->media_path == media_path) {
    return it->second;
  }
  if (grabbers_.size() >= kMaxOpenGrabbers) {
    grabbers_.erase(grabbers_.begin());
  }
  auto slot = std::make_shared<GrabberSlot>();
  slot->asset_id = asset_id;
  slot->media_path = media_path;
  grabbers_[asset_id] = slot;
  return slot;
}

std::optional<std::vector<std::uint8_t>> ThumbnailService::read_disk_cache(
    const std::string& cache_key) const {
  const fs::path file_path = disk_cache_dir_ / (cache_key + ".jpg");
  std::error_code ec;
  if (!fs::is_regular_file(file_path, ec) || ec) {
    return std::nullopt;
  }
  std::ifstream ifs(file_path, std::ios::binary);
  if (!ifs) {
    return std::nullopt;
  }
  std::vector<std::uint8_t> data((std::istreambuf_iterator<char>(ifs)),
                                 std::istreambuf_iterator<char>());
  if (data.size() < 4U || data[0] != 0xFFU || data[1] != 0xD8U) {
    return std::nullopt;
  }
  return data;
}

void ThumbnailService::write_disk_cache(const std::string& cache_key,
                                        const std::vector<std::uint8_t>& jpeg) const {
  if (jpeg.empty()) {
    return;
  }
  std::error_code ec;
  fs::create_directories(disk_cache_dir_, ec);
  if (ec) {
    return;
  }
  const fs::path final_path = disk_cache_dir_ / (cache_key + ".jpg");
  const fs::path tmp_path = disk_cache_dir_ / (cache_key + ".tmp");
  {
    std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
    if (!ofs) {
      return;
    }
    ofs.write(reinterpret_cast<const char*>(jpeg.data()),
              static_cast<std::streamsize>(jpeg.size()));
    if (!ofs.good()) {
      return;
    }
  }
  fs::rename(tmp_path, final_path, ec);
  if (ec) {
    fs::remove(tmp_path, ec);
  }
}

std::optional<std::vector<std::uint8_t>> ThumbnailService::get_thumbnail_jpeg(
    const std::string& asset_id, std::int64_t t_ms, std::uint32_t height, std::int64_t tol_ms) {
  if (asset_id.empty()) {
    return std::nullopt;
  }

  const std::uint32_t clamped_h = std::clamp<std::uint32_t>(height, 48U, 180U);
  const std::int64_t clamped_t = std::max<std::int64_t>(0, t_ms);
  const std::string mode_tag = (tol_ms < 0) ? "kf" : ("t" + std::to_string(tol_ms));

  AssetEntry asset;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    const auto it = assets_.find(asset_id);
    if (it == assets_.end() || it->second.media_path.empty()) {
      return std::nullopt;
    }
    asset = it->second;
  }

  const std::string cache_key = asset.fingerprint_hex + "_" + std::to_string(clamped_t) + "_h" +
                                std::to_string(clamped_h) + "_" + mode_tag;

  // L1: In-memory LRU cache.
  {
    std::lock_guard<std::mutex> clock(cache_mutex_);
    if (const auto it = cache_map_.find(cache_key); it != cache_map_.end()) {
      cache_lru_.splice(cache_lru_.begin(), cache_lru_, it->second);
      return it->second->jpeg;
    }
  }

  // L2: Persistent disk cache (~/.yacut/thumb_cache/).
  if (auto disk_hit = read_disk_cache(cache_key); disk_hit.has_value()) {
    std::lock_guard<std::mutex> clock(cache_mutex_);
    if (cache_lru_.size() >= kMaxCacheEntries) {
      cache_map_.erase(cache_lru_.back().key);
      cache_lru_.pop_back();
    }
    cache_lru_.push_front(CacheEntry{cache_key, *disk_hit});
    cache_map_[cache_key] = cache_lru_.begin();
    return disk_hit;
  }

  // L3: Pure-CPU MediaGrabber decode (zero contention with main preview GPU/audio).
  const auto slot = acquire_grabber_slot(asset_id, asset.media_path);
  if (!slot) {
    return std::nullopt;
  }

  yacut::editor::GrabbedFrame frame{};
  {
    std::lock_guard<std::mutex> slock(slot->mutex);
    if (!slot->grabber) {
      yacut::editor::MediaGrabberConfig cfg{};
      cfg.backends = &backends_;
      cfg.prefer_gpu = false;
      cfg.worker_threads = 1;
      auto opened = yacut::editor::MediaGrabber::open(slot->media_path, cfg);
      if (!opened || !opened.value() || !opened.value()->valid()) {
        return std::nullopt;
      }
      slot->grabber = std::move(opened.value());
    }

    const auto dur_ns = slot->grabber->duration();
    std::chrono::nanoseconds target_pts = std::chrono::milliseconds(clamped_t);
    if (dur_ns > std::chrono::nanoseconds::zero() && target_pts >= dur_ns) {
      target_pts =
          std::max(std::chrono::nanoseconds::zero(), dur_ns - std::chrono::milliseconds(50));
    }

    yacut::editor::MediaGrabOptions gopts{};
    gopts.width = 0;  // Derived from source display aspect ratio (with SAR + rotation).
    gopts.height = clamped_h;
    if (tol_ms < 0) {
      gopts.tolerance = yacut::editor::GrabTolerance::nearest_keyframe();
    } else if (tol_ms == 0) {
      gopts.tolerance = yacut::editor::GrabTolerance::exact();
    } else {
      gopts.tolerance = yacut::editor::GrabTolerance::within(std::chrono::milliseconds(tol_ms));
    }

    auto grabbed = slot->grabber->grab(target_pts, gopts);
    if (!grabbed) {
      return std::nullopt;
    }
    frame = std::move(grabbed.value());
  }

  if (frame.pixels.empty() || frame.width == 0 || frame.height == 0) {
    return std::nullopt;
  }

  yacut::hal::ImageInput img{};
  img.data = frame.pixels.data();
  img.width = frame.width;
  img.height = frame.height;
  img.stride = frame.width * 4U;
  img.format = yacut::hal::PixelFormat::bgra8;

  yacut::hal::ImageEncodeOptions eopts{};
  eopts.format = yacut::hal::ImageEncodeFormat::jpeg;
  eopts.jpeg_quality = 74;

  yacut::core::Expected<std::vector<std::uint8_t>> encoded = yacut::core::ErrorCode::not_ready;
  {
    std::lock_guard<std::mutex> elock(encoder_mutex_);
    if (encoder_) {
      encoded = encoder_->encode_to_memory(img, eopts);
    }
  }
  if (!encoded || encoded.value().empty()) {
    return std::nullopt;
  }

  std::vector<std::uint8_t> jpeg = std::move(encoded.value());
  write_disk_cache(cache_key, jpeg);

  {
    std::lock_guard<std::mutex> clock(cache_mutex_);
    if (cache_lru_.size() >= kMaxCacheEntries) {
      cache_map_.erase(cache_lru_.back().key);
      cache_lru_.pop_back();
    }
    cache_lru_.push_front(CacheEntry{cache_key, jpeg});
    cache_map_[cache_key] = cache_lru_.begin();
  }
  return jpeg;
}

namespace {

std::vector<float> resample_peaks_max_pool(const std::vector<float>& src, std::size_t target_bins) {
  std::vector<float> out(target_bins, 0.0F);
  if (src.empty() || target_bins == 0U) {
    return out;
  }
  const std::size_t n = src.size();
  for (std::size_t i = 0; i < target_bins; ++i) {
    const double start_f =
        (static_cast<double>(i) * static_cast<double>(n)) / static_cast<double>(target_bins);
    const double end_f =
        (static_cast<double>(i + 1U) * static_cast<double>(n)) / static_cast<double>(target_bins);
    const std::size_t idx0 = std::min(n - 1U, static_cast<std::size_t>(std::floor(start_f)));
    const std::size_t idx1 =
        std::min(n, std::max(idx0 + 1U, static_cast<std::size_t>(std::ceil(end_f))));
    float max_v = 0.0F;
    for (std::size_t k = idx0; k < idx1; ++k) {
      const float v = src[k];
      if (std::isfinite(v) && v > max_v) {
        max_v = v;
      }
    }
    out[i] = std::clamp(max_v, 0.0F, 1.0F);
  }
  return out;
}

}  // namespace

std::optional<ThumbnailService::WaveformData> ThumbnailService::get_waveform(
    const std::string& asset_id, std::uint32_t bins) {
  if (asset_id.empty()) {
    return std::nullopt;
  }
  const std::uint32_t clamped_bins = std::clamp<std::uint32_t>(bins, 32U, 4096U);

  AssetEntry asset;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    const auto it = assets_.find(asset_id);
    if (it == assets_.end() || it->second.media_path.empty()) {
      return std::nullopt;
    }
    asset = it->second;
  }

  const std::string cache_key = asset.fingerprint_hex + "|" + asset.media_path;

  {
    std::lock_guard<std::mutex> wlock(waveform_cache_mutex_);
    if (const auto it = waveform_cache_.find(cache_key); it != waveform_cache_.end()) {
      if (!it->second.has_value() || it->second->peaks.empty()) {
        return std::nullopt;
      }
      return WaveformData{
          it->second->duration_ms,
          resample_peaks_max_pool(it->second->peaks, static_cast<std::size_t>(clamped_bins)),
      };
    }
  }

  yacut::editor::AudioAnalyzeOptions opts{};
  opts.peak_window_ms = 10U;
  opts.detect_beats = false;
  auto analyzed = yacut::editor::analyze_media_audio(asset.media_path, opts);

  std::optional<WaveformData> cached;
  if (analyzed && analyzed.value().duration_ms > 0 && !analyzed.value().waveform_peaks.empty()) {
    const auto& report = analyzed.value();
    std::vector<float> raw_peaks;
    raw_peaks.reserve(report.waveform_peaks.size());
    for (const auto& bin : report.waveform_peaks) {
      const float v =
          std::isfinite(bin.peak_linear) ? std::clamp(bin.peak_linear, 0.0F, 1.0F) : 0.0F;
      raw_peaks.push_back(v);
    }
    if (raw_peaks.size() > kMaxCachedWaveformBins) {
      raw_peaks = resample_peaks_max_pool(raw_peaks, kMaxCachedWaveformBins);
    }
    cached = WaveformData{report.duration_ms, std::move(raw_peaks)};
  }

  {
    std::lock_guard<std::mutex> wlock(waveform_cache_mutex_);
    if (waveform_cache_.size() >= kMaxWaveformCacheEntries) {
      waveform_cache_.clear();
    }
    waveform_cache_[cache_key] = cached;
  }

  if (!cached.has_value() || cached->peaks.empty()) {
    return std::nullopt;
  }
  return WaveformData{
      cached->duration_ms,
      resample_peaks_max_pool(cached->peaks, static_cast<std::size_t>(clamped_bins)),
  };
}

}  // namespace yacut::preview_server
