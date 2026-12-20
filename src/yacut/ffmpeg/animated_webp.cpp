// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/ffmpeg/animated_webp.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "yacut/core/color_math.hpp"
#include "yacut/core/icc_profile.hpp"
#include "yacut/ffmpeg/color_mapping.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

namespace yacut::ffmpeg {

namespace {

using core::ErrorCode;

constexpr std::uint32_t kMaxCanvasDimension = 16384U;
constexpr std::uint64_t kMaxCanvasPixels = 64ULL * 1024ULL * 1024ULL;
constexpr std::uint32_t kDefaultZeroDurationMs = 100U;

std::uint16_t read_u16_le(const std::uint8_t* p) noexcept {
  return static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[0]) |
                                    (static_cast<std::uint16_t>(p[1]) << 8U));
}

std::uint32_t read_u24_le(const std::uint8_t* p) noexcept {
  return static_cast<std::uint32_t>(p[0]) |
         (static_cast<std::uint32_t>(p[1]) << 8U) |
         (static_cast<std::uint32_t>(p[2]) << 16U);
}

std::uint32_t read_u32_le(const std::uint8_t* p) noexcept {
  return static_cast<std::uint32_t>(p[0]) |
         (static_cast<std::uint32_t>(p[1]) << 8U) |
         (static_cast<std::uint32_t>(p[2]) << 16U) |
         (static_cast<std::uint32_t>(p[3]) << 24U);
}

void append_u32_le(std::vector<std::uint8_t>& out, std::uint32_t v) {
  out.push_back(static_cast<std::uint8_t>(v & 0xFFU));
  out.push_back(static_cast<std::uint8_t>((v >> 8U) & 0xFFU));
  out.push_back(static_cast<std::uint8_t>((v >> 16U) & 0xFFU));
  out.push_back(static_cast<std::uint8_t>((v >> 24U) & 0xFFU));
}

void append_u24_le(std::vector<std::uint8_t>& out, std::uint32_t v) {
  out.push_back(static_cast<std::uint8_t>(v & 0xFFU));
  out.push_back(static_cast<std::uint8_t>((v >> 8U) & 0xFFU));
  out.push_back(static_cast<std::uint8_t>((v >> 16U) & 0xFFU));
}

bool fourcc_eq(const std::uint8_t* p, const char (&tag)[5]) noexcept {
  return p[0] == static_cast<std::uint8_t>(tag[0]) &&
         p[1] == static_cast<std::uint8_t>(tag[1]) &&
         p[2] == static_cast<std::uint8_t>(tag[2]) &&
         p[3] == static_cast<std::uint8_t>(tag[3]);
}

std::uint8_t float01_to_u8(float value) noexcept {
  const float c = std::clamp(value, 0.0F, 1.0F);
  return static_cast<std::uint8_t>(std::clamp(std::lround(c * 255.0F), 0L, 255L));
}

struct AnmfFrameEntry {
  std::uint32_t x = 0;
  std::uint32_t y = 0;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::chrono::nanoseconds pts{0};
  std::chrono::nanoseconds duration{0};
  // WebP 容器规范：bit 1 (0x02) = 0 表示使用 Alpha 混合，1 表示不混合（直接覆盖）。
  bool do_not_blend = false;
  // WebP 容器规范：bit 0 (0x01) = 0 表示不处置，1 表示渲染下一帧前清空本帧矩形为背景色。
  bool dispose_to_bg = false;
  std::size_t payload_offset = 0;
  std::size_t payload_size = 0;
};

struct ParsedWebPContainer {
  AnimatedWebPInfo info;
  std::array<std::uint8_t, 4> bg_rgba{0U, 0U, 0U, 0U};
  std::vector<AnmfFrameEntry> frames;
  std::optional<core::icc::IccRgbProfile> icc_profile;
};

bool read_entire_file(std::string_view path, std::vector<std::uint8_t>& out) {
  std::ifstream in(std::string(path), std::ios::binary | std::ios::ate);
  if (!in) {
    return false;
  }
  const std::streampos end_pos = in.tellg();
  if (end_pos < 12) {
    return false;
  }
  const auto file_size = static_cast<std::size_t>(end_pos);
  // 防御异常超大非动图文件撑爆内存（256 MiB 上限）。
  if (file_size > std::size_t{256} * 1024U * 1024U) {
    return false;
  }
  out.resize(file_size);
  in.seekg(0, std::ios::beg);
  return static_cast<bool>(
      in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(file_size)));
}

core::Expected<ParsedWebPContainer> parse_container_bytes(std::span<const std::uint8_t> bytes) {
  if (bytes.size() < 12U || !fourcc_eq(bytes.data(), "RIFF") ||
      !fourcc_eq(bytes.data() + 8U, "WEBP")) {
    return ErrorCode::unsupported_format;
  }

  ParsedWebPContainer parsed;
  bool has_vp8x = false;
  bool vp8x_anim = false;
  bool vp8x_alpha = false;
  bool any_partial_frame = false;
  std::uint64_t total_duration_ms = 0ULL;
  std::chrono::nanoseconds cursor_pts{0};

  std::size_t pos = 12U;
  while (pos + 8U <= bytes.size()) {
    const std::uint8_t* hdr = bytes.data() + pos;
    const std::uint32_t chunk_size = read_u32_le(hdr + 4U);
    const std::size_t payload_pos = pos + 8U;
    if (chunk_size > bytes.size() - payload_pos) {
      break;
    }
    const std::uint8_t* payload = bytes.data() + payload_pos;

    if (fourcc_eq(hdr, "VP8X") && chunk_size >= 10U) {
      has_vp8x = true;
      const std::uint8_t flags = payload[0];
      vp8x_anim = (flags & 0x02U) != 0U;
      vp8x_alpha = (flags & 0x10U) != 0U;
      parsed.info.width = read_u24_le(payload + 4U) + 1U;
      parsed.info.height = read_u24_le(payload + 7U) + 1U;
    } else if (fourcc_eq(hdr, "ANIM") && chunk_size >= 6U) {
      // WebP 规范：ANIM 背景色按 BGRA 字节序存储（B=0, G=1, R=2, A=3）。
      parsed.bg_rgba = {payload[2], payload[1], payload[0], payload[3]};
      parsed.info.loop_count = read_u16_le(payload + 4U);
    } else if (fourcc_eq(hdr, "ICCP") && chunk_size > 0U) {
      parsed.icc_profile = core::icc::parse_rgb_icc_profile(
          std::span<const std::uint8_t>(payload, static_cast<std::size_t>(chunk_size)));
    } else if (fourcc_eq(hdr, "ANMF") && chunk_size >= 16U) {
      AnmfFrameEntry entry;
      entry.x = read_u24_le(payload + 0U) * 2U;
      entry.y = read_u24_le(payload + 3U) * 2U;
      entry.width = read_u24_le(payload + 6U) + 1U;
      entry.height = read_u24_le(payload + 9U) + 1U;
      std::uint32_t dur_ms = read_u24_le(payload + 12U);
      if (dur_ms == 0U) {
        dur_ms = kDefaultZeroDurationMs;
      }
      const std::uint8_t flags = payload[15];
      entry.dispose_to_bg = (flags & 0x01U) != 0U;
      entry.do_not_blend = (flags & 0x02U) != 0U;
      entry.pts = cursor_pts;
      entry.duration = std::chrono::milliseconds(dur_ms);
      entry.payload_offset = payload_pos + 16U;
      entry.payload_size = static_cast<std::size_t>(chunk_size) - 16U;

      cursor_pts += entry.duration;
      total_duration_ms += dur_ms;
      if (entry.x > 0U || entry.y > 0U || entry.width < parsed.info.width ||
          entry.height < parsed.info.height) {
        any_partial_frame = true;
      }
      parsed.frames.push_back(entry);
    }

    const std::size_t padded = static_cast<std::size_t>(chunk_size) + (chunk_size & 1U);
    if (padded > bytes.size() - payload_pos) {
      break;
    }
    pos = payload_pos + padded;
  }

  if (!has_vp8x || !vp8x_anim || parsed.frames.empty()) {
    return ErrorCode::unsupported_format;
  }
  if (parsed.info.width == 0U || parsed.info.height == 0U ||
      parsed.info.width > kMaxCanvasDimension || parsed.info.height > kMaxCanvasDimension ||
      static_cast<std::uint64_t>(parsed.info.width) * parsed.info.height > kMaxCanvasPixels) {
    return ErrorCode::unsupported_format;
  }

  parsed.info.frame_count = static_cast<std::uint32_t>(parsed.frames.size());
  parsed.info.duration = cursor_pts;
  parsed.info.has_alpha = vp8x_alpha || parsed.bg_rgba[3] < 255U || any_partial_frame;
  if (total_duration_ms > 0ULL) {
    const std::uint64_t num = static_cast<std::uint64_t>(parsed.frames.size()) * 1000ULL;
    const std::uint64_t den = total_duration_ms;
    const std::uint64_t g = std::gcd(num, den);
    const std::uint64_t rn = num / g;
    const std::uint64_t rd = den / g;
    if (rn <= 0xFFFFFFFFULL && rd <= 0xFFFFFFFFULL) {
      parsed.info.fps =
          core::RationalFps{static_cast<std::uint32_t>(rn), static_cast<std::uint32_t>(rd)};
    } else {
      parsed.info.fps = core::RationalFps{
          static_cast<std::uint32_t>(std::max<std::uint64_t>(1ULL, num / den)), 1U};
    }
  }
  return parsed;
}

bool build_single_frame_webp(std::span<const std::uint8_t> anmf_payload, std::uint32_t frame_w,
                             std::uint32_t frame_h, std::vector<std::uint8_t>& out) {
  out.clear();
  if (anmf_payload.size() < 8U) {
    return false;
  }

  bool has_alph = false;
  bool has_image = false;
  std::size_t sub_bytes_total = 0U;
  std::size_t pos = 0U;
  while (pos + 8U <= anmf_payload.size()) {
    const std::uint8_t* hdr = anmf_payload.data() + pos;
    const std::uint32_t sz = read_u32_le(hdr + 4U);
    if (sz > anmf_payload.size() - (pos + 8U)) {
      break;
    }
    const std::size_t padded = static_cast<std::size_t>(sz) + (sz & 1U);
    if (fourcc_eq(hdr, "ALPH")) {
      has_alph = true;
      sub_bytes_total += 8U + padded;
    } else if (fourcc_eq(hdr, "VP8 ") || fourcc_eq(hdr, "VP8L")) {
      has_image = true;
      sub_bytes_total += 8U + padded;
    }
    if (padded > anmf_payload.size() - (pos + 8U)) {
      break;
    }
    pos += 8U + padded;
  }
  if (!has_image || sub_bytes_total == 0U) {
    return false;
  }

  const std::size_t vp8x_size = has_alph ? 18U : 0U;
  const std::size_t riff_body = 4U + vp8x_size + sub_bytes_total;
  out.reserve(8U + riff_body);

  out.insert(out.end(), {'R', 'I', 'F', 'F'});
  append_u32_le(out, static_cast<std::uint32_t>(riff_body));
  out.insert(out.end(), {'W', 'E', 'B', 'P'});

  if (has_alph) {
    out.insert(out.end(), {'V', 'P', '8', 'X'});
    append_u32_le(out, 10U);
    out.push_back(0x10U);  // Alpha 标志
    out.push_back(0x00U);
    out.push_back(0x00U);
    out.push_back(0x00U);
    append_u24_le(out, frame_w > 0U ? (frame_w - 1U) : 0U);
    append_u24_le(out, frame_h > 0U ? (frame_h - 1U) : 0U);
  }

  pos = 0U;
  while (pos + 8U <= anmf_payload.size()) {
    const std::uint8_t* hdr = anmf_payload.data() + pos;
    const std::uint32_t sz = read_u32_le(hdr + 4U);
    if (sz > anmf_payload.size() - (pos + 8U)) {
      break;
    }
    const std::size_t padded = static_cast<std::size_t>(sz) + (sz & 1U);
    if (fourcc_eq(hdr, "ALPH") || fourcc_eq(hdr, "VP8 ") || fourcc_eq(hdr, "VP8L")) {
      out.insert(out.end(), hdr, hdr + 8U + sz);
      if ((sz & 1U) != 0U) {
        out.push_back(0x00U);
      }
    }
    if (padded > anmf_payload.size() - (pos + 8U)) {
      break;
    }
    pos += 8U + padded;
  }
  return true;
}

bool avframe_to_rgba8(const AVFrame* frame, std::vector<std::uint8_t>& rgba) {
  if (frame == nullptr || frame->width <= 0 || frame->height <= 0) {
    return false;
  }
  const int w = frame->width;
  const int h = frame->height;
  const auto fmt = static_cast<AVPixelFormat>(frame->format);
  rgba.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4U);

  switch (fmt) {
    case AV_PIX_FMT_RGBA:
      for (int y = 0; y < h; ++y) {
        std::memcpy(rgba.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U,
                    frame->data[0] + static_cast<std::ptrdiff_t>(y) * frame->linesize[0],
                    static_cast<std::size_t>(w) * 4U);
      }
      return true;
    case AV_PIX_FMT_RGB0:
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src =
            frame->data[0] + static_cast<std::ptrdiff_t>(y) * frame->linesize[0];
        std::uint8_t* dst =
            rgba.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          dst[x * 4 + 0] = src[x * 4 + 0];
          dst[x * 4 + 1] = src[x * 4 + 1];
          dst[x * 4 + 2] = src[x * 4 + 2];
          dst[x * 4 + 3] = 255U;
        }
      }
      return true;
    case AV_PIX_FMT_BGRA:
    case AV_PIX_FMT_BGR0: {
      const bool has_alpha = (fmt == AV_PIX_FMT_BGRA);
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src =
            frame->data[0] + static_cast<std::ptrdiff_t>(y) * frame->linesize[0];
        std::uint8_t* dst =
            rgba.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          dst[x * 4 + 0] = src[x * 4 + 2];
          dst[x * 4 + 1] = src[x * 4 + 1];
          dst[x * 4 + 2] = src[x * 4 + 0];
          dst[x * 4 + 3] = has_alpha ? src[x * 4 + 3] : 255U;
        }
      }
      return true;
    }
    case AV_PIX_FMT_ARGB:
    case AV_PIX_FMT_0RGB: {
      const bool has_alpha = (fmt == AV_PIX_FMT_ARGB);
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src =
            frame->data[0] + static_cast<std::ptrdiff_t>(y) * frame->linesize[0];
        std::uint8_t* dst =
            rgba.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          dst[x * 4 + 0] = src[x * 4 + 1];
          dst[x * 4 + 1] = src[x * 4 + 2];
          dst[x * 4 + 2] = src[x * 4 + 3];
          dst[x * 4 + 3] = has_alpha ? src[x * 4 + 0] : 255U;
        }
      }
      return true;
    }
    case AV_PIX_FMT_ABGR:
    case AV_PIX_FMT_0BGR: {
      const bool has_alpha = (fmt == AV_PIX_FMT_ABGR);
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src =
            frame->data[0] + static_cast<std::ptrdiff_t>(y) * frame->linesize[0];
        std::uint8_t* dst =
            rgba.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          dst[x * 4 + 0] = src[x * 4 + 3];
          dst[x * 4 + 1] = src[x * 4 + 2];
          dst[x * 4 + 2] = src[x * 4 + 1];
          dst[x * 4 + 3] = has_alpha ? src[x * 4 + 0] : 255U;
        }
      }
      return true;
    }
    case AV_PIX_FMT_RGB24:
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src =
            frame->data[0] + static_cast<std::ptrdiff_t>(y) * frame->linesize[0];
        std::uint8_t* dst =
            rgba.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          dst[x * 4 + 0] = src[x * 3 + 0];
          dst[x * 4 + 1] = src[x * 3 + 1];
          dst[x * 4 + 2] = src[x * 3 + 2];
          dst[x * 4 + 3] = 255U;
        }
      }
      return true;
    case AV_PIX_FMT_BGR24:
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src =
            frame->data[0] + static_cast<std::ptrdiff_t>(y) * frame->linesize[0];
        std::uint8_t* dst =
            rgba.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          dst[x * 4 + 0] = src[x * 3 + 2];
          dst[x * 4 + 1] = src[x * 3 + 1];
          dst[x * 4 + 2] = src[x * 3 + 0];
          dst[x * 4 + 3] = 255U;
        }
      }
      return true;
    case AV_PIX_FMT_YUV420P:
    case AV_PIX_FMT_YUVJ420P:
    case AV_PIX_FMT_YUVA420P: {
      if (frame->data[0] == nullptr || frame->data[1] == nullptr || frame->data[2] == nullptr) {
        return false;
      }
      const bool has_alpha = (fmt == AV_PIX_FMT_YUVA420P && frame->data[3] != nullptr);
      const hal::MatrixCoefficients mat =
          (frame->colorspace == AVCOL_SPC_BT709)
              ? hal::MatrixCoefficients::bt709
              : ((frame->colorspace == AVCOL_SPC_BT2020_NCL ||
                  frame->colorspace == AVCOL_SPC_BT2020_CL)
                     ? hal::MatrixCoefficients::bt2020_ncl
                     : hal::MatrixCoefficients::bt601);
      const hal::ColorRange range =
          (fmt == AV_PIX_FMT_YUVJ420P || frame->color_range == AVCOL_RANGE_JPEG)
              ? hal::ColorRange::full
              : hal::ColorRange::limited;
      const core::color_math::YuvToRgbCoeffs coeffs =
          core::color_math::yuv_to_rgb_coeffs(mat, range, /*is_10bit=*/false);

      for (int y = 0; y < h; ++y) {
        const std::uint8_t* y_row =
            frame->data[0] + static_cast<std::ptrdiff_t>(y) * frame->linesize[0];
        const std::uint8_t* u_row =
            frame->data[1] + static_cast<std::ptrdiff_t>(y >> 1) * frame->linesize[1];
        const std::uint8_t* v_row =
            frame->data[2] + static_cast<std::ptrdiff_t>(y >> 1) * frame->linesize[2];
        const std::uint8_t* a_row =
            has_alpha ? (frame->data[3] + static_cast<std::ptrdiff_t>(y) * frame->linesize[3])
                      : nullptr;
        std::uint8_t* dst =
            rgba.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          const int cx = x >> 1;
          const float yn = static_cast<float>(y_row[x]) / 255.0F;
          const float un = static_cast<float>(u_row[cx]) / 255.0F;
          const float vn = static_cast<float>(v_row[cx]) / 255.0F;
          const float yv = (yn - coeffs.y_offset) * coeffs.y_scale;
          const float uv = (un - coeffs.chroma_zero) * coeffs.chroma_scale;
          const float vv = (vn - coeffs.chroma_zero) * coeffs.chroma_scale;
          dst[x * 4 + 0] = float01_to_u8(yv + coeffs.r_v * vv);
          dst[x * 4 + 1] = float01_to_u8(yv + coeffs.g_u * uv + coeffs.g_v * vv);
          dst[x * 4 + 2] = float01_to_u8(yv + coeffs.b_u * uv);
          dst[x * 4 + 3] = a_row != nullptr ? a_row[x] : 255U;
        }
      }
      return true;
    }
    default:
      return false;
  }
}

void apply_icc_to_rgba8(std::vector<std::uint8_t>& rgba,
                        const core::icc::IccRgbProfile& profile) noexcept {
  const std::size_t count = rgba.size() / 4U;
  for (std::size_t i = 0; i < count; ++i) {
    std::swap(rgba[i * 4U + 0U], rgba[i * 4U + 2U]);
  }
  core::icc::apply_icc_to_bgra8(rgba.data(), count, profile, /*preserve_straight_alpha=*/true);
  for (std::size_t i = 0; i < count; ++i) {
    std::swap(rgba[i * 4U + 0U], rgba[i * 4U + 2U]);
  }
}

void fill_canvas_rect(std::vector<std::uint8_t>& canvas, std::uint32_t canvas_w,
                      std::uint32_t canvas_h, std::uint32_t rx, std::uint32_t ry, std::uint32_t rw,
                      std::uint32_t rh, const std::array<std::uint8_t, 4>& rgba) noexcept {
  if (rx >= canvas_w || ry >= canvas_h || rw == 0U || rh == 0U) {
    return;
  }
  const std::uint32_t x_end = std::min<std::uint32_t>(canvas_w, rx + std::min(rw, canvas_w - rx));
  const std::uint32_t y_end = std::min<std::uint32_t>(canvas_h, ry + std::min(rh, canvas_h - ry));
  for (std::uint32_t y = ry; y < y_end; ++y) {
    std::uint8_t* row =
        canvas.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(canvas_w) * 4U;
    for (std::uint32_t x = rx; x < x_end; ++x) {
      std::uint8_t* px = row + static_cast<std::size_t>(x) * 4U;
      px[0] = rgba[0];
      px[1] = rgba[1];
      px[2] = rgba[2];
      px[3] = rgba[3];
    }
  }
}

void composite_rect_onto_canvas(std::vector<std::uint8_t>& canvas, std::uint32_t canvas_w,
                                std::uint32_t canvas_h, const std::vector<std::uint8_t>& src,
                                std::uint32_t src_stride_px, std::uint32_t draw_w,
                                std::uint32_t draw_h, std::uint32_t dst_x, std::uint32_t dst_y,
                                bool do_not_blend) noexcept {
  if (dst_x >= canvas_w || dst_y >= canvas_h || draw_w == 0U || draw_h == 0U) {
    return;
  }
  const std::uint32_t copy_w = std::min(draw_w, canvas_w - dst_x);
  const std::uint32_t copy_h = std::min(draw_h, canvas_h - dst_y);

  for (std::uint32_t y = 0; y < copy_h; ++y) {
    const std::uint8_t* srow =
        src.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(src_stride_px) * 4U;
    std::uint8_t* drow = canvas.data() +
                         (static_cast<std::size_t>(dst_y + y) * static_cast<std::size_t>(canvas_w) +
                          static_cast<std::size_t>(dst_x)) *
                             4U;
    if (do_not_blend) {
      std::memcpy(drow, srow, static_cast<std::size_t>(copy_w) * 4U);
      continue;
    }
    for (std::uint32_t x = 0; x < copy_w; ++x) {
      const std::uint8_t* sp = srow + static_cast<std::size_t>(x) * 4U;
      std::uint8_t* dp = drow + static_cast<std::size_t>(x) * 4U;
      const std::uint8_t sa8 = sp[3];
      if (sa8 == 0U) {
        continue;
      }
      const std::uint8_t da8 = dp[3];
      if (sa8 == 255U || da8 == 0U) {
        dp[0] = sp[0];
        dp[1] = sp[1];
        dp[2] = sp[2];
        dp[3] = sa8;
        continue;
      }
      // Porter-Duff Source-Over（直通 RGBA8）。
      const float sa = static_cast<float>(sa8) / 255.0F;
      const float da = static_cast<float>(da8) / 255.0F;
      const float inv_sa = 1.0F - sa;
      const float out_a = sa + da * inv_sa;
      if (out_a <= 1e-6F) {
        dp[0] = 0U;
        dp[1] = 0U;
        dp[2] = 0U;
        dp[3] = 0U;
        continue;
      }
      const float inv_out_a = 1.0F / out_a;
      for (int c = 0; c < 3; ++c) {
        const float sc = static_cast<float>(sp[c]);
        const float dc = static_cast<float>(dp[c]);
        const float blended = (sc * sa + dc * da * inv_sa) * inv_out_a;
        dp[c] = static_cast<std::uint8_t>(std::clamp(std::lround(blended), 0L, 255L));
      }
      dp[3] = float01_to_u8(out_a);
    }
  }
}

}  // namespace

bool is_animated_webp_file(std::string_view path) noexcept {
  if (path.empty()) {
    return false;
  }
  try {
    std::ifstream in(std::string(path), std::ios::binary);
    if (!in) {
      return false;
    }
    std::uint8_t riff_hdr[12]{};
    if (!in.read(reinterpret_cast<char*>(riff_hdr), sizeof(riff_hdr))) {
      return false;
    }
    if (!fourcc_eq(riff_hdr, "RIFF") || !fourcc_eq(riff_hdr + 8U, "WEBP")) {
      return false;
    }

    bool has_vp8x_anim = false;
    bool has_anmf = false;
    std::uint8_t chunk_hdr[8]{};
    while (in.read(reinterpret_cast<char*>(chunk_hdr), sizeof(chunk_hdr))) {
      const std::uint32_t sz = read_u32_le(chunk_hdr + 4U);
      if (sz > 256U * 1024U * 1024U) {
        return false;
      }
      const std::streamoff padded =
          static_cast<std::streamoff>(sz) + static_cast<std::streamoff>(sz & 1U);

      if (fourcc_eq(chunk_hdr, "VP8X") && sz >= 10U) {
        std::uint8_t flags = 0U;
        if (!in.read(reinterpret_cast<char*>(&flags), 1)) {
          return false;
        }
        if ((flags & 0x02U) == 0U) {
          return false;
        }
        has_vp8x_anim = true;
        if (padded > 1) {
          in.seekg(padded - 1, std::ios::cur);
        }
      } else if (fourcc_eq(chunk_hdr, "ANMF") && sz >= 16U) {
        has_anmf = true;
        if (has_vp8x_anim) {
          return true;
        }
        if (padded > 0) {
          in.seekg(padded, std::ios::cur);
        }
      } else {
        if (padded > 0) {
          in.seekg(padded, std::ios::cur);
        }
      }
      if (!in) {
        break;
      }
    }
    return has_vp8x_anim && has_anmf;
  } catch (...) {
    return false;
  }
}

core::Expected<AnimatedWebPInfo> probe_animated_webp(std::string_view path) {
  if (path.empty()) {
    return ErrorCode::invalid_argument;
  }
  std::vector<std::uint8_t> bytes;
  if (!read_entire_file(path, bytes)) {
    return ErrorCode::container_open_failed;
  }
  auto parsed = parse_container_bytes(bytes);
  if (!parsed) {
    return parsed.error();
  }
  return parsed.value().info;
}

class AnimatedWebPReader::Impl {
 public:
  ~Impl() { close(); }

  core::Expected<AnimatedWebPInfo> open(std::string_view path) {
    close();
    if (path.empty()) {
      return ErrorCode::invalid_argument;
    }
    std::vector<std::uint8_t> bytes;
    if (!read_entire_file(path, bytes)) {
      return ErrorCode::container_open_failed;
    }
    auto parsed = parse_container_bytes(bytes);
    if (!parsed) {
      return parsed.error();
    }

    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_WEBP);
    if (codec == nullptr) {
      return ErrorCode::unsupported_format;
    }
    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    if (ctx == nullptr) {
      return ErrorCode::decode_failed;
    }
    if (avcodec_open2(ctx, codec, nullptr) < 0) {
      avcodec_free_context(&ctx);
      return ErrorCode::decode_failed;
    }
    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    if (pkt == nullptr || frame == nullptr) {
      if (pkt != nullptr) av_packet_free(&pkt);
      if (frame != nullptr) av_frame_free(&frame);
      avcodec_free_context(&ctx);
      return ErrorCode::decode_failed;
    }

    codec_ctx_ = ctx;
    pkt_ = pkt;
    frame_ = frame;
    file_bytes_ = std::move(bytes);
    info_ = parsed.value().info;
    bg_rgba_ = parsed.value().bg_rgba;
    frames_ = std::move(parsed.value().frames);
    icc_profile_ = parsed.value().icc_profile;
    reset_canvas();
    next_index_ = 0U;
    is_open_ = true;
    return info_;
  }

  void close() noexcept {
    if (frame_ != nullptr) {
      av_frame_free(&frame_);
    }
    if (pkt_ != nullptr) {
      av_packet_free(&pkt_);
    }
    if (codec_ctx_ != nullptr) {
      avcodec_free_context(&codec_ctx_);
    }
    file_bytes_.clear();
    frames_.clear();
    canvas_.clear();
    single_frame_buf_.clear();
    decoded_rgba_buf_.clear();
    info_ = AnimatedWebPInfo{};
    bg_rgba_ = {0U, 0U, 0U, 0U};
    icc_profile_.reset();
    next_index_ = 0U;
    has_prev_disposal_ = false;
    prev_dispose_to_bg_ = false;
    prev_x_ = 0U;
    prev_y_ = 0U;
    prev_w_ = 0U;
    prev_h_ = 0U;
    is_open_ = false;
  }

  bool is_open() const noexcept { return is_open_; }
  const AnimatedWebPInfo& info() const noexcept { return info_; }
  std::size_t frame_count() const noexcept { return frames_.size(); }

  core::Expected<AnimatedWebPFrame> next_frame() {
    if (!is_open_) {
      return ErrorCode::container_read_failed;
    }
    if (next_index_ >= frames_.size()) {
      return ErrorCode::container_eof;
    }
    const AnmfFrameEntry& entry = frames_[next_index_];
    const core::Status st = step_frame(next_index_);
    if (!st.ok()) {
      return st.error();
    }
    ++next_index_;

    AnimatedWebPFrame out;
    out.rgba = canvas_;
    out.pts = entry.pts;
    out.duration = entry.duration;
    out.width = info_.width;
    out.height = info_.height;
    return out;
  }

  core::Status seek(std::chrono::nanoseconds target) {
    if (!is_open_ || frames_.empty()) {
      return ErrorCode::container_seek_failed;
    }

    std::size_t target_idx = 0U;
    if (target.count() > 0) {
      target_idx = frames_.size() - 1U;
      for (std::size_t i = 0; i < frames_.size(); ++i) {
        if (target < frames_[i].pts + frames_[i].duration) {
          target_idx = i;
          break;
        }
      }
    }

    reset_canvas();
    for (std::size_t i = 0; i < target_idx; ++i) {
      const core::Status st = step_frame(i);
      if (!st.ok()) {
        return st;
      }
    }
    next_index_ = target_idx;
    return {};
  }

  std::vector<core::Keyframe> keyframes() const {
    std::vector<core::Keyframe> out;
    out.reserve(frames_.size());
    for (const AnmfFrameEntry& f : frames_) {
      out.push_back(core::Keyframe{f.pts, static_cast<std::uint64_t>(f.payload_offset)});
    }
    return out;
  }

 private:
  void reset_canvas() {
    canvas_.resize(static_cast<std::size_t>(info_.width) * static_cast<std::size_t>(info_.height) *
                   4U);
    fill_canvas_rect(canvas_, info_.width, info_.height, 0U, 0U, info_.width, info_.height,
                     bg_rgba_);
    has_prev_disposal_ = false;
    prev_dispose_to_bg_ = false;
    prev_x_ = 0U;
    prev_y_ = 0U;
    prev_w_ = 0U;
    prev_h_ = 0U;
  }

  core::Status step_frame(std::size_t index) {
    const AnmfFrameEntry& entry = frames_[index];

    if (has_prev_disposal_ && prev_dispose_to_bg_) {
      fill_canvas_rect(canvas_, info_.width, info_.height, prev_x_, prev_y_, prev_w_, prev_h_,
                       bg_rgba_);
    }

    const std::span<const std::uint8_t> anmf_payload(file_bytes_.data() + entry.payload_offset,
                                                     entry.payload_size);
    if (!build_single_frame_webp(anmf_payload, entry.width, entry.height, single_frame_buf_)) {
      return ErrorCode::decode_failed;
    }

    avcodec_flush_buffers(codec_ctx_);
    av_packet_unref(pkt_);
    if (av_new_packet(pkt_, static_cast<int>(single_frame_buf_.size())) < 0) {
      return ErrorCode::decode_failed;
    }
    std::memcpy(pkt_->data, single_frame_buf_.data(), single_frame_buf_.size());

    const int send_ret = avcodec_send_packet(codec_ctx_, pkt_);
    av_packet_unref(pkt_);
    if (send_ret < 0) {
      return ErrorCode::decode_failed;
    }

    av_frame_unref(frame_);
    int recv_ret = avcodec_receive_frame(codec_ctx_, frame_);
    if (recv_ret == AVERROR(EAGAIN)) {
      if (avcodec_send_packet(codec_ctx_, nullptr) >= 0) {
        recv_ret = avcodec_receive_frame(codec_ctx_, frame_);
      }
      avcodec_flush_buffers(codec_ctx_);
    }
    if (recv_ret != 0) {
      av_frame_unref(frame_);
      return ErrorCode::decode_failed;
    }

    const auto decoded_w = static_cast<std::uint32_t>(std::max(frame_->width, 0));
    const auto decoded_h = static_cast<std::uint32_t>(std::max(frame_->height, 0));
    const bool converted = avframe_to_rgba8(frame_, decoded_rgba_buf_);
    av_frame_unref(frame_);
    if (!converted) {
      return ErrorCode::unsupported_format;
    }

    if (icc_profile_.has_value() && !core::icc::is_effectively_srgb(*icc_profile_)) {
      apply_icc_to_rgba8(decoded_rgba_buf_, *icc_profile_);
    }

    const std::uint32_t draw_w = std::min(entry.width, decoded_w);
    const std::uint32_t draw_h = std::min(entry.height, decoded_h);
    composite_rect_onto_canvas(canvas_, info_.width, info_.height, decoded_rgba_buf_, decoded_w,
                               draw_w, draw_h, entry.x, entry.y, entry.do_not_blend);

    has_prev_disposal_ = true;
    prev_dispose_to_bg_ = entry.dispose_to_bg;
    prev_x_ = entry.x;
    prev_y_ = entry.y;
    prev_w_ = draw_w;
    prev_h_ = draw_h;
    return {};
  }

  AVCodecContext* codec_ctx_ = nullptr;
  AVPacket* pkt_ = nullptr;
  AVFrame* frame_ = nullptr;
  std::vector<std::uint8_t> file_bytes_;
  AnimatedWebPInfo info_;
  std::array<std::uint8_t, 4> bg_rgba_{0U, 0U, 0U, 0U};
  std::vector<AnmfFrameEntry> frames_;
  std::optional<core::icc::IccRgbProfile> icc_profile_;
  std::vector<std::uint8_t> canvas_;
  std::vector<std::uint8_t> single_frame_buf_;
  std::vector<std::uint8_t> decoded_rgba_buf_;
  std::size_t next_index_ = 0U;
  bool has_prev_disposal_ = false;
  bool prev_dispose_to_bg_ = false;
  std::uint32_t prev_x_ = 0U;
  std::uint32_t prev_y_ = 0U;
  std::uint32_t prev_w_ = 0U;
  std::uint32_t prev_h_ = 0U;
  bool is_open_ = false;
};

AnimatedWebPReader::AnimatedWebPReader() : impl_(std::make_unique<Impl>()) {}
AnimatedWebPReader::~AnimatedWebPReader() = default;

core::Expected<AnimatedWebPInfo> AnimatedWebPReader::open(std::string_view path) {
  return impl_->open(path);
}

void AnimatedWebPReader::close() noexcept { impl_->close(); }

bool AnimatedWebPReader::is_open() const noexcept { return impl_->is_open(); }

const AnimatedWebPInfo& AnimatedWebPReader::info() const noexcept { return impl_->info(); }

std::size_t AnimatedWebPReader::frame_count() const noexcept { return impl_->frame_count(); }

core::Expected<AnimatedWebPFrame> AnimatedWebPReader::next_frame() { return impl_->next_frame(); }

core::Status AnimatedWebPReader::seek(std::chrono::nanoseconds target) {
  return impl_->seek(target);
}

std::vector<core::Keyframe> AnimatedWebPReader::keyframes() const { return impl_->keyframes(); }

}  // namespace yacut::ffmpeg
