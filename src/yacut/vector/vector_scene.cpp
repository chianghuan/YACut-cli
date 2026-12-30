// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/vector/vector_scene.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "include/core/SkBlendMode.h"
#include "include/core/SkCanvas.h"
#include "include/core/SkClipOp.h"
#include "include/core/SkColor.h"
#include "include/core/SkColorSpace.h"
#include "include/core/SkImageFilter.h"
#include "include/core/SkImageInfo.h"
#include "include/core/SkPaint.h"
#include "include/core/SkPath.h"
#include "include/core/SkPathEffect.h"
#include "include/core/SkPicture.h"
#include "include/core/SkPictureRecorder.h"
#include "include/core/SkPoint.h"
#include "include/core/SkRRect.h"
#include "include/core/SkRect.h"
#include "include/core/SkSurface.h"
#include "include/core/SkTileMode.h"
#include "include/effects/SkDashPathEffect.h"
#include "include/effects/SkGradientShader.h"
#include "include/effects/SkImageFilters.h"
#include "include/effects/SkTrimPathEffect.h"
#include "include/utils/SkParsePath.h"

#include "yacut/vector/skia_interop_internal.hpp"
#include "yacut/vector/svg_document.hpp"

namespace yacut::vector {
namespace {

constexpr std::uint64_t kVectorSceneMagic = 0x5941435554564543ULL;  // "YACUTVEC"

SkBlendMode to_sk_blend_mode(core::BlendMode mode) noexcept {
  switch (mode) {
    case core::BlendMode::add:
      return SkBlendMode::kPlus;
    case core::BlendMode::multiply:
      return SkBlendMode::kMultiply;
    case core::BlendMode::screen:
      return SkBlendMode::kScreen;
    case core::BlendMode::overlay:
      return SkBlendMode::kOverlay;
    case core::BlendMode::soft_light:
      return SkBlendMode::kSoftLight;
    case core::BlendMode::source_over:
    default:
      return SkBlendMode::kSrcOver;
  }
}

SkPaint::Cap to_sk_cap(VectorStrokeCap cap) noexcept {
  switch (cap) {
    case VectorStrokeCap::round:
      return SkPaint::kRound_Cap;
    case VectorStrokeCap::square:
      return SkPaint::kSquare_Cap;
    case VectorStrokeCap::butt:
    default:
      return SkPaint::kButt_Cap;
  }
}

SkPaint::Join to_sk_join(VectorStrokeJoin join) noexcept {
  switch (join) {
    case VectorStrokeJoin::round:
      return SkPaint::kRound_Join;
    case VectorStrokeJoin::bevel:
      return SkPaint::kBevel_Join;
    case VectorStrokeJoin::miter:
    default:
      return SkPaint::kMiter_Join;
  }
}

bool paint_is_trimmed_empty(const VectorPaint& vp) noexcept {
  if (!vp.trim.has_value()) {
    return false;
  }
  if (!std::isfinite(vp.trim->start) || !std::isfinite(vp.trim->end)) {
    return true;
  }
  const float s = std::clamp(vp.trim->start, 0.0F, 1.0F);
  const float e = std::clamp(vp.trim->end, 0.0F, 1.0F);
  return std::fabs(e - s) <= 1e-6F;
}

sk_sp<SkPathEffect> build_trim_path_effect(const VectorTrimSpec& trim) {
  const float lo = std::clamp(std::min(trim.start, trim.end), 0.0F, 1.0F);
  const float hi = std::clamp(std::max(trim.start, trim.end), 0.0F, 1.0F);
  const float span = hi - lo;
  if (span <= 1e-6F || span >= 1.0F - 1e-6F) {
    return nullptr;
  }

  const float off = std::isfinite(trim.offset) ? trim.offset : 0.0F;
  const float shifted = lo + off;
  float s = shifted - std::floor(shifted);
  if (s >= 1.0F || s < 0.0F) {
    s = 0.0F;
  }
  if (s + span <= 1.0F + 1e-6F) {
    return SkTrimPathEffect::Make(s, std::min(1.0F, s + span), SkTrimPathEffect::Mode::kNormal);
  }
  const float wrapped_end = std::clamp(s + span - 1.0F, 0.0F, s);
  return SkTrimPathEffect::Make(wrapped_end, s, SkTrimPathEffect::Mode::kInverted);
}

sk_sp<SkPathEffect> build_dash_path_effect(const std::vector<float>& dasharray,
                                           float dashoffset) {
  if (dasharray.empty()) {
    return nullptr;
  }
  std::vector<SkScalar> intervals;
  intervals.reserve(dasharray.size() * 2U);
  float sum = 0.0F;
  for (float v : dasharray) {
    if (!std::isfinite(v) || v < 0.0F) {
      return nullptr;
    }
    intervals.push_back(v);
    sum += v;
  }
  if (sum <= 1e-5F) {
    return nullptr;
  }
  // SVG 规范：若 stroke-dasharray 元素个数为奇数，重复一次凑成偶数交替段。
  if ((intervals.size() & 1U) != 0U) {
    const std::size_t orig = intervals.size();
    for (std::size_t i = 0; i < orig; ++i) {
      intervals.push_back(intervals[i]);
    }
  }
  const float phase = std::isfinite(dashoffset) ? dashoffset : 0.0F;
  return SkDashPathEffect::Make(intervals.data(), static_cast<int>(intervals.size()), phase);
}

SkPaint to_sk_paint(const VectorPaint& vp) {
  SkPaint p;
  p.setAntiAlias(vp.anti_alias);
  p.setStyle(vp.stroke ? SkPaint::kStroke_Style : SkPaint::kFill_Style);
  sk_sp<SkColorSpace> paint_cs =
      vp.color_is_linear ? SkColorSpace::MakeSRGBLinear() : SkColorSpace::MakeSRGB();
  p.setColor4f(SkColor4f{vp.color.r, vp.color.g, vp.color.b, std::clamp(vp.color.a, 0.0F, 1.0F)},
               paint_cs.get());
  p.setStrokeWidth(std::max(0.0F, vp.stroke_width));
  p.setStrokeCap(to_sk_cap(vp.stroke_cap));
  p.setStrokeJoin(to_sk_join(vp.stroke_join));
  p.setStrokeMiter(std::max(0.0F, vp.miter_limit));
  p.setBlendMode(to_sk_blend_mode(vp.blend_mode));

  if (vp.shader.valid()) {
    internal::apply_vector_shader_to_paint(vp.shader, &p);
  } else if (vp.has_linear_gradient && vp.linear_gradient.stops.size() >= 2U) {
    const SkPoint pts[2] = {
        SkPoint::Make(vp.linear_gradient.x0, vp.linear_gradient.y0),
        SkPoint::Make(vp.linear_gradient.x1, vp.linear_gradient.y1),
    };
    std::vector<SkColor4f> colors;
    std::vector<SkScalar> positions;
    colors.reserve(vp.linear_gradient.stops.size());
    positions.reserve(vp.linear_gradient.stops.size());
    for (const VectorGradientStop& st : vp.linear_gradient.stops) {
      colors.push_back(SkColor4f{st.color.r, st.color.g, st.color.b, st.color.a});
      positions.push_back(std::clamp(st.offset, 0.0F, 1.0F));
    }
    sk_sp<SkShader> grad = SkGradientShader::MakeLinear(
        pts, colors.data(), paint_cs, positions.data(),
        static_cast<int>(colors.size()), SkTileMode::kClamp);
    if (grad) {
      p.setShader(std::move(grad));
    }
  }

  sk_sp<SkPathEffect> trim_ef =
      vp.trim.has_value() ? build_trim_path_effect(*vp.trim) : nullptr;
  sk_sp<SkPathEffect> dash_ef =
      build_dash_path_effect(vp.stroke_dasharray, vp.stroke_dashoffset);
  if (dash_ef && trim_ef) {
    p.setPathEffect(SkPathEffect::MakeCompose(std::move(dash_ef), std::move(trim_ef)));
  } else if (trim_ef) {
    p.setPathEffect(std::move(trim_ef));
  } else if (dash_ef) {
    p.setPathEffect(std::move(dash_ef));
  }

  sk_sp<SkImageFilter> img_filter = nullptr;
  if (std::isfinite(vp.blur_sigma) && vp.blur_sigma > 0.0F) {
    img_filter = SkImageFilters::Blur(vp.blur_sigma, vp.blur_sigma, SkTileMode::kDecal, nullptr);
  }
  if (vp.shadow.has_value()) {
    const VectorDropShadow& sh = *vp.shadow;
    const float sig =
        (std::isfinite(sh.blur_sigma) && sh.blur_sigma > 0.0F) ? sh.blur_sigma : 0.0F;
    const float dx = std::isfinite(sh.dx) ? sh.dx : 0.0F;
    const float dy = std::isfinite(sh.dy) ? sh.dy : 0.0F;
    sk_sp<SkColorSpace> sh_cs =
        sh.color_is_linear ? SkColorSpace::MakeSRGBLinear() : SkColorSpace::MakeSRGB();
    img_filter = SkImageFilters::DropShadow(
        dx, dy, sig, sig,
        SkColor4f{sh.color.r, sh.color.g, sh.color.b, std::clamp(sh.color.a, 0.0F, 1.0F)},
        std::move(sh_cs), std::move(img_filter));
  }
  if (img_filter) {
    p.setImageFilter(std::move(img_filter));
  }

  return p;
}

}  // namespace

struct VectorScene::Impl {
  std::uint64_t magic = kVectorSceneMagic;
  float width = 0.0F;
  float height = 0.0F;
  sk_sp<SkPicture> picture;
  std::function<void(SkCanvas*)> custom_draw;
};

VectorScene::VectorScene(std::shared_ptr<const Impl> impl) noexcept : impl_(std::move(impl)) {}

VectorScene VectorScene::from_svg(const SvgDocument& document) {
  if (!document.valid()) {
    return VectorScene{};
  }
  const float w = document.intrinsic_width();
  const float h = document.intrinsic_height();
  SkPictureRecorder recorder;
  SkCanvas* canvas = recorder.beginRecording(w, h);
  internal::render_svg_document_to_canvas(document, canvas, 0.0F, 0.0F, w, h);
  sk_sp<SkPicture> pic = recorder.finishRecordingAsPicture();
  if (!pic) {
    return VectorScene{};
  }
  auto impl = std::make_shared<Impl>();
  impl->width = w;
  impl->height = h;
  impl->picture = std::move(pic);
  return VectorScene(std::move(impl));
}

bool VectorScene::valid() const noexcept {
  return impl_ != nullptr && impl_->magic == kVectorSceneMagic &&
         (impl_->picture != nullptr || static_cast<bool>(impl_->custom_draw)) &&
         impl_->width > 0.0F && impl_->height > 0.0F;
}

float VectorScene::width() const noexcept { return impl_ ? impl_->width : 0.0F; }
float VectorScene::height() const noexcept { return impl_ ? impl_->height : 0.0F; }

VectorRect VectorScene::cull_bounds() const noexcept {
  if (!valid()) {
    return VectorRect{};
  }
  if (impl_->picture) {
    const SkRect r = impl_->picture->cullRect();
    return VectorRect{r.x(), r.y(), r.width(), r.height()};
  }
  return VectorRect{0.0F, 0.0F, impl_->width, impl_->height};
}

std::shared_ptr<const void> VectorScene::opaque_payload() const noexcept {
  if (!valid()) {
    return nullptr;
  }
  return std::static_pointer_cast<const void>(impl_);
}

bool VectorScene::rasterize_cpu(std::uint8_t* dst, std::uint32_t dst_width,
                                std::uint32_t dst_height, std::size_t dst_stride,
                                core::PixelFormat format, hal::AlphaMode alpha_mode,
                                bool clear_transparent) const {
  if (!valid()) {
    return false;
  }
  return rasterize_opaque_cpu(opaque_payload(), impl_->width, impl_->height, dst, dst_width,
                              dst_height, dst_stride, format, alpha_mode, clear_transparent);
}

bool VectorScene::rasterize_opaque_cpu(const std::shared_ptr<const void>& opaque_scene,
                                       float source_width, float source_height, std::uint8_t* dst,
                                       std::uint32_t dst_width, std::uint32_t dst_height,
                                       std::size_t dst_stride, core::PixelFormat format,
                                       hal::AlphaMode alpha_mode, bool clear_transparent) {
  if (!opaque_scene || dst == nullptr || dst_width == 0 || dst_height == 0) {
    return false;
  }

  SkColorType ct = kUnknown_SkColorType;
  std::size_t bpp = 4U;
  sk_sp<SkColorSpace> cs;
  if (format == core::PixelFormat::bgra8) {
    ct = kBGRA_8888_SkColorType;
    bpp = 4U;
    cs = SkColorSpace::MakeSRGB();
  } else if (format == core::PixelFormat::rgba8) {
    ct = kRGBA_8888_SkColorType;
    bpp = 4U;
    cs = SkColorSpace::MakeSRGB();
  } else if (format == core::PixelFormat::rgba16f) {
    ct = kRGBA_F16_SkColorType;
    bpp = 8U;
    cs = SkColorSpace::MakeSRGBLinear();
  } else {
    return false;
  }

  const std::size_t min_stride = static_cast<std::size_t>(dst_width) * bpp;
  const std::size_t stride = dst_stride == 0 ? min_stride : dst_stride;
  if (stride < min_stride) {
    return false;
  }

  const SkImageInfo surf_info = SkImageInfo::Make(
      static_cast<int>(dst_width), static_cast<int>(dst_height), ct, kPremul_SkAlphaType, cs);

  if (alpha_mode == hal::AlphaMode::premultiplied) {
    sk_sp<SkSurface> surface = SkSurfaces::WrapPixels(surf_info, dst, stride);
    if (!surface) {
      return false;
    }
    SkCanvas* canvas = surface->getCanvas();
    canvas->clear(clear_transparent ? SkColors::kTransparent : SkColors::kBlack);
    return internal::replay_opaque_vector_scene(opaque_scene, canvas, source_width, source_height,
                                                dst_width, dst_height);
  }

  sk_sp<SkSurface> surface = SkSurfaces::Raster(surf_info);
  if (!surface) {
    return false;
  }
  SkCanvas* canvas = surface->getCanvas();
  canvas->clear(clear_transparent ? SkColors::kTransparent : SkColors::kBlack);
  if (!internal::replay_opaque_vector_scene(opaque_scene, canvas, source_width, source_height,
                                            dst_width, dst_height)) {
    return false;
  }
  const SkImageInfo dst_info = SkImageInfo::Make(
      static_cast<int>(dst_width), static_cast<int>(dst_height), ct, kUnpremul_SkAlphaType, cs);
  return surface->readPixels(dst_info, dst, stride, 0, 0);
}

struct VectorSceneBuilder::BuilderImpl {
  float width = 0.0F;
  float height = 0.0F;
  SkPictureRecorder recorder;
  SkCanvas* canvas = nullptr;
};

VectorSceneBuilder::VectorSceneBuilder(float width, float height)
    : impl_(std::make_unique<BuilderImpl>()) {
  impl_->width = std::max(0.0F, width);
  impl_->height = std::max(0.0F, height);
  if (impl_->width > 0.0F && impl_->height > 0.0F) {
    impl_->canvas = impl_->recorder.beginRecording(impl_->width, impl_->height);
  }
}

VectorSceneBuilder::~VectorSceneBuilder() = default;

void VectorSceneBuilder::save() {
  if (impl_->canvas != nullptr) {
    impl_->canvas->save();
  }
}

void VectorSceneBuilder::save_layer(float opacity, core::BlendMode blend, float blur_sigma) {
  if (impl_->canvas == nullptr) {
    return;
  }
  SkPaint layer_paint;
  layer_paint.setAlphaf(std::isfinite(opacity) ? std::clamp(opacity, 0.0F, 1.0F) : 1.0F);
  layer_paint.setBlendMode(to_sk_blend_mode(blend));
  if (std::isfinite(blur_sigma) && blur_sigma > 0.0F) {
    layer_paint.setImageFilter(
        SkImageFilters::Blur(blur_sigma, blur_sigma, SkTileMode::kDecal, nullptr));
  }
  impl_->canvas->saveLayer(nullptr, &layer_paint);
}

void VectorSceneBuilder::restore() {
  if (impl_->canvas != nullptr) {
    impl_->canvas->restore();
  }
}

void VectorSceneBuilder::translate(float dx, float dy) {
  if (impl_->canvas != nullptr) {
    impl_->canvas->translate(dx, dy);
  }
}

void VectorSceneBuilder::scale(float sx, float sy) {
  if (impl_->canvas != nullptr) {
    impl_->canvas->scale(sx, sy);
  }
}

void VectorSceneBuilder::rotate_degrees(float degrees) {
  if (impl_->canvas != nullptr) {
    impl_->canvas->rotate(degrees);
  }
}

void VectorSceneBuilder::skew(float sx, float sy) {
  if (impl_->canvas != nullptr) {
    impl_->canvas->skew(sx, sy);
  }
}

void VectorSceneBuilder::clip_rect(const VectorRect& rect, bool anti_alias) {
  if (impl_->canvas != nullptr) {
    impl_->canvas->clipRect(SkRect::MakeXYWH(rect.x, rect.y, rect.width, rect.height),
                            SkClipOp::kIntersect, anti_alias);
  }
}

void VectorSceneBuilder::clip_round_rect(const VectorRect& rect, float rx, float ry,
                                         bool anti_alias) {
  if (impl_->canvas != nullptr) {
    SkRRect rr;
    rr.setRectXY(SkRect::MakeXYWH(rect.x, rect.y, rect.width, rect.height), std::max(0.0F, rx),
                 std::max(0.0F, ry));
    impl_->canvas->clipRRect(rr, SkClipOp::kIntersect, anti_alias);
  }
}

void VectorSceneBuilder::clip_path(const VectorPath& path, bool anti_alias) {
  if (impl_->canvas != nullptr && path.valid()) {
    if (const SkPath* sk_path = internal::extract_sk_path(path); sk_path != nullptr) {
      impl_->canvas->clipPath(*sk_path, SkClipOp::kIntersect, anti_alias);
    }
  }
}

void VectorSceneBuilder::clear(const VectorColor4f& color) {
  if (impl_->canvas != nullptr) {
    impl_->canvas->clear(SkColor4f{color.r, color.g, color.b, color.a});
  }
}

void VectorSceneBuilder::draw_rect(const VectorRect& rect, const VectorPaint& paint) {
  if (impl_->canvas != nullptr && !paint_is_trimmed_empty(paint)) {
    const SkRect r = SkRect::MakeXYWH(rect.x, rect.y, rect.width, rect.height);
    impl_->canvas->drawRect(r, to_sk_paint(paint));
  }
}

void VectorSceneBuilder::draw_round_rect(const VectorRect& rect, float rx, float ry,
                                         const VectorPaint& paint) {
  if (impl_->canvas != nullptr && !paint_is_trimmed_empty(paint)) {
    const SkRect r = SkRect::MakeXYWH(rect.x, rect.y, rect.width, rect.height);
    impl_->canvas->drawRoundRect(r, rx, ry, to_sk_paint(paint));
  }
}

void VectorSceneBuilder::draw_circle(float cx, float cy, float radius, const VectorPaint& paint) {
  if (impl_->canvas != nullptr && !paint_is_trimmed_empty(paint)) {
    impl_->canvas->drawCircle(cx, cy, radius, to_sk_paint(paint));
  }
}

void VectorSceneBuilder::draw_oval(const VectorRect& rect, const VectorPaint& paint) {
  if (impl_->canvas != nullptr && !paint_is_trimmed_empty(paint)) {
    impl_->canvas->drawOval(SkRect::MakeXYWH(rect.x, rect.y, rect.width, rect.height),
                            to_sk_paint(paint));
  }
}

void VectorSceneBuilder::draw_line(float x0, float y0, float x1, float y1,
                                   const VectorPaint& paint) {
  if (impl_->canvas != nullptr && !paint_is_trimmed_empty(paint)) {
    impl_->canvas->drawLine(x0, y0, x1, y1, to_sk_paint(paint));
  }
}

void VectorSceneBuilder::draw_path(const VectorPath& path, const VectorPaint& paint) {
  if (impl_->canvas != nullptr && path.valid() && !paint_is_trimmed_empty(paint)) {
    if (const SkPath* sk_path = internal::extract_sk_path(path); sk_path != nullptr) {
      impl_->canvas->drawPath(*sk_path, to_sk_paint(paint));
    }
  }
}

bool VectorSceneBuilder::draw_svg_path(std::string_view svg_path_d, const VectorPaint& paint) {
  if (impl_->canvas == nullptr || svg_path_d.empty()) {
    return false;
  }
  const std::string c_str(svg_path_d);
  SkPath path;
  if (!SkParsePath::FromSVGString(c_str.c_str(), &path)) {
    return false;
  }
  if (!paint_is_trimmed_empty(paint)) {
    impl_->canvas->drawPath(path, to_sk_paint(paint));
  }
  return true;
}

void VectorSceneBuilder::draw_glyph_run(const VectorGlyphRun& run, const VectorPaint& paint) {
  if (impl_->canvas != nullptr && !run.glyphs.empty() && !paint_is_trimmed_empty(paint)) {
    const SkPaint sk_paint = to_sk_paint(paint);
    internal::draw_vector_glyph_run_to_canvas(run, impl_->canvas, sk_paint, paint);
  }
}

void VectorSceneBuilder::draw_svg(const SvgDocument& document, const VectorRect& dst_rect) {
  if (impl_->canvas != nullptr && document.valid()) {
    internal::render_svg_document_to_canvas(document, impl_->canvas, dst_rect.x, dst_rect.y,
                                            dst_rect.width, dst_rect.height);
  }
}

void VectorSceneBuilder::draw_scene(const VectorScene& scene, float x, float y) {
  if (impl_->canvas == nullptr || !scene.valid()) {
    return;
  }
  const auto opaque = scene.opaque_payload();
  if (!opaque) {
    return;
  }
  const auto* sc_impl = static_cast<const VectorScene::Impl*>(opaque.get());
  if (sc_impl->magic != kVectorSceneMagic) {
    return;
  }
  impl_->canvas->save();
  if (std::fabs(x) > 1e-6F || std::fabs(y) > 1e-6F) {
    impl_->canvas->translate(x, y);
  }
  if (sc_impl->picture != nullptr) {
    sc_impl->picture->playback(impl_->canvas);
  } else if (sc_impl->custom_draw) {
    sc_impl->custom_draw(impl_->canvas);
  }
  impl_->canvas->restore();
}

VectorScene VectorSceneBuilder::finish() {
  if (impl_->canvas == nullptr) {
    return VectorScene{};
  }
  impl_->canvas = nullptr;
  sk_sp<SkPicture> pic = impl_->recorder.finishRecordingAsPicture();
  if (!pic) {
    return VectorScene{};
  }
  auto scene_impl = std::make_shared<VectorScene::Impl>();
  scene_impl->width = impl_->width;
  scene_impl->height = impl_->height;
  scene_impl->picture = std::move(pic);
  return VectorScene(std::move(scene_impl));
}

namespace internal {

bool replay_opaque_vector_scene(const std::shared_ptr<const void>& opaque_scene,
                                SkCanvas* canvas,
                                float source_width,
                                float source_height,
                                std::uint32_t target_width,
                                std::uint32_t target_height) noexcept {
  try {
    if (!opaque_scene || canvas == nullptr || target_width == 0 || target_height == 0) {
      return false;
    }
    const auto* impl = static_cast<const VectorScene::Impl*>(opaque_scene.get());
    if (impl->magic != kVectorSceneMagic) {
      return false;
    }

    const float src_w = (source_width > 0.0F) ? source_width : impl->width;
    const float src_h = (source_height > 0.0F) ? source_height : impl->height;
    if (src_w <= 0.0F || src_h <= 0.0F) {
      return false;
    }

    canvas->save();
    const float sx = static_cast<float>(target_width) / src_w;
    const float sy = static_cast<float>(target_height) / src_h;
    if (std::fabs(sx - 1.0F) > 1e-5F || std::fabs(sy - 1.0F) > 1e-5F) {
      canvas->scale(sx, sy);
    }
    if (impl->picture != nullptr) {
      impl->picture->playback(canvas);
    } else if (impl->custom_draw) {
      impl->custom_draw(canvas);
    } else {
      canvas->restore();
      return false;
    }
    canvas->restore();
    return true;
  } catch (...) {
    return false;
  }
}

std::shared_ptr<const void> make_custom_canvas_scene(
    float width, float height, std::function<void(SkCanvas*)> draw_fn) {
  if (width <= 0.0F || height <= 0.0F || !draw_fn) {
    return nullptr;
  }
  auto impl = std::make_shared<VectorScene::Impl>();
  impl->width = width;
  impl->height = height;
  impl->custom_draw = std::move(draw_fn);
  return std::static_pointer_cast<const void>(impl);
}

}  // namespace internal
}  // namespace yacut::vector
