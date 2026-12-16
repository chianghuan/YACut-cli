// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/apple/videotoolbox_encoder.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <TargetConditionals.h>
#include <VideoToolbox/VideoToolbox.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "yacut/core/color_math.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/platform/apple/cv_pixel_buffer_box.hpp"

namespace yacut::platform::apple {
namespace {

constexpr std::int64_t kNanosecondsPerSecond = 1'000'000'000LL;
constexpr std::uint32_t kMaxVtWidth = 8192;
constexpr std::uint32_t kMaxVtHeight = 4320;
constexpr std::uint32_t kMaxVtSessions = 8;

// 兼容较旧 Apple SDK（未定义 kCMVideoCodecType_AV1 常量时）。
constexpr CMVideoCodecType kAv1CodecType = 'av01';

CMVideoCodecType prores_cm_codec_type(hal::VideoProfile profile) noexcept {
  switch (profile) {
    case hal::VideoProfile::prores_proxy:
      return kCMVideoCodecType_AppleProRes422Proxy;
    case hal::VideoProfile::prores_lt:
      return kCMVideoCodecType_AppleProRes422LT;
    case hal::VideoProfile::prores_422_hq:
      return kCMVideoCodecType_AppleProRes422HQ;
    case hal::VideoProfile::prores_422:
    case hal::VideoProfile::auto_select:
    default:
      return kCMVideoCodecType_AppleProRes422;
  }
}

inline std::uint8_t clamp_u8(int value) noexcept {
  return static_cast<std::uint8_t>(std::clamp(value, 0, 255));
}

using RgbToYuvCoeffs = core::color_math::RgbToYuvFixedQ8;

RgbToYuvCoeffs select_coeffs(const hal::ColorInfo& color) noexcept {
  return core::color_math::rgb_to_yuv_fixed_q8(color.matrix, color.range);
}

void convert_rgb32_to_nv12(const std::uint8_t* src, std::uint32_t width, std::uint32_t height,
                           bool is_rgba, const hal::ColorInfo& color, std::uint8_t* y_plane,
                           std::size_t y_stride, std::uint8_t* uv_plane,
                           std::size_t uv_stride) noexcept {
  const RgbToYuvCoeffs c = select_coeffs(color);
  const int r_idx = is_rgba ? 0 : 2;
  const int g_idx = 1;
  const int b_idx = is_rgba ? 2 : 0;
  const std::size_t src_stride = static_cast<std::size_t>(width) * 4U;

  for (std::uint32_t y = 0; y < height; y += 2) {
    const std::uint8_t* src0 = src + static_cast<std::size_t>(y) * src_stride;
    const std::uint8_t* src1 = src0 + src_stride;
    std::uint8_t* y0 = y_plane + static_cast<std::size_t>(y) * y_stride;
    std::uint8_t* y1 = y0 + y_stride;
    std::uint8_t* uv_row = uv_plane + static_cast<std::size_t>(y / 2U) * uv_stride;

    for (std::uint32_t x = 0; x < width; x += 2) {
      const std::uint8_t* p00 = src0 + static_cast<std::size_t>(x) * 4U;
      const std::uint8_t* p01 = p00 + 4U;
      const std::uint8_t* p10 = src1 + static_cast<std::size_t>(x) * 4U;
      const std::uint8_t* p11 = p10 + 4U;

      const int r00 = p00[r_idx], g00 = p00[g_idx], b00 = p00[b_idx];
      const int r01 = p01[r_idx], g01 = p01[g_idx], b01 = p01[b_idx];
      const int r10 = p10[r_idx], g10 = p10[g_idx], b10 = p10[b_idx];
      const int r11 = p11[r_idx], g11 = p11[g_idx], b11 = p11[b_idx];

      y0[x] = clamp_u8(((c.yr * r00 + c.yg * g00 + c.yb * b00 + 128) >> 8) + c.y_offset);
      y0[x + 1] = clamp_u8(((c.yr * r01 + c.yg * g01 + c.yb * b01 + 128) >> 8) + c.y_offset);
      y1[x] = clamp_u8(((c.yr * r10 + c.yg * g10 + c.yb * b10 + 128) >> 8) + c.y_offset);
      y1[x + 1] = clamp_u8(((c.yr * r11 + c.yg * g11 + c.yb * b11 + 128) >> 8) + c.y_offset);

      const int r_avg = (r00 + r01 + r10 + r11 + 2) >> 2;
      const int g_avg = (g00 + g01 + g10 + g11 + 2) >> 2;
      const int b_avg = (b00 + b01 + b10 + b11 + 2) >> 2;

      uv_row[x] = clamp_u8(((c.ur * r_avg + c.ug * g_avg + c.ub * b_avg + 128) >> 8) + 128);
      uv_row[x + 1] = clamp_u8(((c.vr * r_avg + c.vg * g_avg + c.vb * b_avg + 128) >> 8) + 128);
    }
  }
}

void convert_rgb32_to_p010(const std::uint8_t* src, std::uint32_t width, std::uint32_t height,
                           bool is_rgba, const hal::ColorInfo& color, std::uint8_t* y_plane,
                           std::size_t y_stride, std::uint8_t* uv_plane,
                           std::size_t uv_stride) noexcept {
  const RgbToYuvCoeffs c = select_coeffs(color);
  const int r_idx = is_rgba ? 0 : 2;
  const int g_idx = 1;
  const int b_idx = is_rgba ? 2 : 0;
  const std::size_t src_stride = static_cast<std::size_t>(width) * 4U;

  for (std::uint32_t y = 0; y < height; y += 2) {
    const std::uint8_t* src0 = src + static_cast<std::size_t>(y) * src_stride;
    const std::uint8_t* src1 = src0 + src_stride;
    auto* y0 = reinterpret_cast<std::uint16_t*>(y_plane + static_cast<std::size_t>(y) * y_stride);
    auto* y1 = reinterpret_cast<std::uint16_t*>(y_plane +
                                                static_cast<std::size_t>(y + 1U) * y_stride);
    auto* uv_row =
        reinterpret_cast<std::uint16_t*>(uv_plane + static_cast<std::size_t>(y / 2U) * uv_stride);

    for (std::uint32_t x = 0; x < width; x += 2) {
      const std::uint8_t* p00 = src0 + static_cast<std::size_t>(x) * 4U;
      const std::uint8_t* p01 = p00 + 4U;
      const std::uint8_t* p10 = src1 + static_cast<std::size_t>(x) * 4U;
      const std::uint8_t* p11 = p10 + 4U;

      const int r00 = p00[r_idx], g00 = p00[g_idx], b00 = p00[b_idx];
      const int r01 = p01[r_idx], g01 = p01[g_idx], b01 = p01[b_idx];
      const int r10 = p10[r_idx], g10 = p10[g_idx], b10 = p10[b_idx];
      const int r11 = p11[r_idx], g11 = p11[g_idx], b11 = p11[b_idx];

      y0[x] = static_cast<std::uint16_t>(
          clamp_u8(((c.yr * r00 + c.yg * g00 + c.yb * b00 + 128) >> 8) + c.y_offset) << 8);
      y0[x + 1] = static_cast<std::uint16_t>(
          clamp_u8(((c.yr * r01 + c.yg * g01 + c.yb * b01 + 128) >> 8) + c.y_offset) << 8);
      y1[x] = static_cast<std::uint16_t>(
          clamp_u8(((c.yr * r10 + c.yg * g10 + c.yb * b10 + 128) >> 8) + c.y_offset) << 8);
      y1[x + 1] = static_cast<std::uint16_t>(
          clamp_u8(((c.yr * r11 + c.yg * g11 + c.yb * b11 + 128) >> 8) + c.y_offset) << 8);

      const int r_avg = (r00 + r01 + r10 + r11 + 2) >> 2;
      const int g_avg = (g00 + g01 + g10 + g11 + 2) >> 2;
      const int b_avg = (b00 + b01 + b10 + b11 + 2) >> 2;

      uv_row[x] = static_cast<std::uint16_t>(
          clamp_u8(((c.ur * r_avg + c.ug * g_avg + c.ub * b_avg + 128) >> 8) + 128) << 8);
      uv_row[x + 1] = static_cast<std::uint16_t>(
          clamp_u8(((c.vr * r_avg + c.vg * g_avg + c.vb * b_avg + 128) >> 8) + 128) << 8);
    }
  }
}

void convert_rgb32_to_p210(const std::uint8_t* src, std::uint32_t width, std::uint32_t height,
                           bool is_rgba, const hal::ColorInfo& color, std::uint8_t* y_plane,
                           std::size_t y_stride, std::uint8_t* uv_plane,
                           std::size_t uv_stride) noexcept {
  const RgbToYuvCoeffs c = select_coeffs(color);
  const int r_idx = is_rgba ? 0 : 2;
  const int g_idx = 1;
  const int b_idx = is_rgba ? 2 : 0;
  const std::size_t src_stride = static_cast<std::size_t>(width) * 4U;

  for (std::uint32_t y = 0; y < height; ++y) {
    const std::uint8_t* srow = src + static_cast<std::size_t>(y) * src_stride;
    auto* y_dst = reinterpret_cast<std::uint16_t*>(y_plane + static_cast<std::size_t>(y) * y_stride);
    auto* uv_dst =
        reinterpret_cast<std::uint16_t*>(uv_plane + static_cast<std::size_t>(y) * uv_stride);

    for (std::uint32_t x = 0; x < width; x += 2) {
      const std::uint8_t* p0 = srow + static_cast<std::size_t>(x) * 4U;
      const std::uint8_t* p1 = p0 + 4U;

      const int r0 = p0[r_idx], g0 = p0[g_idx], b0 = p0[b_idx];
      const int r1 = p1[r_idx], g1 = p1[g_idx], b1 = p1[b_idx];

      y_dst[x] = static_cast<std::uint16_t>(
          clamp_u8(((c.yr * r0 + c.yg * g0 + c.yb * b0 + 128) >> 8) + c.y_offset) << 8);
      y_dst[x + 1] = static_cast<std::uint16_t>(
          clamp_u8(((c.yr * r1 + c.yg * g1 + c.yb * b1 + 128) >> 8) + c.y_offset) << 8);

      const int r_avg = (r0 + r1 + 1) >> 1;
      const int g_avg = (g0 + g1 + 1) >> 1;
      const int b_avg = (b0 + b1 + 1) >> 1;

      uv_dst[x] = static_cast<std::uint16_t>(
          clamp_u8(((c.ur * r_avg + c.ug * g_avg + c.ub * b_avg + 128) >> 8) + 128) << 8);
      uv_dst[x + 1] = static_cast<std::uint16_t>(
          clamp_u8(((c.vr * r_avg + c.vg * g_avg + c.vb * b_avg + 128) >> 8) + 128) << 8);
    }
  }
}

CMVideoCodecType to_cm_codec_type(hal::VideoCodec codec, hal::VideoProfile profile) noexcept {
  switch (codec) {
    case hal::VideoCodec::h264:
      return kCMVideoCodecType_H264;
    case hal::VideoCodec::hevc:
      return kCMVideoCodecType_HEVC;
    case hal::VideoCodec::av1:
      return kAv1CodecType;
    case hal::VideoCodec::prores:
      return prores_cm_codec_type(profile);
    case hal::VideoCodec::vp9:
      return 0;
  }
  return kCMVideoCodecType_H264;
}

float preset_to_vt_quality(hal::VideoQualityPreset preset) noexcept {
  switch (preset) {
    case hal::VideoQualityPreset::low:
      return 0.35F;
    case hal::VideoQualityPreset::standard:
      return 0.55F;
    case hal::VideoQualityPreset::high:
      return 0.72F;
    case hal::VideoQualityPreset::ultra:
      return 0.88F;
  }
  return 0.72F;
}

std::uint64_t estimate_auto_bitrate(const hal::VideoEncoderConfig& config) noexcept {
  double bpp = 0.16;
  switch (config.quality_preset) {
    case hal::VideoQualityPreset::low:
      bpp = 0.05;
      break;
    case hal::VideoQualityPreset::standard:
      bpp = 0.10;
      break;
    case hal::VideoQualityPreset::high:
      bpp = 0.18;
      break;
    case hal::VideoQualityPreset::ultra:
      bpp = 0.32;
      break;
  }
  if (config.codec == hal::VideoCodec::hevc) {
    bpp *= 0.65;
  } else if (config.codec == hal::VideoCodec::av1) {
    bpp *= 0.55;
  }
  const double fps =
      static_cast<double>(config.fps_numerator) / static_cast<double>(config.fps_denominator);
  const double pixels_per_sec =
      static_cast<double>(config.width) * static_cast<double>(config.height) * fps;
  return std::max<std::uint64_t>(200'000ULL, static_cast<std::uint64_t>(pixels_per_sec * bpp));
}

CFStringRef vt_profile_level(hal::VideoCodec codec, hal::VideoProfile profile,
                             bool is_10bit) noexcept {
  if (codec == hal::VideoCodec::h264) {
    switch (profile) {
      case hal::VideoProfile::h264_baseline:
        return kVTProfileLevel_H264_Baseline_AutoLevel;
      case hal::VideoProfile::h264_main:
        return kVTProfileLevel_H264_Main_AutoLevel;
      case hal::VideoProfile::h264_high:
      case hal::VideoProfile::auto_select:
        return kVTProfileLevel_H264_High_AutoLevel;
      default:
        return nullptr;
    }
  }
  if (codec == hal::VideoCodec::hevc) {
    if (is_10bit || profile == hal::VideoProfile::hevc_main10) {
      return kVTProfileLevel_HEVC_Main10_AutoLevel;
    }
    return kVTProfileLevel_HEVC_Main_AutoLevel;
  }
  return nullptr;
}

CFStringRef cv_color_primaries(hal::ColorPrimaries primaries) noexcept {
  switch (primaries) {
    case hal::ColorPrimaries::bt709:
      return kCVImageBufferColorPrimaries_ITU_R_709_2;
    case hal::ColorPrimaries::bt601:
      return kCVImageBufferColorPrimaries_SMPTE_C;
    case hal::ColorPrimaries::display_p3:
      return kCVImageBufferColorPrimaries_P3_D65;
    case hal::ColorPrimaries::bt2020:
      return kCVImageBufferColorPrimaries_ITU_R_2020;
    case hal::ColorPrimaries::unspecified:
      return kCVImageBufferColorPrimaries_ITU_R_709_2;
  }
  return kCVImageBufferColorPrimaries_ITU_R_709_2;
}

CFStringRef cv_transfer_function(hal::TransferFunction transfer) noexcept {
  switch (transfer) {
    case hal::TransferFunction::sdr:
      return kCVImageBufferTransferFunction_ITU_R_709_2;
    case hal::TransferFunction::srgb:
      return kCVImageBufferTransferFunction_sRGB;
    case hal::TransferFunction::linear:
      return kCVImageBufferTransferFunction_Linear;
    case hal::TransferFunction::pq:
      return kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ;
    case hal::TransferFunction::hlg:
      return kCVImageBufferTransferFunction_ITU_R_2100_HLG;
    case hal::TransferFunction::unspecified:
      return kCVImageBufferTransferFunction_ITU_R_709_2;
  }
  return kCVImageBufferTransferFunction_ITU_R_709_2;
}

CFStringRef cv_ycbcr_matrix(hal::MatrixCoefficients matrix) noexcept {
  switch (matrix) {
    case hal::MatrixCoefficients::bt709:
      return kCVImageBufferYCbCrMatrix_ITU_R_709_2;
    case hal::MatrixCoefficients::bt601:
      return kCVImageBufferYCbCrMatrix_ITU_R_601_4;
    case hal::MatrixCoefficients::bt2020_ncl:
    case hal::MatrixCoefficients::smpte2085:
      return kCVImageBufferYCbCrMatrix_ITU_R_2020;
    case hal::MatrixCoefficients::identity:
    case hal::MatrixCoefficients::unspecified:
      return kCVImageBufferYCbCrMatrix_ITU_R_709_2;
  }
  return kCVImageBufferYCbCrMatrix_ITU_R_709_2;
}

bool set_cf_int32(VTCompressionSessionRef session, CFStringRef key, std::int32_t value) {
  CFNumberRef num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &value);
  if (num == nullptr) {
    return false;
  }
  const OSStatus st = VTSessionSetProperty(session, key, num);
  CFRelease(num);
  return st == noErr;
}

bool set_cf_int64(VTCompressionSessionRef session, CFStringRef key, std::int64_t value) {
  CFNumberRef num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &value);
  if (num == nullptr) {
    return false;
  }
  const OSStatus st = VTSessionSetProperty(session, key, num);
  CFRelease(num);
  return st == noErr;
}

bool set_cf_float(VTCompressionSessionRef session, CFStringRef key, float value) {
  CFNumberRef num = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat32Type, &value);
  if (num == nullptr) {
    return false;
  }
  const OSStatus st = VTSessionSetProperty(session, key, num);
  CFRelease(num);
  return st == noErr;
}

void set_cf_double_rate_limits(VTCompressionSessionRef session, std::uint64_t max_bps) {
  const std::int64_t bytes_per_sec = std::max<std::int64_t>(1, static_cast<std::int64_t>(max_bps / 8U));
  const double one_sec = 1.0;
  CFNumberRef n_bytes = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &bytes_per_sec);
  CFNumberRef n_secs = CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &one_sec);
  if (n_bytes != nullptr && n_secs != nullptr) {
    const void* values[2] = {n_bytes, n_secs};
    CFArrayRef limits = CFArrayCreate(kCFAllocatorDefault, values, 2, &kCFTypeArrayCallBacks);
    if (limits != nullptr) {
      (void)VTSessionSetProperty(session, kVTCompressionPropertyKey_DataRateLimits, limits);
      CFRelease(limits);
    }
  }
  if (n_bytes != nullptr) {
    CFRelease(n_bytes);
  }
  if (n_secs != nullptr) {
    CFRelease(n_secs);
  }
}

void append_annexb_nalu(std::vector<std::uint8_t>& out, const std::uint8_t* data,
                        std::size_t size) {
  if (data == nullptr || size == 0) {
    return;
  }
  out.push_back(0x00);
  out.push_back(0x00);
  out.push_back(0x00);
  out.push_back(0x01);
  out.insert(out.end(), data, data + size);
}

bool extract_format_parameter_sets(CMFormatDescriptionRef fmt, hal::VideoCodec codec,
                                   std::vector<std::vector<std::uint8_t>>& out_sets,
                                   std::vector<std::uint8_t>& out_raw_extradata,
                                   int& out_nal_length_size) {
  out_sets.clear();
  out_raw_extradata.clear();
  out_nal_length_size = 4;
  if (fmt == nullptr) {
    return false;
  }

  if (codec == hal::VideoCodec::h264) {
    std::size_t count = 0;
    int nal_len = 4;
    if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, 0, nullptr, nullptr, &count,
                                                           &nal_len) != noErr ||
        count == 0) {
      return false;
    }
    out_nal_length_size = nal_len;
    for (std::size_t i = 0; i < count; ++i) {
      const std::uint8_t* ptr = nullptr;
      std::size_t len = 0;
      if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, i, &ptr, &len, nullptr,
                                                             nullptr) == noErr &&
          ptr != nullptr && len > 0) {
        out_sets.emplace_back(ptr, ptr + len);
      }
    }
    return !out_sets.empty();
  }

  if (codec == hal::VideoCodec::hevc) {
    std::size_t count = 0;
    int nal_len = 4;
    if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, 0, nullptr, nullptr, &count,
                                                           &nal_len) != noErr ||
        count == 0) {
      return false;
    }
    out_nal_length_size = nal_len;
    for (std::size_t i = 0; i < count; ++i) {
      const std::uint8_t* ptr = nullptr;
      std::size_t len = 0;
      if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, i, &ptr, &len, nullptr,
                                                             nullptr) == noErr &&
          ptr != nullptr && len > 0) {
        out_sets.emplace_back(ptr, ptr + len);
      }
    }
    return !out_sets.empty();
  }

  if (codec == hal::VideoCodec::av1) {
    CFDictionaryRef exts = CMFormatDescriptionGetExtensions(fmt);
    if (exts != nullptr) {
      CFDictionaryRef atoms = static_cast<CFDictionaryRef>(
          CFDictionaryGetValue(exts, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms));
      if (atoms != nullptr) {
        CFDataRef av1c = static_cast<CFDataRef>(CFDictionaryGetValue(atoms, CFSTR("av1C")));
        if (av1c != nullptr && CFDataGetLength(av1c) > 0) {
          const auto* bytes = CFDataGetBytePtr(av1c);
          const auto len = static_cast<std::size_t>(CFDataGetLength(av1c));
          out_raw_extradata.assign(bytes, bytes + len);
        }
      }
    }
    return true;
  }

  if (codec == hal::VideoCodec::prores) {
    return true;
  }

  return false;
}

bool convert_length_prefixed_to_annexb(const std::uint8_t* src, std::size_t size,
                                       int nal_length_size, std::vector<std::uint8_t>& out) {
  if (nal_length_size != 1 && nal_length_size != 2 && nal_length_size != 4) {
    return false;
  }
  std::size_t pos = 0;
  while (pos < size) {
    if (size - pos < static_cast<std::size_t>(nal_length_size)) {
      return false;
    }
    std::size_t nal_len = 0;
    for (int i = 0; i < nal_length_size; ++i) {
      nal_len = (nal_len << 8U) | src[pos + static_cast<std::size_t>(i)];
    }
    pos += static_cast<std::size_t>(nal_length_size);
    if (nal_len == 0 || nal_len > size - pos) {
      return false;
    }
    append_annexb_nalu(out, src + pos, nal_len);
    pos += nal_len;
  }
  return pos == size;
}

std::int64_t ticks_to_ns(std::int64_t ticks, std::uint32_t timescale) noexcept {
  if (timescale == 0) {
    return 0;
  }
  const std::int64_t den = static_cast<std::int64_t>(timescale);
  const std::int64_t whole = ticks / den;
  const std::int64_t rem = ticks % den;
  return whole * kNanosecondsPerSecond + (rem * kNanosecondsPerSecond) / den;
}

}  // namespace

class VideoToolboxVideoEncoder::Impl {
 public:
  explicit Impl(VideoToolboxEncoderOptions options) : options_(options) {}
  ~Impl() { close(); }

  hal::VideoEncoderCapabilities query_capabilities() const noexcept {
    return hal::VideoEncoderCapabilities{
        .codec = hal::VideoCodec::h264,
        .max_width = kMaxVtWidth,
        .max_height = kMaxVtHeight,
        .max_session_count = kMaxVtSessions,
        .supports_hdr = true,
    };
  }

  core::Status configure(const hal::VideoEncoderConfig& config) {
    if (config.width < 2 || config.height < 2 || (config.width & 1U) != 0U ||
        (config.height & 1U) != 0U || config.fps_numerator == 0 || config.fps_denominator == 0) {
      return core::ErrorCode::invalid_argument;
    }
    if (config.width > kMaxVtWidth || config.height > kMaxVtHeight) {
      return core::ErrorCode::unsupported_format;
    }
    if (config.codec == hal::VideoCodec::vp9) {
      // Apple VideoToolbox 无 VP9 编码器，交由上层回落 libvpx-vp9。
      return core::ErrorCode::unsupported_format;
    }
    if (config.input_color.bit_depth == hal::BitDepth::bit12) {
      return core::ErrorCode::unsupported_format;
    }
    const bool is_prores = (config.codec == hal::VideoCodec::prores);
    const bool is_10bit = is_prores || (config.input_color.bit_depth == hal::BitDepth::bit10 ||
                                        config.profile == hal::VideoProfile::hevc_main10);
    if (is_10bit && config.codec == hal::VideoCodec::h264) {
      return core::ErrorCode::unsupported_format;
    }

    close();

    hal::ColorInfo color = config.input_color;
    if (color.primaries == hal::ColorPrimaries::unspecified) {
      color.primaries = hal::ColorPrimaries::bt709;
    }
    if (color.transfer == hal::TransferFunction::unspecified) {
      color.transfer = hal::TransferFunction::sdr;
    }
    if (color.matrix == hal::MatrixCoefficients::identity ||
        color.matrix == hal::MatrixCoefficients::unspecified) {
      color.matrix = hal::MatrixCoefficients::bt709;
    }
    if (color.range == hal::ColorRange::unspecified) {
      color.range = hal::ColorRange::limited;
    }
    if (is_prores) {
      color.bit_depth = hal::BitDepth::bit10;
    } else if (color.bit_depth == hal::BitDepth::unknown) {
      color.bit_depth = is_10bit ? hal::BitDepth::bit10 : hal::BitDepth::bit8;
    }

    config_ = config;
    effective_color_ = color;
    is_prores_ = is_prores;
    is_10bit_ = is_10bit;
    time_base_ =
        hal::compute_export_video_time_base(config.fps_numerator, config.fps_denominator);

    // 1. 先建探测会话并编码一帧空白帧，完成硬件可用性验证与 SPS/PPS/VPS（或 av1C）预提取。
    if (const core::Status st = create_session(); !st.ok()) {
      close();
      return st;
    }

    {
      std::lock_guard<std::mutex> lock(mutex_);
      probing_ = true;
      probe_ok_ = false;
    }

    CVPixelBufferRef probe_pb = allocate_pixel_buffer();
    if (probe_pb == nullptr) {
      close();
      return core::ErrorCode::backend_creation_failed;
    }
    zero_pixel_buffer(probe_pb);
    const CMTime probe_pts = CMTimeMake(0, static_cast<CMTimeScale>(time_base_.timescale));
    const CMTime probe_dur =
        CMTimeMake(time_base_.ticks_per_frame, static_cast<CMTimeScale>(time_base_.timescale));
    VTEncodeInfoFlags flags = 0;
    const OSStatus enc_st =
        VTCompressionSessionEncodeFrame(session_, probe_pb, probe_pts, probe_dur, nullptr, nullptr,
                                        &flags);
    CVPixelBufferRelease(probe_pb);
    if (enc_st != noErr) {
      close();
      return core::ErrorCode::unsupported_format;
    }
    const OSStatus flush_st = VTCompressionSessionCompleteFrames(session_, kCMTimeInvalid);
    if (flush_st != noErr) {
      close();
      return core::ErrorCode::unsupported_format;
    }

    bool probe_ok = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      probing_ = false;
      probe_ok = probe_ok_;
      packets_.clear();
      callback_error_ = {};
    }
    if (!probe_ok) {
      close();
      return core::ErrorCode::unsupported_format;
    }

    // 2. 重建干净的正式编码会话，确保帧 0 的 GOP / 时间戳 / 码控状态完全干净。
    destroy_session();
    if (const core::Status st = create_session(); !st.ok()) {
      close();
      return st;
    }

    switch (config_.codec) {
      case hal::VideoCodec::h264:
        backend_name_ = "apple-videotoolbox-h264";
        break;
      case hal::VideoCodec::hevc:
        backend_name_ = "apple-videotoolbox-hevc";
        break;
      case hal::VideoCodec::av1:
        backend_name_ = "apple-videotoolbox-av1";
        break;
      case hal::VideoCodec::prores:
        backend_name_ = "apple-videotoolbox-prores";
        break;
      case hal::VideoCodec::vp9:
        break;
    }
    flushed_ = false;
    configured_ = true;
    return {};
  }

  core::Status submit_frame(const core::FrameRef& frame, std::chrono::nanoseconds pts) {
    if (!configured_ || session_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    const std::int64_t ticks = static_cast<std::int64_t>(
        std::llround(static_cast<double>(pts.count()) * static_cast<double>(time_base_.timescale) /
                     static_cast<double>(kNanosecondsPerSecond)));
    return submit_frame_internal(frame, ticks);
  }

  core::Status submit_frame_ticks(const core::FrameRef& frame, std::int64_t pts_ticks,
                                  std::uint32_t time_base_num, std::uint32_t time_base_den) {
    if (!configured_ || session_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    if (time_base_num == 0 || time_base_den == 0) {
      return core::ErrorCode::invalid_argument;
    }
    const std::int64_t scaled =
        (time_base_num == 1U && time_base_den == time_base_.timescale)
            ? pts_ticks
            : static_cast<std::int64_t>(std::llround(
                  static_cast<double>(pts_ticks) * static_cast<double>(time_base_num) *
                  static_cast<double>(time_base_.timescale) / static_cast<double>(time_base_den)));
    return submit_frame_internal(frame, scaled);
  }

  core::Expected<hal::EncodedPacket> retrieve_packet_sync() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    if (!callback_error_.ok()) {
      return callback_error_.error();
    }
    if (!packets_.empty()) {
      hal::EncodedPacket pkt = std::move(packets_.front());
      packets_.pop_front();
      return pkt;
    }
    return flushed_ ? core::ErrorCode::container_eof : core::ErrorCode::not_ready;
  }

  core::Status flush() {
    if (!configured_ || session_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    if (flushed_) {
      return {};
    }
    const OSStatus st = VTCompressionSessionCompleteFrames(session_, kCMTimeInvalid);
    flushed_ = true;
    if (st != noErr) {
      return core::ErrorCode::encode_failed;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    return callback_error_;
  }

  std::chrono::nanoseconds latency() const noexcept {
    if (!configured_ || config_.fps_numerator == 0) {
      return std::chrono::nanoseconds::zero();
    }
    const std::int64_t frame_ns =
        kNanosecondsPerSecond * static_cast<std::int64_t>(config_.fps_denominator) /
        static_cast<std::int64_t>(config_.fps_numerator);
    const std::int64_t delay_frames = allow_reordering_ ? 4 : 1;
    return std::chrono::nanoseconds{frame_ns * delay_frames};
  }

  hal::VideoStreamParams stream_params() const {
    hal::VideoStreamParams params;
    if (!configured_) {
      return params;
    }
    params.codec = config_.codec;
    params.profile = config_.profile;
    params.width = config_.width;
    params.height = config_.height;
    params.frame_duration = std::chrono::nanoseconds{
        kNanosecondsPerSecond * static_cast<std::int64_t>(time_base_.fps_den) /
        static_cast<std::int64_t>(time_base_.fps_num)};
    params.fps_numerator = time_base_.fps_num;
    params.fps_denominator = time_base_.fps_den;
    params.time_base_num = 1U;
    params.time_base_den = time_base_.timescale;
    params.color = effective_color_;
    params.hdr_metadata = config_.hdr_metadata;

    std::lock_guard<std::mutex> lock(mutex_);
    params.parameter_sets.reserve(parameter_sets_.size());
    for (const auto& set : parameter_sets_) {
      params.parameter_sets.emplace_back(set.data(), set.size());
    }
    params.extradata = raw_extradata_;
    return params;
  }

  std::string_view backend_name() const noexcept { return backend_name_; }
  bool using_hardware_encoder() const noexcept { return using_hardware_; }

 private:
  OSType pixel_buffer_format() const noexcept {
    const bool full = (effective_color_.range == hal::ColorRange::full);
    if (is_prores_) {
      return full ? kCVPixelFormatType_422YpCbCr10BiPlanarFullRange
                  : kCVPixelFormatType_422YpCbCr10BiPlanarVideoRange;
    }
    if (is_10bit_) {
      return full ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
                  : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
    }
    return full ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
  }

  core::Status create_session() {
    CFMutableDictionaryRef encoder_spec = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (encoder_spec == nullptr) {
      return core::ErrorCode::backend_creation_failed;
    }
#if !TARGET_OS_IPHONE
    CFDictionarySetValue(encoder_spec,
                         kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder,
                         kCFBooleanTrue);
    if (options_.require_hardware || config_.codec == hal::VideoCodec::av1) {
      CFDictionarySetValue(encoder_spec,
                           kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder,
                           kCFBooleanTrue);
    }
#endif

    CFMutableDictionaryRef src_attrs = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (src_attrs == nullptr) {
      CFRelease(encoder_spec);
      return core::ErrorCode::backend_creation_failed;
    }
    const OSType pix_fmt = pixel_buffer_format();
    CFNumberRef pix_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &pix_fmt);
    if (pix_num != nullptr) {
      CFDictionarySetValue(src_attrs, kCVPixelBufferPixelFormatTypeKey, pix_num);
      CFRelease(pix_num);
    }

    VTCompressionSessionRef session = nullptr;
    const OSStatus created = VTCompressionSessionCreate(
        kCFAllocatorDefault, static_cast<std::int32_t>(config_.width),
        static_cast<std::int32_t>(config_.height),
        to_cm_codec_type(config_.codec, config_.profile), encoder_spec,
        src_attrs, kCFAllocatorDefault, &Impl::output_callback, this, &session);
    CFRelease(encoder_spec);
    CFRelease(src_attrs);
    if (created != noErr || session == nullptr) {
      return core::ErrorCode::unsupported_format;
    }
    session_ = session;

    (void)VTSessionSetProperty(session_, kVTCompressionPropertyKey_RealTime, kCFBooleanFalse);

    const double fps = static_cast<double>(config_.fps_numerator) /
                       static_cast<double>(config_.fps_denominator);
    (void)set_cf_float(session_, kVTCompressionPropertyKey_ExpectedFrameRate,
                       static_cast<float>(fps));

    const bool all_intra = (config_.keyframe_interval.count() == 0) || is_prores_;
    if (all_intra) {
      (void)set_cf_int32(session_, kVTCompressionPropertyKey_MaxKeyFrameInterval, 1);
      allow_reordering_ = false;
    } else {
      const auto gop = static_cast<std::int32_t>(std::max<long long>(
          1, std::llround(static_cast<double>(config_.keyframe_interval.count()) * fps / 1000.0)));
      (void)set_cf_int32(session_, kVTCompressionPropertyKey_MaxKeyFrameInterval, gop);
      // Apple Silicon VideoToolbox H.264 在开启 AllowFrameReordering 时会输出 2 级 B-pyramid
      // （I0,P4,B2,B1,B3）但 SPS VUI 未声明 max_num_reorder_frames=2，会导致 FFmpeg 等标准解码器
      // 在首 GOP 误判重排深度并丢弃首帧 B1；因此 H.264 走低延迟 IPPP 保证跨播放器 100% 帧精确，
      // HEVC（SPS 强制携带 sps_max_num_reorder_pics）照常按配置启用 B 帧重排。
      allow_reordering_ = (config_.codec != hal::VideoCodec::h264) &&
                          (config_.max_b_frames != 0) &&
                          (config_.profile != hal::VideoProfile::h264_baseline);
    }
    (void)VTSessionSetProperty(session_, kVTCompressionPropertyKey_AllowFrameReordering,
                               allow_reordering_ ? kCFBooleanTrue : kCFBooleanFalse);
    if (config_.closed_gop) {
      (void)VTSessionSetProperty(session_, kVTCompressionPropertyKey_AllowOpenGOP, kCFBooleanFalse);
    }

    if (CFStringRef prof = vt_profile_level(config_.codec, config_.profile, is_10bit_);
        prof != nullptr) {
      (void)VTSessionSetProperty(session_, kVTCompressionPropertyKey_ProfileLevel, prof);
    }

    // 色彩元数据写入码流 VUI 与容器 colr。
    (void)VTSessionSetProperty(session_, kVTCompressionPropertyKey_ColorPrimaries,
                               cv_color_primaries(effective_color_.primaries));
    (void)VTSessionSetProperty(session_, kVTCompressionPropertyKey_TransferFunction,
                               cv_transfer_function(effective_color_.transfer));
    (void)VTSessionSetProperty(session_, kVTCompressionPropertyKey_YCbCrMatrix,
                               cv_ycbcr_matrix(effective_color_.matrix));

    // 码控模式映射（ProRes 码率由所选 profile 固定决定，不额外覆盖码控属性）。
    const hal::VideoRateControlMode mode =
        (config_.rate_control == hal::VideoRateControlMode::preset_auto && config_.bitrate > 0)
            ? hal::VideoRateControlMode::vbr
            : config_.rate_control;

    if (is_prores_) {
      // ProRes 按 FourCC (apco/apcs/apcn/apch) 自动定码率。
    } else if (mode == hal::VideoRateControlMode::preset_auto) {
      const float q = preset_to_vt_quality(config_.quality_preset);
      if (!set_cf_float(session_, kVTCompressionPropertyKey_Quality, q)) {
        (void)set_cf_int64(session_, kVTCompressionPropertyKey_AverageBitRate,
                           static_cast<std::int64_t>(estimate_auto_bitrate(config_)));
      }
    } else if (mode == hal::VideoRateControlMode::constant_quality) {
      const float q = std::clamp(config_.quality, 0.0F, 1.0F);
      if (!set_cf_float(session_, kVTCompressionPropertyKey_Quality, q)) {
        (void)set_cf_int64(session_, kVTCompressionPropertyKey_AverageBitRate,
                           static_cast<std::int64_t>(estimate_auto_bitrate(config_)));
      }
    } else if (mode == hal::VideoRateControlMode::vbr) {
      const std::uint64_t target =
          config_.bitrate > 0 ? config_.bitrate : estimate_auto_bitrate(config_);
      const std::uint64_t max_br =
          config_.max_bitrate > 0 ? std::max(config_.max_bitrate, target) : (target * 3U / 2U);
      (void)set_cf_int64(session_, kVTCompressionPropertyKey_AverageBitRate,
                         static_cast<std::int64_t>(target));
      set_cf_double_rate_limits(session_, max_br);
    } else if (mode == hal::VideoRateControlMode::cbr) {
      const std::uint64_t target =
          config_.bitrate > 0 ? config_.bitrate : estimate_auto_bitrate(config_);
      (void)set_cf_int64(session_, kVTCompressionPropertyKey_AverageBitRate,
                         static_cast<std::int64_t>(target));
      set_cf_double_rate_limits(session_, target);
    }

    const OSStatus prep = VTCompressionSessionPrepareToEncodeFrames(session_);
    if (prep != noErr) {
      return core::ErrorCode::unsupported_format;
    }

    using_hardware_ = false;
#if !TARGET_OS_IPHONE
    CFBooleanRef using_hw = nullptr;
    if (VTSessionCopyProperty(session_,
                              kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                              kCFAllocatorDefault, &using_hw) == noErr &&
        using_hw != nullptr) {
      using_hardware_ = CFBooleanGetValue(using_hw);
      CFRelease(using_hw);
    }
    if ((options_.require_hardware || config_.codec == hal::VideoCodec::av1) && !using_hardware_) {
      return core::ErrorCode::unsupported_format;
    }
#else
    using_hardware_ = true;
#endif
    return {};
  }

  CVPixelBufferRef allocate_pixel_buffer() const {
    CVPixelBufferRef pb = nullptr;
    if (session_ != nullptr) {
      CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(session_);
      if (pool != nullptr &&
          CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pb) == kCVReturnSuccess &&
          pb != nullptr) {
        return pb;
      }
    }
    if (CVPixelBufferCreate(kCFAllocatorDefault, config_.width, config_.height,
                            pixel_buffer_format(), nullptr, &pb) == kCVReturnSuccess) {
      return pb;
    }
    return nullptr;
  }

  void zero_pixel_buffer(CVPixelBufferRef pb) const noexcept {
    if (CVPixelBufferLockBaseAddress(pb, 0) != kCVReturnSuccess) {
      return;
    }
    const std::size_t planes = CVPixelBufferGetPlaneCount(pb);
    for (std::size_t p = 0; p < planes; ++p) {
      auto* base = static_cast<std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, p));
      const std::size_t bytes =
          CVPixelBufferGetBytesPerRowOfPlane(pb, p) * CVPixelBufferGetHeightOfPlane(pb, p);
      if (base != nullptr && bytes > 0) {
        std::memset(base, p == 0 ? 0x10 : 0x80, bytes);
      }
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
  }

  core::Status submit_frame_internal(const core::FrameRef& frame, std::int64_t pts_ticks) {
    if (!configured_ || session_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    if (flushed_) {
      return core::ErrorCode::invalid_argument;
    }
    if (!frame.valid()) {
      return core::ErrorCode::invalid_argument;
    }
    const auto* texture = frame.as<hal::GpuTexture>();
    if (texture == nullptr || texture->native_texture == nullptr) {
      return core::ErrorCode::invalid_argument;
    }
    if (texture->width != config_.width || texture->height != config_.height) {
      return core::ErrorCode::invalid_argument;
    }

    // Apple Metal -> IOSurface CVPixelBuffer -> VideoToolbox 零拷贝直通路径：
    // 直接将 GPU 计算着色器写入的 CVPixelBuffer 送入 VTCompressionSessionEncodeFrame，零 CPU memcpy。
    if (texture->kind == hal::TextureKind::platform_buffer) {
      const auto* box = static_cast<const CvPixelBufferBox*>(texture->native_texture);
      if (box == nullptr || box->pixel_buffer == nullptr) {
        return core::ErrorCode::invalid_argument;
      }
      CVPixelBufferRef ext_pb = box->pixel_buffer;
      if (CVPixelBufferGetWidth(ext_pb) != config_.width ||
          CVPixelBufferGetHeight(ext_pb) != config_.height) {
        return core::ErrorCode::invalid_argument;
      }
      const OSType got_fmt = CVPixelBufferGetPixelFormatType(ext_pb);
      const bool fmt_ok = [&]() noexcept {
        if (is_prores_) {
          return got_fmt == kCVPixelFormatType_422YpCbCr10BiPlanarVideoRange ||
                 got_fmt == kCVPixelFormatType_422YpCbCr10BiPlanarFullRange;
        }
        if (is_10bit_) {
          return got_fmt == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
                 got_fmt == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange;
        }
        return got_fmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
               got_fmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
      }();
      if (!fmt_ok) {
        return core::ErrorCode::unsupported_format;
      }

      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!callback_error_.ok()) {
          return callback_error_;
        }
        submitted_pts_.push_back(pts_ticks);
      }
      const CMTime pts = CMTimeMake(pts_ticks, static_cast<CMTimeScale>(time_base_.timescale));
      const CMTime duration =
          CMTimeMake(time_base_.ticks_per_frame, static_cast<CMTimeScale>(time_base_.timescale));
      VTEncodeInfoFlags info_flags = 0;
      const OSStatus st = VTCompressionSessionEncodeFrame(session_, ext_pb, pts, duration, nullptr,
                                                          nullptr, &info_flags);
      if (st != noErr) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!submitted_pts_.empty()) {
          submitted_pts_.pop_back();
        }
        return core::ErrorCode::encode_failed;
      }
      std::lock_guard<std::mutex> lock(mutex_);
      if (!callback_error_.ok()) {
        return callback_error_;
      }
      return {};
    }

    if (texture->kind != hal::TextureKind::cpu_buffer) {
      return core::ErrorCode::unsupported_format;
    }
    if (texture->format != hal::PixelFormat::bgra8 && texture->format != hal::PixelFormat::rgba8 &&
        texture->format != hal::PixelFormat::nv12 && texture->format != hal::PixelFormat::p010) {
      return core::ErrorCode::unsupported_format;
    }

    CVPixelBufferRef pb = allocate_pixel_buffer();
    if (pb == nullptr) {
      return core::ErrorCode::encode_failed;
    }

    if (CVPixelBufferLockBaseAddress(pb, 0) != kCVReturnSuccess) {
      CVPixelBufferRelease(pb);
      return core::ErrorCode::encode_failed;
    }

    auto* y_dst = static_cast<std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
    auto* uv_dst = static_cast<std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
    const std::size_t y_stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    const std::size_t uv_stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    const auto* src_bytes = static_cast<const std::uint8_t*>(texture->native_texture);
    const std::uint32_t w = config_.width;
    const std::uint32_t h = config_.height;
    const std::uint32_t ch = (h + 1U) / 2U;

    if (is_prores_) {
      const std::uint32_t cw = (w + 1U) / 2U;
      if (texture->format == hal::PixelFormat::p010) {
        const std::size_t y_row_bytes = static_cast<std::size_t>(w) * 2U;
        const std::size_t uv_row_bytes = static_cast<std::size_t>(cw) * 4U;
        const std::uint8_t* uv_src = src_bytes + y_row_bytes * h;
        for (std::uint32_t y = 0; y < h; ++y) {
          std::memcpy(y_dst + static_cast<std::size_t>(y) * y_stride,
                      src_bytes + static_cast<std::size_t>(y) * y_row_bytes, y_row_bytes);
          std::memcpy(uv_dst + static_cast<std::size_t>(y) * uv_stride,
                      uv_src + static_cast<std::size_t>(y / 2U) * uv_row_bytes, uv_row_bytes);
        }
      } else if (texture->format == hal::PixelFormat::nv12) {
        const std::size_t uv_elems = static_cast<std::size_t>(cw) * 2U;
        const std::uint8_t* uv_src = src_bytes + static_cast<std::size_t>(w) * h;
        for (std::uint32_t y = 0; y < h; ++y) {
          auto* yrow =
              reinterpret_cast<std::uint16_t*>(y_dst + static_cast<std::size_t>(y) * y_stride);
          const std::uint8_t* srow = src_bytes + static_cast<std::size_t>(y) * w;
          for (std::uint32_t x = 0; x < w; ++x) {
            yrow[x] = static_cast<std::uint16_t>(srow[x]) << 8U;
          }
          auto* uvrow =
              reinterpret_cast<std::uint16_t*>(uv_dst + static_cast<std::size_t>(y) * uv_stride);
          const std::uint8_t* suv = uv_src + static_cast<std::size_t>(y / 2U) * uv_elems;
          for (std::size_t x = 0; x < uv_elems; ++x) {
            uvrow[x] = static_cast<std::uint16_t>(suv[x]) << 8U;
          }
        }
      } else {
        const bool is_rgba = (texture->format == hal::PixelFormat::rgba8);
        convert_rgb32_to_p210(src_bytes, w, h, is_rgba, effective_color_, y_dst, y_stride, uv_dst,
                              uv_stride);
      }
    } else if (!is_10bit_) {
      if (texture->format == hal::PixelFormat::nv12) {
        for (std::uint32_t y = 0; y < h; ++y) {
          std::memcpy(y_dst + static_cast<std::size_t>(y) * y_stride,
                      src_bytes + static_cast<std::size_t>(y) * w, w);
        }
        const std::size_t uv_row_bytes = static_cast<std::size_t>((w + 1U) / 2U) * 2U;
        const std::uint8_t* uv_src = src_bytes + static_cast<std::size_t>(w) * h;
        for (std::uint32_t cy = 0; cy < ch; ++cy) {
          std::memcpy(uv_dst + static_cast<std::size_t>(cy) * uv_stride,
                      uv_src + static_cast<std::size_t>(cy) * uv_row_bytes, uv_row_bytes);
        }
      } else if (texture->format == hal::PixelFormat::p010) {
        const auto* y16_src = reinterpret_cast<const std::uint16_t*>(src_bytes);
        for (std::uint32_t y = 0; y < h; ++y) {
          std::uint8_t* row = y_dst + static_cast<std::size_t>(y) * y_stride;
          const std::uint16_t* srow = y16_src + static_cast<std::size_t>(y) * w;
          for (std::uint32_t x = 0; x < w; ++x) {
            row[x] = static_cast<std::uint8_t>(srow[x] >> 8U);
          }
        }
        const std::size_t uv_elems = static_cast<std::size_t>((w + 1U) / 2U) * 2U;
        const auto* uv16_src = y16_src + static_cast<std::size_t>(w) * h;
        for (std::uint32_t cy = 0; cy < ch; ++cy) {
          std::uint8_t* row = uv_dst + static_cast<std::size_t>(cy) * uv_stride;
          const std::uint16_t* srow = uv16_src + static_cast<std::size_t>(cy) * uv_elems;
          for (std::size_t x = 0; x < uv_elems; ++x) {
            row[x] = static_cast<std::uint8_t>(srow[x] >> 8U);
          }
        }
      } else {
        const bool is_rgba = (texture->format == hal::PixelFormat::rgba8);
        convert_rgb32_to_nv12(src_bytes, w, h, is_rgba, effective_color_, y_dst, y_stride, uv_dst,
                              uv_stride);
      }
    } else {
      if (texture->format == hal::PixelFormat::p010) {
        const std::size_t y_row_bytes = static_cast<std::size_t>(w) * 2U;
        for (std::uint32_t y = 0; y < h; ++y) {
          std::memcpy(y_dst + static_cast<std::size_t>(y) * y_stride,
                      src_bytes + static_cast<std::size_t>(y) * y_row_bytes, y_row_bytes);
        }
        const std::size_t uv_row_bytes = static_cast<std::size_t>((w + 1U) / 2U) * 4U;
        const std::uint8_t* uv_src = src_bytes + y_row_bytes * h;
        for (std::uint32_t cy = 0; cy < ch; ++cy) {
          std::memcpy(uv_dst + static_cast<std::size_t>(cy) * uv_stride,
                      uv_src + static_cast<std::size_t>(cy) * uv_row_bytes, uv_row_bytes);
        }
      } else if (texture->format == hal::PixelFormat::nv12) {
        for (std::uint32_t y = 0; y < h; ++y) {
          auto* row = reinterpret_cast<std::uint16_t*>(y_dst + static_cast<std::size_t>(y) * y_stride);
          const std::uint8_t* srow = src_bytes + static_cast<std::size_t>(y) * w;
          for (std::uint32_t x = 0; x < w; ++x) {
            row[x] = static_cast<std::uint16_t>(srow[x]) << 8U;
          }
        }
        const std::size_t uv_elems = static_cast<std::size_t>((w + 1U) / 2U) * 2U;
        const std::uint8_t* uv_src = src_bytes + static_cast<std::size_t>(w) * h;
        for (std::uint32_t cy = 0; cy < ch; ++cy) {
          auto* row =
              reinterpret_cast<std::uint16_t*>(uv_dst + static_cast<std::size_t>(cy) * uv_stride);
          const std::uint8_t* srow = uv_src + static_cast<std::size_t>(cy) * uv_elems;
          for (std::size_t x = 0; x < uv_elems; ++x) {
            row[x] = static_cast<std::uint16_t>(srow[x]) << 8U;
          }
        }
      } else {
        const bool is_rgba = (texture->format == hal::PixelFormat::rgba8);
        convert_rgb32_to_p010(src_bytes, w, h, is_rgba, effective_color_, y_dst, y_stride, uv_dst,
                              uv_stride);
      }
    }

    CVPixelBufferUnlockBaseAddress(pb, 0);

    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!callback_error_.ok()) {
        return callback_error_;
      }
      submitted_pts_.push_back(pts_ticks);
    }

    const CMTime pts = CMTimeMake(pts_ticks, static_cast<CMTimeScale>(time_base_.timescale));
    const CMTime duration =
        CMTimeMake(time_base_.ticks_per_frame, static_cast<CMTimeScale>(time_base_.timescale));
    VTEncodeInfoFlags info_flags = 0;
    const OSStatus st = VTCompressionSessionEncodeFrame(session_, pb, pts, duration, nullptr,
                                                        nullptr, &info_flags);
    CVPixelBufferRelease(pb);
    if (st != noErr) {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!submitted_pts_.empty()) {
        submitted_pts_.pop_back();
      }
      return core::ErrorCode::encode_failed;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (!callback_error_.ok()) {
      return callback_error_;
    }
    return {};
  }

  static void output_callback(void* output_callback_ref_con, void* /*source_frame_ref_con*/,
                              OSStatus status, VTEncodeInfoFlags info_flags,
                              CMSampleBufferRef sample_buffer) {
    auto* self = static_cast<Impl*>(output_callback_ref_con);
    if (self == nullptr) {
      return;
    }
    self->on_encoded_sample(status, info_flags, sample_buffer);
  }

  void on_encoded_sample(OSStatus status, VTEncodeInfoFlags info_flags,
                         CMSampleBufferRef sample_buffer) {
    if (status != noErr || sample_buffer == nullptr) {
      std::lock_guard<std::mutex> lock(mutex_);
      if (callback_error_.ok()) {
        callback_error_ = core::ErrorCode::encode_failed;
      }
      return;
    }
    if ((info_flags & kVTEncodeInfo_FrameDropped) != 0) {
      return;
    }

    CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sample_buffer);
    std::vector<std::vector<std::uint8_t>> param_sets;
    std::vector<std::uint8_t> raw_extradata;
    int nal_length_size = 4;
    const bool has_fmt = extract_format_parameter_sets(fmt, config_.codec, param_sets,
                                                       raw_extradata, nal_length_size);

    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (probing_) {
        if (has_fmt) {
          parameter_sets_ = std::move(param_sets);
          raw_extradata_ = std::move(raw_extradata);
          nal_length_size_ = nal_length_size;
          probe_ok_ = true;
        }
        return;
      }
      if (has_fmt && parameter_sets_.empty() && raw_extradata_.empty()) {
        parameter_sets_ = param_sets;
        raw_extradata_ = raw_extradata;
        nal_length_size_ = nal_length_size;
      }
    }

    bool is_key = true;
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample_buffer, false);
    if (attachments != nullptr && CFArrayGetCount(attachments) > 0) {
      auto* dict = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(attachments, 0));
      if (dict != nullptr) {
        const void* not_sync = CFDictionaryGetValue(dict, kCMSampleAttachmentKey_NotSync);
        if (not_sync != nullptr && CFBooleanGetValue(static_cast<CFBooleanRef>(not_sync))) {
          is_key = false;
        }
      }
    }

    CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample_buffer);
    if (block == nullptr) {
      return;
    }
    const std::size_t total_len = CMBlockBufferGetDataLength(block);
    if (total_len == 0) {
      return;
    }

    std::vector<std::uint8_t> raw_bytes(total_len);
    if (CMBlockBufferCopyDataBytes(block, 0, total_len, raw_bytes.data()) != kCMBlockBufferNoErr) {
      std::lock_guard<std::mutex> lock(mutex_);
      if (callback_error_.ok()) {
        callback_error_ = core::ErrorCode::encode_failed;
      }
      return;
    }

    auto out_buf = std::make_shared<std::vector<std::uint8_t>>();
    hal::BitstreamFormat bs_format = hal::BitstreamFormat::annexb;
    const bool is_nalu =
        (config_.codec == hal::VideoCodec::h264 || config_.codec == hal::VideoCodec::hevc);
    if (!is_nalu) {
      *out_buf = std::move(raw_bytes);
      bs_format = hal::BitstreamFormat::raw_packet;
    } else {
      out_buf->reserve(total_len + 128U);
      if (is_key) {
        for (const auto& set : param_sets) {
          append_annexb_nalu(*out_buf, set.data(), set.size());
        }
      }
      if (!convert_length_prefixed_to_annexb(raw_bytes.data(), raw_bytes.size(), nal_length_size,
                                             *out_buf)) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (callback_error_.ok()) {
          callback_error_ = core::ErrorCode::encode_failed;
        }
        return;
      }
      bs_format = hal::BitstreamFormat::annexb;
    }

    const CMTime pts_cm = CMSampleBufferGetPresentationTimeStamp(sample_buffer);
    const CMTime dur_cm = CMSampleBufferGetDuration(sample_buffer);

    const std::int64_t pts_ticks =
        CMTIME_IS_VALID(pts_cm)
            ? CMTimeConvertScale(pts_cm, static_cast<CMTimeScale>(time_base_.timescale),
                                 kCMTimeRoundingMethod_Default)
                  .value
            : 0;
    const std::int64_t dur_ticks =
        (CMTIME_IS_VALID(dur_cm) && dur_cm.value > 0)
            ? CMTimeConvertScale(dur_cm, static_cast<CMTimeScale>(time_base_.timescale),
                                 kCMTimeRoundingMethod_Default)
                  .value
            : time_base_.ticks_per_frame;

    std::lock_guard<std::mutex> lock(mutex_);
    std::int64_t dts_ticks = pts_ticks;
    if (allow_reordering_ && !submitted_pts_.empty()) {
      // VideoToolbox 开启 B 帧重排时，部分帧（尤其首帧）的 CMSampleBuffer DTS 为 kCMTimeInvalid；
      // 按提交顺序队列统一平移 reorder_delay，保证等间隔严格递增 DTS 且恒满足 raw_pts >= raw_dts。
      const std::int64_t base_pts = submitted_pts_.front();
      submitted_pts_.pop_front();
      const std::int64_t reorder_frames = std::max<std::int64_t>(2, config_.max_b_frames);
      dts_ticks = base_pts - reorder_frames * time_base_.ticks_per_frame;
    } else if (!submitted_pts_.empty()) {
      submitted_pts_.pop_front();
    }
    if (has_last_dts_ && dts_ticks <= last_dts_ticks_) {
      dts_ticks = last_dts_ticks_ + 1;
    }
    has_last_dts_ = true;
    last_dts_ticks_ = dts_ticks;

    hal::EncodedPacket pkt;
    pkt.data = std::span<const std::uint8_t>(out_buf->data(), out_buf->size());
    pkt.owner = std::move(out_buf);
    pkt.raw_pts = pts_ticks;
    pkt.raw_dts = dts_ticks;
    pkt.raw_duration = dur_ticks > 0 ? dur_ticks : time_base_.ticks_per_frame;
    pkt.time_base_num = 1U;
    pkt.time_base_den = time_base_.timescale;
    pkt.pts = std::chrono::nanoseconds{ticks_to_ns(pts_ticks, time_base_.timescale)};
    pkt.dts = std::chrono::nanoseconds{ticks_to_ns(dts_ticks, time_base_.timescale)};
    pkt.kind = hal::StreamKind::video;
    pkt.stream_index = 0;
    pkt.is_key_frame = is_key;
    pkt.contains_parameter_sets = is_key && is_nalu;
    pkt.bitstream_format = bs_format;
    packets_.push_back(std::move(pkt));
  }

  void destroy_session() noexcept {
    if (session_ != nullptr) {
      VTCompressionSessionInvalidate(session_);
      CFRelease(session_);
      session_ = nullptr;
    }
  }

  void close() noexcept {
    destroy_session();
    std::lock_guard<std::mutex> lock(mutex_);
    packets_.clear();
    submitted_pts_.clear();
    parameter_sets_.clear();
    raw_extradata_.clear();
    backend_name_.clear();
    callback_error_ = {};
    probing_ = false;
    probe_ok_ = false;
    has_last_dts_ = false;
    last_dts_ticks_ = 0;
    using_hardware_ = false;
    allow_reordering_ = false;
    is_prores_ = false;
    is_10bit_ = false;
    flushed_ = false;
    configured_ = false;
  }

  VideoToolboxEncoderOptions options_;
  VTCompressionSessionRef session_ = nullptr;
  hal::VideoEncoderConfig config_;
  hal::ExportVideoTimeBase time_base_{};
  hal::ColorInfo effective_color_;
  std::string backend_name_;
  bool using_hardware_ = false;
  bool allow_reordering_ = false;
  bool is_prores_ = false;
  bool is_10bit_ = false;
  bool flushed_ = false;
  bool configured_ = false;

  mutable std::mutex mutex_;
  bool probing_ = false;
  bool probe_ok_ = false;
  int nal_length_size_ = 4;
  std::vector<std::vector<std::uint8_t>> parameter_sets_;
  std::vector<std::uint8_t> raw_extradata_;
  std::deque<hal::EncodedPacket> packets_;
  std::deque<std::int64_t> submitted_pts_;
  core::Status callback_error_{};
  bool has_last_dts_ = false;
  std::int64_t last_dts_ticks_ = 0;
};

VideoToolboxVideoEncoder::VideoToolboxVideoEncoder(VideoToolboxEncoderOptions options)
    : impl_(std::make_unique<Impl>(options)) {}

VideoToolboxVideoEncoder::~VideoToolboxVideoEncoder() = default;

hal::VideoEncoderCapabilities VideoToolboxVideoEncoder::query_capabilities() const noexcept {
  return impl_->query_capabilities();
}

core::Status VideoToolboxVideoEncoder::configure(const hal::VideoEncoderConfig& config) {
  return impl_->configure(config);
}

core::Status VideoToolboxVideoEncoder::submit_frame(const core::FrameRef& frame,
                                                    std::chrono::nanoseconds pts) {
  return impl_->submit_frame(frame, pts);
}

core::Status VideoToolboxVideoEncoder::submit_frame_ticks(const core::FrameRef& frame,
                                                          std::int64_t pts_ticks,
                                                          std::uint32_t time_base_num,
                                                          std::uint32_t time_base_den) {
  return impl_->submit_frame_ticks(frame, pts_ticks, time_base_num, time_base_den);
}

core::Task<core::Expected<hal::EncodedPacket>> VideoToolboxVideoEncoder::retrieve_packet() {
  co_return impl_->retrieve_packet_sync();
}

core::Status VideoToolboxVideoEncoder::flush() { return impl_->flush(); }

std::chrono::nanoseconds VideoToolboxVideoEncoder::latency() const noexcept {
  return impl_->latency();
}

hal::VideoStreamParams VideoToolboxVideoEncoder::stream_params() const {
  return impl_->stream_params();
}

std::string_view VideoToolboxVideoEncoder::backend_name() const noexcept {
  return impl_->backend_name();
}

bool VideoToolboxVideoEncoder::using_hardware_encoder() const noexcept {
  return impl_->using_hardware_encoder();
}

}  // namespace yacut::platform::apple
