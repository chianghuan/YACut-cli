// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Apple 内部 CoreVideo 像素格式与色彩附件映射工具（仅供 src/yacut/platform/apple/*.{cpp,mm} 使用）。

#include <CoreVideo/CoreVideo.h>

#include "yacut/hal/media_info.hpp"
#include "yacut/hal/renderer.hpp"

namespace yacut::platform::apple {

inline OSType cv_biplanar_pixel_format(hal::PixelFormat fmt, bool full_range) noexcept {
  if (fmt == hal::PixelFormat::p010) {
    return full_range ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
                      : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
  }
  if (fmt == hal::PixelFormat::p210) {
    return full_range ? kCVPixelFormatType_422YpCbCr10BiPlanarFullRange
                      : kCVPixelFormatType_422YpCbCr10BiPlanarVideoRange;
  }
  return full_range ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                    : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
}

inline CFStringRef cv_color_primaries(hal::ColorPrimaries p) noexcept {
  switch (p) {
    case hal::ColorPrimaries::bt601:
      return kCVImageBufferColorPrimaries_SMPTE_C;
    case hal::ColorPrimaries::display_p3:
      return kCVImageBufferColorPrimaries_P3_D65;
    case hal::ColorPrimaries::bt2020:
      return kCVImageBufferColorPrimaries_ITU_R_2020;
    case hal::ColorPrimaries::bt709:
    case hal::ColorPrimaries::unspecified:
      return kCVImageBufferColorPrimaries_ITU_R_709_2;
  }
  return kCVImageBufferColorPrimaries_ITU_R_709_2;
}

inline CFStringRef cv_color_transfer(hal::TransferFunction tf) noexcept {
  switch (tf) {
    case hal::TransferFunction::srgb:
      return kCVImageBufferTransferFunction_sRGB;
    case hal::TransferFunction::linear:
      return kCVImageBufferTransferFunction_Linear;
    case hal::TransferFunction::pq:
      return kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ;
    case hal::TransferFunction::hlg:
      return kCVImageBufferTransferFunction_ITU_R_2100_HLG;
    case hal::TransferFunction::sdr:
    case hal::TransferFunction::unspecified:
      return kCVImageBufferTransferFunction_ITU_R_709_2;
  }
  return kCVImageBufferTransferFunction_ITU_R_709_2;
}

inline CFStringRef cv_color_matrix(const hal::ColorInfo& color) noexcept {
  switch (color.matrix) {
    case hal::MatrixCoefficients::bt601:
      return kCVImageBufferYCbCrMatrix_ITU_R_601_4;
    case hal::MatrixCoefficients::bt2020_ncl:
    case hal::MatrixCoefficients::smpte2085:
      return kCVImageBufferYCbCrMatrix_ITU_R_2020;
    case hal::MatrixCoefficients::bt709:
    case hal::MatrixCoefficients::identity:
    case hal::MatrixCoefficients::unspecified:
      if (color.primaries == hal::ColorPrimaries::bt2020) {
        return kCVImageBufferYCbCrMatrix_ITU_R_2020;
      }
      return kCVImageBufferYCbCrMatrix_ITU_R_709_2;
  }
  return kCVImageBufferYCbCrMatrix_ITU_R_709_2;
}

inline void attach_cv_color_info(CVPixelBufferRef pb, const hal::ColorInfo& color) noexcept {
  if (pb == nullptr) {
    return;
  }
  CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, cv_color_primaries(color.primaries),
                        kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, cv_color_transfer(color.transfer),
                        kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, cv_color_matrix(color),
                        kCVAttachmentMode_ShouldPropagate);
}

}  // namespace yacut::platform::apple
