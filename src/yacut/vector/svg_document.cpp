// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/vector/svg_document.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>

#include "include/core/SkCanvas.h"
#include "include/core/SkColor.h"
#include "include/core/SkColorSpace.h"
#include "include/core/SkFontMgr.h"
#include "include/core/SkImageInfo.h"
#include "include/core/SkStream.h"
#include "include/core/SkSurface.h"
#include "modules/svg/include/SkSVGDOM.h"
#include "modules/svg/include/SkSVGRenderContext.h"
#include "modules/svg/include/SkSVGSVG.h"

#if defined(__APPLE__)
#include "include/ports/SkFontMgr_mac_ct.h"
#elif defined(_WIN32)
#include "include/ports/SkTypeface_win.h"
#else
#include "include/ports/SkFontMgr_empty.h"
#endif

#include "yacut/vector/svg_style_inliner.hpp"

namespace yacut::vector {
namespace {

constexpr std::uint64_t kMaxSvgFileBytes = 32ULL * 1024ULL * 1024ULL;

sk_sp<SkFontMgr> default_skia_font_mgr() {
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

std::filesystem::path utf8_to_fs_path(std::string_view utf8) {
  const std::u8string u8(utf8.begin(), utf8.end());
  return std::filesystem::path(u8);
}

bool looks_like_svg_xml(std::string_view data) noexcept {
  std::size_t pos = 0;
  if (data.size() >= 3U && static_cast<unsigned char>(data[0]) == 0xEFU &&
      static_cast<unsigned char>(data[1]) == 0xBBU &&
      static_cast<unsigned char>(data[2]) == 0xBFU) {
    pos = 3U;
  }
  while (pos < data.size() && std::isspace(static_cast<unsigned char>(data[pos])) != 0) {
    ++pos;
  }
  if (pos >= data.size() || data[pos] != '<') {
    return false;
  }
  const std::string_view head(data.data() + pos,
                              std::min<std::size_t>(data.size() - pos, 4096U));
  for (std::size_t i = 0; i + 4 <= head.size(); ++i) {
    if (head[i] == '<' && (head[i + 1] == 's' || head[i + 1] == 'S') &&
        (head[i + 2] == 'v' || head[i + 2] == 'V') &&
        (head[i + 3] == 'g' || head[i + 3] == 'G')) {
      if (i + 4 == head.size() ||
          std::isspace(static_cast<unsigned char>(head[i + 4])) != 0 ||
          head[i + 4] == '>' || head[i + 4] == '/') {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

struct SvgDocument::Impl {
  sk_sp<SkSVGDOM> dom;
  float width = 0.0F;
  float height = 0.0F;
};

SvgDocument::SvgDocument(std::shared_ptr<const Impl> impl) noexcept : impl_(std::move(impl)) {}

core::Expected<SvgDocument> SvgDocument::parse(std::string_view svg_xml,
                                               const SvgParseOptions& options) {
  if (!looks_like_svg_xml(svg_xml)) {
    return core::ErrorCode::unsupported_format;
  }

  std::string expanded_storage;
  std::string_view effective_xml = svg_xml;
  if (options.style_overrides != nullptr && !options.style_overrides->is_identity()) {
    expanded_storage = apply_svg_style_overrides(svg_xml, *options.style_overrides);
    effective_xml = expanded_storage;
  } else if (options.inline_css_styles) {
    expanded_storage = inline_svg_styles(svg_xml);
    effective_xml = expanded_storage;
  }

  SkMemoryStream stream(effective_xml.data(), effective_xml.size(), /*copyData=*/false);
  SkSVGDOM::Builder builder;
  if (auto fmgr = default_skia_font_mgr()) {
    builder.setFontManager(std::move(fmgr));
  }

  sk_sp<SkSVGDOM> dom = builder.make(stream);
  if (!dom || dom->getRoot() == nullptr) {
    return core::ErrorCode::decode_failed;
  }

  SkSVGSVG* root = dom->getRoot();
  const SkSVGLength raw_w_len = root->getWidth();
  const SkSVGLength raw_h_len = root->getHeight();
  // Explicit zero or negative non-percentage dimensions must be rejected cleanly.
  if ((raw_w_len.unit() != SkSVGLength::Unit::kPercentage && raw_w_len.value() <= 0.0F) ||
      (raw_h_len.unit() != SkSVGLength::Unit::kPercentage && raw_h_len.value() <= 0.0F)) {
    return core::ErrorCode::decode_failed;
  }
  if ((raw_w_len.unit() == SkSVGLength::Unit::kPercentage && raw_w_len.value() <= 0.0F) ||
      (raw_h_len.unit() == SkSVGLength::Unit::kPercentage && raw_h_len.value() <= 0.0F)) {
    return core::ErrorCode::decode_failed;
  }

  const SkSize intrinsic = root->intrinsicSize(SkSVGLengthContext(SkSize::Make(0.0F, 0.0F)));
  float w = intrinsic.width();
  float h = intrinsic.height();

  const auto& vb = root->getViewBox();
  if (vb.isValid() && vb->width() > 0.0F && vb->height() > 0.0F) {
    if (w <= 0.0F && h <= 0.0F) {
      w = vb->width() * (raw_w_len.value() / 100.0F);
      h = vb->height() * (raw_h_len.value() / 100.0F);
    } else if (w <= 0.0F) {
      w = h * (vb->width() / vb->height());
    } else if (h <= 0.0F) {
      h = w * (vb->height() / vb->width());
    }
  }

  if (!std::isfinite(w) || !std::isfinite(h) || w <= 0.0F || h <= 0.0F) {
    return core::ErrorCode::decode_failed;
  }

  dom->setContainerSize(SkSize::Make(w, h));

  auto impl = std::make_shared<Impl>();
  impl->dom = std::move(dom);
  impl->width = w;
  impl->height = h;
  return SvgDocument(std::move(impl));
}

core::Expected<SvgDocument> SvgDocument::load_file(std::string_view path,
                                                   const SvgParseOptions& options) {
  if (path.empty()) {
    return core::ErrorCode::invalid_argument;
  }
  const std::filesystem::path fs_path = utf8_to_fs_path(path);
  std::error_code ec;
  if (!std::filesystem::is_regular_file(fs_path, ec) || ec) {
    return core::ErrorCode::unsupported_format;
  }
  const std::uint64_t fsize = std::filesystem::file_size(fs_path, ec);
  if (ec || fsize == 0 || fsize > kMaxSvgFileBytes) {
    return core::ErrorCode::unsupported_format;
  }
  std::ifstream in(fs_path, std::ios::binary);
  if (!in.is_open()) {
    return core::ErrorCode::unsupported_format;
  }

  std::string ext = fs_path.extension().string();
  for (char& ch : ext) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  if (ext != ".svg") {
    char head[4096];
    in.read(head, static_cast<std::streamsize>(std::min<std::uint64_t>(fsize, sizeof(head))));
    const std::streamsize got = in.gcount();
    if (got <= 0 || !looks_like_svg_xml(std::string_view(head, static_cast<std::size_t>(got)))) {
      return core::ErrorCode::unsupported_format;
    }
    in.clear();
    in.seekg(0, std::ios::beg);
  }

  std::string bytes(static_cast<std::size_t>(fsize), '\0');
  in.read(bytes.data(), static_cast<std::streamsize>(fsize));
  if (in.gcount() != static_cast<std::streamsize>(fsize)) {
    return core::ErrorCode::unsupported_format;
  }

  SvgParseOptions effective_opts = options;
  std::string parent_dir;
  if (effective_opts.resource_dir.empty()) {
    parent_dir = fs_path.parent_path().string();
    effective_opts.resource_dir = parent_dir;
  }
  return parse(bytes, effective_opts);
}

bool SvgDocument::valid() const noexcept {
  return impl_ != nullptr && impl_->dom != nullptr && impl_->width > 0.0F && impl_->height > 0.0F;
}

float SvgDocument::intrinsic_width() const noexcept {
  return impl_ ? impl_->width : 0.0F;
}

float SvgDocument::intrinsic_height() const noexcept {
  return impl_ ? impl_->height : 0.0F;
}

bool SvgDocument::rasterize_bgra8_straight(std::uint8_t* dst, std::uint32_t dst_width,
                                           std::uint32_t dst_height,
                                           std::size_t dst_stride) const {
  if (!valid() || dst == nullptr || dst_width == 0 || dst_height == 0) {
    return false;
  }
  const std::size_t min_stride = static_cast<std::size_t>(dst_width) * 4U;
  const std::size_t stride = dst_stride == 0 ? min_stride : dst_stride;
  if (stride < min_stride) {
    return false;
  }

  const SkImageInfo premul_info =
      SkImageInfo::Make(static_cast<int>(dst_width), static_cast<int>(dst_height),
                        kBGRA_8888_SkColorType, kPremul_SkAlphaType, SkColorSpace::MakeSRGB());
  sk_sp<SkSurface> surface = SkSurfaces::Raster(premul_info);
  if (!surface) {
    return false;
  }

  SkCanvas* canvas = surface->getCanvas();
  canvas->clear(SK_ColorTRANSPARENT);
  canvas->save();
  canvas->scale(static_cast<float>(dst_width) / impl_->width,
                static_cast<float>(dst_height) / impl_->height);
  impl_->dom->render(canvas);
  canvas->restore();

  const SkImageInfo straight_info =
      SkImageInfo::Make(static_cast<int>(dst_width), static_cast<int>(dst_height),
                        kBGRA_8888_SkColorType, kUnpremul_SkAlphaType, SkColorSpace::MakeSRGB());
  return surface->readPixels(straight_info, dst, stride, 0, 0);
}

namespace internal {

void render_svg_document_to_canvas(const SvgDocument& doc, SkCanvas* canvas,
                                   float dst_x, float dst_y,
                                   float dst_w, float dst_h) noexcept {
  if (!doc.valid() || canvas == nullptr || dst_w <= 0.0F || dst_h <= 0.0F) {
    return;
  }
  const auto& imp = doc.impl();
  if (!imp || !imp->dom || imp->width <= 0.0F || imp->height <= 0.0F) {
    return;
  }
  canvas->save();
  canvas->translate(dst_x, dst_y);
  canvas->scale(dst_w / imp->width, dst_h / imp->height);
  imp->dom->render(canvas);
  canvas->restore();
}

}  // namespace internal
}  // namespace yacut::vector
