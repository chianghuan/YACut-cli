// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/vector/vector_path.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

#include "include/core/SkContourMeasure.h"
#include "include/core/SkPath.h"
#include "include/core/SkPoint.h"
#include "include/core/SkRect.h"
#include "include/utils/SkParsePath.h"

#include "yacut/vector/skia_interop_internal.hpp"

namespace yacut::vector {
namespace {

constexpr float kRadToDeg = 180.0F / 3.14159265358979323846F;

struct ContourRecord {
  sk_sp<SkContourMeasure> measure;
  float start_dist = 0.0F;
  float end_dist = 0.0F;
  float length = 0.0F;
};

}  // namespace

struct VectorPath::Impl {
  SkPath path;
  VectorRect bounds{};
  float total_length = 0.0F;
  std::vector<ContourRecord> contours;
};

VectorPath::VectorPath(std::shared_ptr<const Impl> impl) noexcept : impl_(std::move(impl)) {}

core::Expected<VectorPath> VectorPath::from_svg_string(std::string_view svg_path_d) {
  while (!svg_path_d.empty() &&
         std::isspace(static_cast<unsigned char>(svg_path_d.front())) != 0) {
    svg_path_d.remove_prefix(1);
  }
  while (!svg_path_d.empty() &&
         std::isspace(static_cast<unsigned char>(svg_path_d.back())) != 0) {
    svg_path_d.remove_suffix(1);
  }
  if (svg_path_d.empty()) {
    return core::ErrorCode::invalid_argument;
  }

  const std::string c_str(svg_path_d);
  SkPath parsed;
  if (!SkParsePath::FromSVGString(c_str.c_str(), &parsed)) {
    return core::ErrorCode::invalid_argument;
  }

  auto impl = std::make_shared<Impl>();
  const SkRect tb = parsed.computeTightBounds();
  impl->bounds = VectorRect{tb.x(), tb.y(), tb.width(), tb.height()};

  SkContourMeasureIter iter(parsed, /*forceClosed=*/false);
  float accum = 0.0F;
  while (sk_sp<SkContourMeasure> cm = iter.next()) {
    const float len = cm->length();
    if (std::isfinite(len) && len > 0.0F) {
      ContourRecord rec;
      rec.measure = std::move(cm);
      rec.start_dist = accum;
      rec.length = len;
      accum += len;
      rec.end_dist = accum;
      impl->contours.push_back(std::move(rec));
    }
  }
  impl->total_length = accum;
  impl->path = parsed;
  return VectorPath(std::move(impl));
}

bool VectorPath::valid() const noexcept { return impl_ != nullptr; }

float VectorPath::total_length() const noexcept {
  return impl_ != nullptr ? impl_->total_length : 0.0F;
}

VectorRect VectorPath::tight_bounds() const noexcept {
  return impl_ != nullptr ? impl_->bounds : VectorRect{};
}

std::optional<VectorPosTan> VectorPath::pos_tan(float progress) const noexcept {
  if (!valid() || !std::isfinite(progress) || impl_->total_length <= 0.0F ||
      impl_->contours.empty()) {
    return std::nullopt;
  }

  const float clamped_p = std::clamp(progress, 0.0F, 1.0F);
  const float target_dist = clamped_p * impl_->total_length;

  const ContourRecord* chosen = &impl_->contours.back();
  for (const ContourRecord& rec : impl_->contours) {
    if (target_dist <= rec.end_dist) {
      chosen = &rec;
      break;
    }
  }

  const float local_dist = std::clamp(target_dist - chosen->start_dist, 0.0F, chosen->length);
  SkPoint pos{};
  SkVector tan{};
  if (!chosen->measure || !chosen->measure->getPosTan(local_dist, &pos, &tan)) {
    return std::nullopt;
  }

  const float deg = std::atan2(tan.fY, tan.fX) * kRadToDeg;
  return VectorPosTan{pos.fX, pos.fY, deg};
}

namespace internal {

const SkPath* extract_sk_path(const VectorPath& path) noexcept {
  const auto& imp = path.impl();
  return imp != nullptr ? &imp->path : nullptr;
}

}  // namespace internal
}  // namespace yacut::vector
