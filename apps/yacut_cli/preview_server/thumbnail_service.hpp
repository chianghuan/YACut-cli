// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <cstdint>
#include <filesystem>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/draft/draft_model.hpp"
#include "yacut/editor/media_grabber.hpp"
#include "yacut/hal/image_encoder.hpp"

namespace yacut::preview_server {

// Source-media thumbnail sampler & timeline metadata bridge for Review Deck.
// Directly reads `YACutEditor::document()` (zero JSON re-parsing) and delegates decoding
// to `yacut::editor::MediaGrabber` (pure CPU SIMD, zero contention with main preview GPU/audio),
// backed by a 2-tier cache: L1 in-memory LRU + L2 disk cache under `~/.yacut/thumb_cache/`.
class ThumbnailService {
 public:
  ThumbnailService();
  ~ThumbnailService();

  ThumbnailService(const ThumbnailService&) = delete;
  ThumbnailService& operator=(const ThumbnailService&) = delete;

  // Build `/api/timeline` JSON and asset fingerprint map directly from `DraftDocument`.
  void configure_from_document(const yacut::draft::DraftDocument& doc,
                               const std::string& resource_root, std::int64_t duration_ms,
                               double fps);

  // Returns serialized JSON for `GET /api/timeline` / WS `timeline` event.
  std::string timeline_json() const;

  // Sample a source-media thumbnail (no effects) at `t_ms` with fixed target height `height`
  // (width derived by MediaGrabber preserving display aspect ratio & rotation).
  // `tol_ms < 0` uses `GrabTolerance::nearest_keyframe()` (fastest);
  // `tol_ms == 0` uses `GrabTolerance::exact()`;
  // `tol_ms > 0` uses `GrabTolerance::within(tol_ms)`.
  std::optional<std::vector<std::uint8_t>> get_thumbnail_jpeg(const std::string& asset_id,
                                                              std::int64_t t_ms,
                                                              std::uint32_t height = 90,
                                                              std::int64_t tol_ms = -1);

  struct WaveformData {
    std::int64_t duration_ms = 0;
    std::vector<float> peaks;
  };

  // Decode (and cache) the peak amplitude envelope of an asset's audio stream,
  // resampled via max-pooling to `bins` normalized floats in [0.0, 1.0].
  std::optional<WaveformData> get_waveform(const std::string& asset_id, std::uint32_t bins = 512);

  // Release open MediaGrabber handles (e.g. on hibernate or shutdown).
  void release_grabbers();

 private:
  struct AssetEntry {
    std::string media_path;
    std::string fingerprint_hex;
  };

  struct GrabberSlot {
    std::string asset_id;
    std::string media_path;
    std::mutex mutex;
    std::unique_ptr<yacut::editor::MediaGrabber> grabber;
  };

  struct CacheEntry {
    std::string key;
    std::vector<std::uint8_t> jpeg;
  };

  std::shared_ptr<GrabberSlot> acquire_grabber_slot(const std::string& asset_id,
                                                    const std::string& media_path);
  std::optional<std::vector<std::uint8_t>> read_disk_cache(const std::string& cache_key) const;
  void write_disk_cache(const std::string& cache_key, const std::vector<std::uint8_t>& jpeg) const;

  std::filesystem::path disk_cache_dir_;

  mutable std::mutex state_mutex_;
  std::string timeline_json_ = R"({"type":"timeline","duration_ms":0,"fps":30.0,"tracks":[]})";
  std::unordered_map<std::string, AssetEntry> assets_;

  yacut::core::BackendRegistry backends_;
  std::mutex encoder_mutex_;
  std::unique_ptr<yacut::hal::IImageEncoder> encoder_;

  std::mutex grabbers_mutex_;
  std::unordered_map<std::string, std::shared_ptr<GrabberSlot>> grabbers_;

  std::mutex cache_mutex_;
  std::list<CacheEntry> cache_lru_;
  std::unordered_map<std::string, std::list<CacheEntry>::iterator> cache_map_;
  static constexpr std::size_t kMaxCacheEntries = 256;
  static constexpr std::size_t kMaxOpenGrabbers = 6;

  std::mutex waveform_cache_mutex_;
  std::unordered_map<std::string, std::optional<WaveformData>> waveform_cache_;
  static constexpr std::size_t kMaxWaveformCacheEntries = 64;
  static constexpr std::size_t kMaxCachedWaveformBins = 4096;
};

}  // namespace yacut::preview_server
