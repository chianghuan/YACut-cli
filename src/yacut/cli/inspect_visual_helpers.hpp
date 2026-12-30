// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "yacut/editor/editor.hpp"
#include "yacut/editor/grabber.hpp"

namespace yacut::cli {

struct NormalizedCrop {
  double x = 0.0;
  double y = 0.0;
  double w = 1.0;
  double h = 1.0;
};

struct OnionSpec {
  std::int64_t start_ms = 0;
  std::int64_t end_ms = 0;
  std::uint32_t count = 0;
};

enum class SafeAreaMode : std::uint8_t {
  auto_detect = 0,
  vertical_9x16,
  reels_ads,
  title_safe,
  custom,
};

struct SafeAreaSpec {
  SafeAreaMode mode = SafeAreaMode::auto_detect;
  double top_pct = 0.0;
  double right_pct = 0.0;
  double bottom_pct = 0.0;
  double left_pct = 0.0;
};

struct ResolvedSafeArea {
  std::string preset;
  double top_pct = 0.0;
  double right_pct = 0.0;
  double bottom_pct = 0.0;
  double left_pct = 0.0;
  bool dual_action_title = false;
};

// Parse comma-separated non-negative millisecond timestamps (e.g. "2000" or "500,1200,2000,2800").
std::optional<std::vector<std::int64_t>> parse_timestamp_list(std::string_view text);

// Parse normalized top-left crop rect "x,y,w,h" in [0.0, 1.0] (w > 0, h > 0, x+w <= 1.0001, y+h <= 1.0001).
std::optional<NormalizedCrop> parse_crop_rect(std::string_view text);

// Parse onion-skin range "start_ms:end_ms:count" (start_ms >= 0, end_ms > start_ms, 2 <= count <= 32).
std::optional<OnionSpec> parse_onion_spec(std::string_view text);

// Parse safe-area preset ("auto", "vertical-9x16", "reels-ads", "title-safe") or custom "T,R,B,L"
// (0..45 percent or 0.0..0.45 normalized).
std::optional<SafeAreaSpec> parse_safe_area_spec(std::string_view text);

// Resolve `auto` safe-area preset against actual frame dimensions.
ResolvedSafeArea resolve_safe_area(const SafeAreaSpec& spec, std::uint32_t width,
                                   std::uint32_t height);

// Draw crisp dashed safe-area rectangle(s) + corner label onto a BGRA8 frame (before crop).
void draw_safe_area_overlay_bgra(editor::GrabbedFrame& frame, const ResolvedSafeArea& safe);

// Serialize resolved safe-area geometry for `--safe-area --json`.
nlohmann::json serialize_safe_area(const ResolvedSafeArea& safe);

// Draw a crisp top-left text badge onto a BGRA8 cell (used for scene labels on contact sheets).
void draw_cell_badge_bgra(editor::GrabbedFrame& frame, std::string_view label);

// Generate `spec.count` evenly spaced timestamps across [spec.start_ms, spec.end_ms].
std::vector<std::chrono::nanoseconds> build_onion_timestamps(const OnionSpec& spec);

// Crop a BGRA8 frame to the normalized rect (clamped to >= 1x1 within frame bounds).
editor::GrabbedFrame crop_bgra_frame(const editor::GrabbedFrame& src, const NormalizedCrop& crop);

// Composite multiple same-size BGRA8 frames with progressive opacity (earliest faintest,
// latest strongest; normalized weights sum to 1.0 so static backgrounds remain crisp).
editor::GrabbedFrame blend_onion_frames(const std::vector<editor::GrabbedFrame>& frames);

// Draw crisp colored OBB bounding boxes, corner markers, and clip_id badges onto a BGRA8 frame.
void draw_bounds_overlay_bgra(editor::GrabbedFrame& frame,
                              const std::vector<editor::ClipBounds>& layers);

// Serialize a timestamp's layer bounds into the JSON structure for `--show-bounds --json`.
nlohmann::json serialize_frame_bounds(std::int64_t timestamp_ms,
                                      const std::vector<editor::ClipBounds>& layers);

}  // namespace yacut::cli
