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

// Parse comma-separated non-negative millisecond timestamps (e.g. "2000" or "500,1200,2000,2800").
std::optional<std::vector<std::int64_t>> parse_timestamp_list(std::string_view text);

// Parse normalized top-left crop rect "x,y,w,h" in [0.0, 1.0] (w > 0, h > 0, x+w <= 1.0001, y+h <= 1.0001).
std::optional<NormalizedCrop> parse_crop_rect(std::string_view text);

// Parse onion-skin range "start_ms:end_ms:count" (start_ms >= 0, end_ms > start_ms, 2 <= count <= 32).
std::optional<OnionSpec> parse_onion_spec(std::string_view text);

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
