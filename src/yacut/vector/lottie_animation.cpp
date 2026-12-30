// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/vector/lottie_animation.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>

#include "include/core/SkCanvas.h"
#include "include/core/SkColor.h"
#include "include/core/SkColorSpace.h"
#include "include/core/SkFontMgr.h"
#include "include/core/SkImageInfo.h"
#include "include/core/SkPicture.h"
#include "include/core/SkPictureRecorder.h"
#include "include/core/SkRect.h"
#include "include/core/SkSurface.h"
#include "modules/skottie/include/Skottie.h"

#if defined(__APPLE__)
#include "include/ports/SkFontMgr_mac_ct.h"
#elif defined(_WIN32)
#include "include/ports/SkTypeface_win.h"
#else
#include "include/ports/SkFontMgr_empty.h"
#endif

#include "yacut/vector/skia_interop_internal.hpp"
#include "yacut/vector/vector_scene.hpp"

namespace yacut::vector {
namespace {

constexpr std::uintmax_t kMaxLottieFileBytes = 32ULL * 1024ULL * 1024ULL;

sk_sp<SkFontMgr> default_lottie_font_mgr() {
#if defined(__APPLE__)
  static const sk_sp<SkFontMgr> kMgr = SkFontMgr_New_CoreText(nullptr);
  return kMgr;
#elif defined(_WIN32)
  static const sk_sp<SkFontMgr> kMgr = SkFontMgr_New_DirectWrite();
  return kMgr;
#else
  static const sk_sp<SkFontMgr> kMgr = SkFontMgr_New_Custom_Empty();
  return kMgr;
#endif
}

bool looks_like_lottie_json(std::string_view bytes) noexcept {
  std::size_t pos = 0;
  if (bytes.size() >= 3U && static_cast<unsigned char>(bytes[0]) == 0xEFU &&
      static_cast<unsigned char>(bytes[1]) == 0xBBU &&
      static_cast<unsigned char>(bytes[2]) == 0xBFU) {
    pos = 3U;
  }
  while (pos < bytes.size() && std::isspace(static_cast<unsigned char>(bytes[pos])) != 0) {
    ++pos;
  }
  if (pos >= bytes.size() || bytes[pos] != '{') {
    return false;
  }
  return bytes.find("\"layers\"") != std::string_view::npos &&
         bytes.find("\"fr\"") != std::string_view::npos &&
         bytes.find("\"ip\"") != std::string_view::npos &&
         bytes.find("\"op\"") != std::string_view::npos;
}

}  // namespace

struct LottieAnimation::Impl {
  sk_sp<skottie::Animation> animation;
  float width = 0.0F;
  float height = 0.0F;
  double fps = 30.0;
  double duration_sec = 0.0;
  double in_point = 0.0;
  double out_point = 0.0;
  float total_frames = 0.0F;
};

LottieAnimation::LottieAnimation() = default;
LottieAnimation::~LottieAnimation() = default;
LottieAnimation::LottieAnimation(LottieAnimation&&) noexcept = default;
LottieAnimation& LottieAnimation::operator=(LottieAnimation&&) noexcept = default;

LottieAnimation::LottieAnimation(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

core::Expected<LottieAnimation> LottieAnimation::parse(std::string_view json_bytes,
                                                       std::string_view resource_dir) {
  (void)resource_dir;
  if (!looks_like_lottie_json(json_bytes)) {
    return core::ErrorCode::unsupported_format;
  }

  skottie::Animation::Builder builder;
  if (auto fmgr = default_lottie_font_mgr()) {
    builder.setFontManager(std::move(fmgr));
  }

  sk_sp<skottie::Animation> anim = builder.make(json_bytes.data(), json_bytes.size());
  if (!anim) {
    return core::ErrorCode::unsupported_format;
  }

  const SkSize sz = anim->size();
  const double dur = anim->duration();
  const double fps = anim->fps();
  const double ip = anim->inPoint();
  const double op = anim->outPoint();
  const double frames = (op > ip) ? (op - ip) : (dur * fps);
  if (sz.width() <= 0.0F || sz.height() <= 0.0F || dur <= 0.0 || fps <= 0.0 || frames <= 0.0) {
    return core::ErrorCode::unsupported_format;
  }

  auto impl = std::make_unique<Impl>();
  impl->animation = std::move(anim);
  impl->width = sz.width();
  impl->height = sz.height();
  impl->fps = fps;
  impl->duration_sec = dur;
  impl->in_point = ip;
  impl->out_point = op;
  impl->total_frames = static_cast<float>(frames);
  return LottieAnimation(std::move(impl));
}

core::Expected<LottieAnimation> LottieAnimation::load_file(std::string_view path) {
  if (path.empty()) {
    return core::ErrorCode::unsupported_format;
  }
  const std::u8string u8(path.begin(), path.end());
  const std::filesystem::path fs_path(u8);
  std::string ext = fs_path.extension().string();
  for (char& ch : ext) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  if (ext != ".json" && ext != ".lot") {
    return core::ErrorCode::unsupported_format;
  }
  std::error_code ec;
  if (!std::filesystem::is_regular_file(fs_path, ec) || ec) {
    return core::ErrorCode::unsupported_format;
  }
  const std::uintmax_t sz = std::filesystem::file_size(fs_path, ec);
  if (ec || sz < 16U || sz > kMaxLottieFileBytes) {
    return core::ErrorCode::unsupported_format;
  }
  std::ifstream in(fs_path, std::ios::binary);
  if (!in.is_open()) {
    return core::ErrorCode::unsupported_format;
  }
  std::string bytes(static_cast<std::size_t>(sz), '\0');
  in.read(bytes.data(), static_cast<std::streamsize>(sz));
  if (!in) {
    return core::ErrorCode::unsupported_format;
  }
  const std::string parent_dir = fs_path.parent_path().string();
  return parse(bytes, parent_dir);
}

bool LottieAnimation::valid() const noexcept {
  return impl_ != nullptr && impl_->animation != nullptr;
}

float LottieAnimation::width() const noexcept { return impl_ ? impl_->width : 0.0F; }
float LottieAnimation::height() const noexcept { return impl_ ? impl_->height : 0.0F; }
double LottieAnimation::fps() const noexcept { return impl_ ? impl_->fps : 30.0; }
double LottieAnimation::duration_sec() const noexcept { return impl_ ? impl_->duration_sec : 0.0; }
double LottieAnimation::in_point() const noexcept { return impl_ ? impl_->in_point : 0.0; }
double LottieAnimation::out_point() const noexcept { return impl_ ? impl_->out_point : 0.0; }
float LottieAnimation::total_frames() const noexcept { return impl_ ? impl_->total_frames : 0.0F; }

bool LottieAnimation::render_frame_bgra8_straight(double frame_index, std::uint8_t* dst,
                                                  std::uint32_t dst_width,
                                                  std::uint32_t dst_height,
                                                  std::size_t dst_stride) {
  if (!valid() || dst == nullptr || dst_width == 0 || dst_height == 0) {
    return false;
  }
  const std::size_t min_stride = static_cast<std::size_t>(dst_width) * 4U;
  const std::size_t stride = dst_stride == 0 ? min_stride : dst_stride;
  if (stride < min_stride) {
    return false;
  }

  const double max_f = std::max(0.0, static_cast<double>(impl_->total_frames) - 1e-3);
  const double clamped_frame = std::clamp(frame_index, 0.0, max_f);
  impl_->animation->seekFrame(clamped_frame);

  const SkImageInfo premul_info =
      SkImageInfo::Make(static_cast<int>(dst_width), static_cast<int>(dst_height),
                        kBGRA_8888_SkColorType, kPremul_SkAlphaType, SkColorSpace::MakeSRGB());
  sk_sp<SkSurface> surface = SkSurfaces::Raster(premul_info);
  if (!surface) {
    return false;
  }
  SkCanvas* canvas = surface->getCanvas();
  canvas->clear(SK_ColorTRANSPARENT);
  const SkRect dst_rect =
      SkRect::MakeWH(static_cast<float>(dst_width), static_cast<float>(dst_height));
  impl_->animation->render(canvas, &dst_rect,
                           skottie::Animation::RenderFlag::kSkipTopLevelIsolation);

  const SkImageInfo straight_info =
      SkImageInfo::Make(static_cast<int>(dst_width), static_cast<int>(dst_height),
                        kBGRA_8888_SkColorType, kUnpremul_SkAlphaType, SkColorSpace::MakeSRGB());
  return surface->readPixels(straight_info, dst, stride, 0, 0);
}

VectorScene LottieAnimation::record_frame_scene(double frame_index) {
  if (!valid()) {
    return VectorScene{};
  }
  const double max_f = std::max(0.0, static_cast<double>(impl_->total_frames) - 1e-3);
  const double clamped_frame = std::clamp(frame_index, 0.0, max_f);
  impl_->animation->seekFrame(clamped_frame);

  SkPictureRecorder recorder;
  SkCanvas* rec_canvas = recorder.beginRecording(impl_->width, impl_->height);
  const SkRect bounds = SkRect::MakeWH(impl_->width, impl_->height);
  impl_->animation->render(rec_canvas, &bounds);
  sk_sp<SkPicture> pic = recorder.finishRecordingAsPicture();
  if (!pic) {
    return VectorScene{};
  }

  auto payload = internal::make_custom_canvas_scene(
      impl_->width, impl_->height, [captured = std::move(pic)](SkCanvas* canvas) {
        if (canvas != nullptr && captured != nullptr) {
          captured->playback(canvas);
        }
      });
  return VectorScene(std::static_pointer_cast<const VectorScene::Impl>(payload));
}

}  // namespace yacut::vector
