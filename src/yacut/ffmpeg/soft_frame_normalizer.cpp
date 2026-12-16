// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/ffmpeg/soft_frame_normalizer.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>

extern "C" {
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
}

namespace yacut::ffmpeg {
namespace {

void copy_luma_plane(const AVFrame& frame, std::uint32_t width, std::uint32_t height,
                     std::uint8_t* dst_y) noexcept {
  for (std::uint32_t y = 0; y < height; ++y) {
    std::memcpy(dst_y + static_cast<std::size_t>(y) * width,
                frame.data[0] + static_cast<std::ptrdiff_t>(y) * frame.linesize[0], width);
  }
}

// 8-bit 边缘 YUV 格式归一化：NV21 / YUYV422 / UYVY422 / YUV440P / YUV410P / YUV411P。
bool normalize_yuv8_frame(const AVFrame& frame, const YuvLayout& layout,
                          std::uint8_t* dst) noexcept {
  const std::uint32_t w = layout.width;
  const std::uint32_t h = layout.height;

  switch (frame.format) {
    case AV_PIX_FMT_NV21: {
      if (frame.data[0] == nullptr || frame.data[1] == nullptr) {
        return false;
      }
      copy_luma_plane(frame, w, h, dst);
      const std::size_t cw = (static_cast<std::size_t>(w) + 1U) / 2U;
      const std::size_t ch = (static_cast<std::size_t>(h) + 1U) / 2U;
      std::uint8_t* uv_dst = dst + layout.plane_sizes[0];
      for (std::size_t r = 0; r < ch; ++r) {
        const std::uint8_t* src_row =
            frame.data[1] + static_cast<std::ptrdiff_t>(r) * frame.linesize[1];
        std::uint8_t* dst_row = uv_dst + r * cw * 2U;
        for (std::size_t x = 0; x < cw; ++x) {
          dst_row[x * 2U + 0] = src_row[x * 2U + 1];  // U
          dst_row[x * 2U + 1] = src_row[x * 2U + 0];  // V
        }
      }
      return true;
    }

    case AV_PIX_FMT_YUYV422:
    case AV_PIX_FMT_UYVY422: {
      if (frame.data[0] == nullptr) {
        return false;
      }
      const bool uyvy = (frame.format == AV_PIX_FMT_UYVY422);
      const std::size_t cw = (static_cast<std::size_t>(w) + 1U) / 2U;
      std::uint8_t* y_dst = dst;
      std::uint8_t* u_dst = y_dst + layout.plane_sizes[0];
      std::uint8_t* v_dst = u_dst + layout.plane_sizes[1];
      for (std::uint32_t r = 0; r < h; ++r) {
        const std::uint8_t* src_row =
            frame.data[0] + static_cast<std::ptrdiff_t>(r) * frame.linesize[0];
        std::uint8_t* yr = y_dst + static_cast<std::size_t>(r) * w;
        std::uint8_t* ur = u_dst + static_cast<std::size_t>(r) * cw;
        std::uint8_t* vr = v_dst + static_cast<std::size_t>(r) * cw;
        for (std::size_t cx = 0; cx < cw; ++cx) {
          const std::uint8_t* mp = src_row + cx * 4U;
          const std::uint32_t x0 = static_cast<std::uint32_t>(cx * 2U);
          if (uyvy) {
            ur[cx] = mp[0];
            yr[x0] = mp[1];
            vr[cx] = mp[2];
            if (x0 + 1U < w) {
              yr[x0 + 1U] = mp[3];
            }
          } else {
            yr[x0] = mp[0];
            ur[cx] = mp[1];
            if (x0 + 1U < w) {
              yr[x0 + 1U] = mp[2];
            }
            vr[cx] = mp[3];
          }
        }
      }
      return true;
    }

    case AV_PIX_FMT_YUV440P:
    case AV_PIX_FMT_YUVJ440P: {
      if (frame.data[0] == nullptr || frame.data[1] == nullptr || frame.data[2] == nullptr) {
        return false;
      }
      copy_luma_plane(frame, w, h, dst);
      const std::uint32_t src_ch = (h + 1U) / 2U;
      std::uint8_t* u_dst = dst + layout.plane_sizes[0];
      std::uint8_t* v_dst = u_dst + layout.plane_sizes[1];
      for (std::uint32_t r = 0; r < h; ++r) {
        const std::uint32_t sr = std::min(r / 2U, src_ch - 1U);
        std::memcpy(u_dst + static_cast<std::size_t>(r) * w,
                    frame.data[1] + static_cast<std::ptrdiff_t>(sr) * frame.linesize[1], w);
        std::memcpy(v_dst + static_cast<std::size_t>(r) * w,
                    frame.data[2] + static_cast<std::ptrdiff_t>(sr) * frame.linesize[2], w);
      }
      return true;
    }

    case AV_PIX_FMT_YUV410P: {
      if (frame.data[0] == nullptr || frame.data[1] == nullptr || frame.data[2] == nullptr) {
        return false;
      }
      copy_luma_plane(frame, w, h, dst);
      const std::uint32_t dst_cw = (w + 1U) / 2U;
      const std::uint32_t dst_ch = (h + 1U) / 2U;
      const std::uint32_t src_cw = (w + 3U) / 4U;
      const std::uint32_t src_ch = (h + 3U) / 4U;
      std::uint8_t* u_dst = dst + layout.plane_sizes[0];
      std::uint8_t* v_dst = u_dst + layout.plane_sizes[1];
      for (std::uint32_t r = 0; r < dst_ch; ++r) {
        const std::uint32_t sr = std::min(r / 2U, src_ch - 1U);
        const std::uint8_t* su =
            frame.data[1] + static_cast<std::ptrdiff_t>(sr) * frame.linesize[1];
        const std::uint8_t* sv =
            frame.data[2] + static_cast<std::ptrdiff_t>(sr) * frame.linesize[2];
        std::uint8_t* du = u_dst + static_cast<std::size_t>(r) * dst_cw;
        std::uint8_t* dv = v_dst + static_cast<std::size_t>(r) * dst_cw;
        for (std::uint32_t x = 0; x < dst_cw; ++x) {
          const std::uint32_t sx = std::min(x / 2U, src_cw - 1U);
          du[x] = su[sx];
          dv[x] = sv[sx];
        }
      }
      return true;
    }

    case AV_PIX_FMT_YUV411P:
    case AV_PIX_FMT_YUVJ411P: {
      if (frame.data[0] == nullptr || frame.data[1] == nullptr || frame.data[2] == nullptr) {
        return false;
      }
      copy_luma_plane(frame, w, h, dst);
      const std::uint32_t dst_cw = (w + 1U) / 2U;
      const std::uint32_t src_cw = (w + 3U) / 4U;
      std::uint8_t* u_dst = dst + layout.plane_sizes[0];
      std::uint8_t* v_dst = u_dst + layout.plane_sizes[1];
      for (std::uint32_t r = 0; r < h; ++r) {
        const std::uint8_t* su =
            frame.data[1] + static_cast<std::ptrdiff_t>(r) * frame.linesize[1];
        const std::uint8_t* sv =
            frame.data[2] + static_cast<std::ptrdiff_t>(r) * frame.linesize[2];
        std::uint8_t* du = u_dst + static_cast<std::size_t>(r) * dst_cw;
        std::uint8_t* dv = v_dst + static_cast<std::size_t>(r) * dst_cw;
        for (std::uint32_t x = 0; x < dst_cw; ++x) {
          const std::uint32_t sx = std::min(x / 2U, src_cw - 1U);
          du[x] = su[sx];
          dv[x] = sv[sx];
        }
      }
      return true;
    }

    default:
      return false;
  }
}

// 8-bit RGB / Gray / PAL8 格式归一化为 RGBA8 或 BGRA8。
bool normalize_rgb8_or_gray_frame(const AVFrame& frame, const YuvLayout& layout,
                                  std::uint8_t* dst) noexcept {
  const std::uint32_t w = layout.width;
  const std::uint32_t h = layout.height;

  switch (frame.format) {
    case AV_PIX_FMT_RGB0:
    case AV_PIX_FMT_BGR0: {
      if (frame.data[0] == nullptr) {
        return false;
      }
      for (std::uint32_t r = 0; r < h; ++r) {
        const std::uint8_t* src_row =
            frame.data[0] + static_cast<std::ptrdiff_t>(r) * frame.linesize[0];
        std::uint8_t* dst_row = dst + static_cast<std::size_t>(r) * w * 4U;
        for (std::uint32_t x = 0; x < w; ++x) {
          dst_row[x * 4U + 0] = src_row[x * 4U + 0];
          dst_row[x * 4U + 1] = src_row[x * 4U + 1];
          dst_row[x * 4U + 2] = src_row[x * 4U + 2];
          dst_row[x * 4U + 3] = 255U;
        }
      }
      return true;
    }

    case AV_PIX_FMT_RGB24:
    case AV_PIX_FMT_BGR24: {
      if (frame.data[0] == nullptr) {
        return false;
      }
      for (std::uint32_t r = 0; r < h; ++r) {
        const std::uint8_t* src_row =
            frame.data[0] + static_cast<std::ptrdiff_t>(r) * frame.linesize[0];
        std::uint8_t* dst_row = dst + static_cast<std::size_t>(r) * w * 4U;
        for (std::uint32_t x = 0; x < w; ++x) {
          dst_row[x * 4U + 0] = src_row[x * 3U + 0];
          dst_row[x * 4U + 1] = src_row[x * 3U + 1];
          dst_row[x * 4U + 2] = src_row[x * 3U + 2];
          dst_row[x * 4U + 3] = 255U;
        }
      }
      return true;
    }

    case AV_PIX_FMT_ARGB:
    case AV_PIX_FMT_0RGB:
    case AV_PIX_FMT_ABGR:
    case AV_PIX_FMT_0BGR: {
      if (frame.data[0] == nullptr) {
        return false;
      }
      const bool opaque = (frame.format == AV_PIX_FMT_0RGB || frame.format == AV_PIX_FMT_0BGR);
      for (std::uint32_t r = 0; r < h; ++r) {
        const std::uint8_t* src_row =
            frame.data[0] + static_cast<std::ptrdiff_t>(r) * frame.linesize[0];
        std::uint8_t* dst_row = dst + static_cast<std::size_t>(r) * w * 4U;
        for (std::uint32_t x = 0; x < w; ++x) {
          dst_row[x * 4U + 0] = src_row[x * 4U + 1];
          dst_row[x * 4U + 1] = src_row[x * 4U + 2];
          dst_row[x * 4U + 2] = src_row[x * 4U + 3];
          dst_row[x * 4U + 3] = opaque ? 255U : src_row[x * 4U + 0];
        }
      }
      return true;
    }

    case AV_PIX_FMT_GBRP:
    case AV_PIX_FMT_GBRAP: {
      if (frame.data[0] == nullptr || frame.data[1] == nullptr || frame.data[2] == nullptr) {
        return false;
      }
      const bool has_a = (frame.format == AV_PIX_FMT_GBRAP && frame.data[3] != nullptr);
      for (std::uint32_t r = 0; r < h; ++r) {
        const std::uint8_t* g_row =
            frame.data[0] + static_cast<std::ptrdiff_t>(r) * frame.linesize[0];
        const std::uint8_t* b_row =
            frame.data[1] + static_cast<std::ptrdiff_t>(r) * frame.linesize[1];
        const std::uint8_t* r_row =
            frame.data[2] + static_cast<std::ptrdiff_t>(r) * frame.linesize[2];
        const std::uint8_t* a_row =
            has_a ? (frame.data[3] + static_cast<std::ptrdiff_t>(r) * frame.linesize[3]) : nullptr;
        std::uint8_t* dst_row = dst + static_cast<std::size_t>(r) * w * 4U;
        for (std::uint32_t x = 0; x < w; ++x) {
          dst_row[x * 4U + 0] = r_row[x];
          dst_row[x * 4U + 1] = g_row[x];
          dst_row[x * 4U + 2] = b_row[x];
          dst_row[x * 4U + 3] = a_row != nullptr ? a_row[x] : 255U;
        }
      }
      return true;
    }

    case AV_PIX_FMT_GRAY8: {
      if (frame.data[0] == nullptr) {
        return false;
      }
      for (std::uint32_t r = 0; r < h; ++r) {
        const std::uint8_t* src_row =
            frame.data[0] + static_cast<std::ptrdiff_t>(r) * frame.linesize[0];
        std::uint8_t* dst_row = dst + static_cast<std::size_t>(r) * w * 4U;
        for (std::uint32_t x = 0; x < w; ++x) {
          const std::uint8_t y = src_row[x];
          dst_row[x * 4U + 0] = y;
          dst_row[x * 4U + 1] = y;
          dst_row[x * 4U + 2] = y;
          dst_row[x * 4U + 3] = 255U;
        }
      }
      return true;
    }

    case AV_PIX_FMT_YA8: {
      if (frame.data[0] == nullptr) {
        return false;
      }
      for (std::uint32_t r = 0; r < h; ++r) {
        const std::uint8_t* src_row =
            frame.data[0] + static_cast<std::ptrdiff_t>(r) * frame.linesize[0];
        std::uint8_t* dst_row = dst + static_cast<std::size_t>(r) * w * 4U;
        for (std::uint32_t x = 0; x < w; ++x) {
          const std::uint8_t y = src_row[x * 2U + 0];
          const std::uint8_t a = src_row[x * 2U + 1];
          dst_row[x * 4U + 0] = y;
          dst_row[x * 4U + 1] = y;
          dst_row[x * 4U + 2] = y;
          dst_row[x * 4U + 3] = a;
        }
      }
      return true;
    }

    case AV_PIX_FMT_PAL8: {
      if (frame.data[0] == nullptr || frame.data[1] == nullptr) {
        return false;
      }
      std::uint32_t palette[256] = {};
      std::memcpy(palette, frame.data[1], sizeof(palette));
      for (std::uint32_t r = 0; r < h; ++r) {
        const std::uint8_t* src_row =
            frame.data[0] + static_cast<std::ptrdiff_t>(r) * frame.linesize[0];
        std::uint8_t* dst_row = dst + static_cast<std::size_t>(r) * w * 4U;
        for (std::uint32_t x = 0; x < w; ++x) {
          const std::uint32_t entry = palette[src_row[x]];
          dst_row[x * 4U + 0] = static_cast<std::uint8_t>((entry >> 16U) & 0xFFU);  // R
          dst_row[x * 4U + 1] = static_cast<std::uint8_t>((entry >> 8U) & 0xFFU);   // G
          dst_row[x * 4U + 2] = static_cast<std::uint8_t>(entry & 0xFFU);           // B
          dst_row[x * 4U + 3] = static_cast<std::uint8_t>((entry >> 24U) & 0xFFU);  // A
        }
      }
      return true;
    }

    default:
      return false;
  }
}

// 10/12/16-bit 高位深 YUV / P210 / P410 / Gray 格式高精度归一化到 10-bit 平面布局。
bool normalize_high_bit_depth_frame(const AVFrame& frame, const YuvLayout& layout,
                                    std::uint8_t* dst) noexcept {
  const std::uint32_t w = layout.width;
  const std::uint32_t h = layout.height;

  switch (frame.format) {
    case AV_PIX_FMT_YUV420P12LE:
    case AV_PIX_FMT_YUV422P12LE:
    case AV_PIX_FMT_YUV444P12LE:
    case AV_PIX_FMT_YUVA422P12LE:
    case AV_PIX_FMT_YUVA444P12LE:
    case AV_PIX_FMT_YUV420P16LE:
    case AV_PIX_FMT_YUV422P16LE:
    case AV_PIX_FMT_YUV444P16LE:
    case AV_PIX_FMT_YUVA420P16LE:
    case AV_PIX_FMT_YUVA422P16LE:
    case AV_PIX_FMT_YUVA444P16LE:
    case AV_PIX_FMT_YUV420P10BE:
    case AV_PIX_FMT_YUV422P10BE:
    case AV_PIX_FMT_YUV444P10BE: {
      const bool is_be = (frame.format == AV_PIX_FMT_YUV420P10BE ||
                          frame.format == AV_PIX_FMT_YUV422P10BE ||
                          frame.format == AV_PIX_FMT_YUV444P10BE);
      const bool is_12 = (frame.format == AV_PIX_FMT_YUV420P12LE ||
                          frame.format == AV_PIX_FMT_YUV422P12LE ||
                          frame.format == AV_PIX_FMT_YUV444P12LE ||
                          frame.format == AV_PIX_FMT_YUVA422P12LE ||
                          frame.format == AV_PIX_FMT_YUVA444P12LE);
      const std::uint32_t shift = is_be ? 0U : (is_12 ? 2U : 6U);
      const std::uint32_t round_bias = shift > 0U ? (1U << (shift - 1U)) : 0U;
      const bool has_a = (layout.plane_sizes.size() == 4U);
      const bool full_x = (layout.format == YuvFormat::yuv444p10le ||
                           layout.format == YuvFormat::yuva444p10le);
      const bool half_y = (layout.format == YuvFormat::yuv420p10le ||
                           layout.format == YuvFormat::yuva420p10le);
      const std::uint32_t cw = full_x ? w : (w + 1U) / 2U;
      const std::uint32_t ch = half_y ? (h + 1U) / 2U : h;
      const std::size_t planes = has_a ? 4U : 3U;
      std::size_t offset = 0;
      for (std::size_t p = 0; p < planes; ++p) {
        if (frame.data[p] == nullptr) {
          return false;
        }
        const std::uint32_t pw = (p == 0 || p == 3) ? w : cw;
        const std::uint32_t ph = (p == 0 || p == 3) ? h : ch;
        auto* plane_dst = reinterpret_cast<std::uint16_t*>(dst + offset);
        for (std::uint32_t r = 0; r < ph; ++r) {
          const std::uint8_t* src_row =
              frame.data[p] + static_cast<std::ptrdiff_t>(r) * frame.linesize[p];
          std::uint16_t* dst_row = plane_dst + static_cast<std::size_t>(r) * pw;
          if (is_be) {
            for (std::uint32_t x = 0; x < pw; ++x) {
              const std::uint16_t v =
                  static_cast<std::uint16_t>((static_cast<std::uint16_t>(src_row[x * 2U]) << 8U) |
                                             src_row[x * 2U + 1U]);
              dst_row[x] = std::min<std::uint16_t>(v, 1023U);
            }
          } else {
            const auto* src16 = reinterpret_cast<const std::uint16_t*>(src_row);
            for (std::uint32_t x = 0; x < pw; ++x) {
              const std::uint32_t v = (static_cast<std::uint32_t>(src16[x]) + round_bias) >> shift;
              dst_row[x] = static_cast<std::uint16_t>(std::min<std::uint32_t>(v, 1023U));
            }
          }
        }
        offset += layout.plane_sizes[p];
      }
      return true;
    }

    case AV_PIX_FMT_P210LE:
    case AV_PIX_FMT_P410LE: {
      if (frame.data[0] == nullptr || frame.data[1] == nullptr) {
        return false;
      }
      const bool full_x = (frame.format == AV_PIX_FMT_P410LE);
      const std::uint32_t cw = full_x ? w : (w + 1U) / 2U;
      auto* y_dst = reinterpret_cast<std::uint16_t*>(dst);
      auto* u_dst = reinterpret_cast<std::uint16_t*>(dst + layout.plane_sizes[0]);
      auto* v_dst =
          reinterpret_cast<std::uint16_t*>(dst + layout.plane_sizes[0] + layout.plane_sizes[1]);
      for (std::uint32_t r = 0; r < h; ++r) {
        const auto* sy = reinterpret_cast<const std::uint16_t*>(
            frame.data[0] + static_cast<std::ptrdiff_t>(r) * frame.linesize[0]);
        std::uint16_t* dy = y_dst + static_cast<std::size_t>(r) * w;
        for (std::uint32_t x = 0; x < w; ++x) {
          dy[x] = static_cast<std::uint16_t>(sy[x] >> 6U);
        }
        const auto* suv = reinterpret_cast<const std::uint16_t*>(
            frame.data[1] + static_cast<std::ptrdiff_t>(r) * frame.linesize[1]);
        std::uint16_t* du = u_dst + static_cast<std::size_t>(r) * cw;
        std::uint16_t* dv = v_dst + static_cast<std::size_t>(r) * cw;
        for (std::uint32_t x = 0; x < cw; ++x) {
          du[x] = static_cast<std::uint16_t>(suv[x * 2U + 0U] >> 6U);
          dv[x] = static_cast<std::uint16_t>(suv[x * 2U + 1U] >> 6U);
        }
      }
      return true;
    }

    case AV_PIX_FMT_GRAY10LE:
    case AV_PIX_FMT_GRAY12LE:
    case AV_PIX_FMT_GRAY16LE: {
      if (frame.data[0] == nullptr) {
        return false;
      }
      const std::uint32_t shift = (frame.format == AV_PIX_FMT_GRAY10LE)
                                      ? 0U
                                      : ((frame.format == AV_PIX_FMT_GRAY12LE) ? 2U : 6U);
      auto* y_dst = reinterpret_cast<std::uint16_t*>(dst);
      for (std::uint32_t r = 0; r < h; ++r) {
        const auto* sy = reinterpret_cast<const std::uint16_t*>(
            frame.data[0] + static_cast<std::ptrdiff_t>(r) * frame.linesize[0]);
        std::uint16_t* dy = y_dst + static_cast<std::size_t>(r) * w;
        for (std::uint32_t x = 0; x < w; ++x) {
          dy[x] = static_cast<std::uint16_t>(std::min<std::uint32_t>(sy[x] >> shift, 1023U));
        }
      }
      const std::size_t c_samples = (layout.plane_sizes[1] + layout.plane_sizes[2]) / 2U;
      auto* c_dst = reinterpret_cast<std::uint16_t*>(dst + layout.plane_sizes[0]);
      std::fill(c_dst, c_dst + c_samples, static_cast<std::uint16_t>(512U));
      return true;
    }

    default:
      return false;
  }
}

}  // namespace

bool map_direct_av_format(int format, YuvFormat& out) noexcept {
  switch (format) {
    case AV_PIX_FMT_YUV420P:
    case AV_PIX_FMT_YUVJ420P:
      out = YuvFormat::yuv420p;
      return true;
    case AV_PIX_FMT_YUV420P10LE:
      out = YuvFormat::yuv420p10le;
      return true;
    case AV_PIX_FMT_YUV422P:
    case AV_PIX_FMT_YUVJ422P:
      out = YuvFormat::yuv422p;
      return true;
    case AV_PIX_FMT_YUV422P10LE:
      out = YuvFormat::yuv422p10le;
      return true;
    case AV_PIX_FMT_YUV444P:
    case AV_PIX_FMT_YUVJ444P:
      out = YuvFormat::yuv444p;
      return true;
    case AV_PIX_FMT_YUV444P10LE:
      out = YuvFormat::yuv444p10le;
      return true;
    case AV_PIX_FMT_NV12:
      out = YuvFormat::nv12;
      return true;
    case AV_PIX_FMT_P010LE:
    case AV_PIX_FMT_P016LE:
      out = YuvFormat::p010;
      return true;
    case AV_PIX_FMT_YUVA420P:
      out = YuvFormat::yuva420p;
      return true;
    case AV_PIX_FMT_YUVA420P10LE:
      out = YuvFormat::yuva420p10le;
      return true;
    case AV_PIX_FMT_YUVA422P:
      out = YuvFormat::yuva422p;
      return true;
    case AV_PIX_FMT_YUVA422P10LE:
      out = YuvFormat::yuva422p10le;
      return true;
    case AV_PIX_FMT_YUVA444P:
      out = YuvFormat::yuva444p;
      return true;
    case AV_PIX_FMT_YUVA444P10LE:
      out = YuvFormat::yuva444p10le;
      return true;
    case AV_PIX_FMT_RGBA:
      out = YuvFormat::rgba8;
      return true;
    case AV_PIX_FMT_BGRA:
      out = YuvFormat::bgra8;
      return true;
    default:
      return false;
  }
}

bool map_normalized_av_format(int format, YuvFormat& out) noexcept {
  if (map_direct_av_format(format, out)) {
    return true;
  }
  switch (format) {
    case AV_PIX_FMT_NV21:
      out = YuvFormat::nv12;
      return true;
    case AV_PIX_FMT_YUYV422:
    case AV_PIX_FMT_UYVY422:
    case AV_PIX_FMT_YUV411P:
    case AV_PIX_FMT_YUVJ411P:
      out = YuvFormat::yuv422p;
      return true;
    case AV_PIX_FMT_YUV440P:
    case AV_PIX_FMT_YUVJ440P:
      out = YuvFormat::yuv444p;
      return true;
    case AV_PIX_FMT_YUV410P:
      out = YuvFormat::yuv420p;
      return true;
    case AV_PIX_FMT_YUV420P12LE:
    case AV_PIX_FMT_YUV420P16LE:
    case AV_PIX_FMT_YUV420P10BE:
    case AV_PIX_FMT_GRAY10LE:
    case AV_PIX_FMT_GRAY12LE:
    case AV_PIX_FMT_GRAY16LE:
      out = YuvFormat::yuv420p10le;
      return true;
    case AV_PIX_FMT_YUV422P12LE:
    case AV_PIX_FMT_YUV422P16LE:
    case AV_PIX_FMT_YUV422P10BE:
    case AV_PIX_FMT_P210LE:
      out = YuvFormat::yuv422p10le;
      return true;
    case AV_PIX_FMT_YUV444P12LE:
    case AV_PIX_FMT_YUV444P16LE:
    case AV_PIX_FMT_YUV444P10BE:
    case AV_PIX_FMT_P410LE:
      out = YuvFormat::yuv444p10le;
      return true;
    case AV_PIX_FMT_YUVA420P16LE:
      out = YuvFormat::yuva420p10le;
      return true;
    case AV_PIX_FMT_YUVA422P12LE:
    case AV_PIX_FMT_YUVA422P16LE:
      out = YuvFormat::yuva422p10le;
      return true;
    case AV_PIX_FMT_YUVA444P12LE:
    case AV_PIX_FMT_YUVA444P16LE:
      out = YuvFormat::yuva444p10le;
      return true;
    case AV_PIX_FMT_RGB0:
    case AV_PIX_FMT_RGB24:
    case AV_PIX_FMT_ARGB:
    case AV_PIX_FMT_0RGB:
    case AV_PIX_FMT_GBRP:
    case AV_PIX_FMT_GBRAP:
    case AV_PIX_FMT_GRAY8:
    case AV_PIX_FMT_YA8:
    case AV_PIX_FMT_PAL8:
      out = YuvFormat::rgba8;
      return true;
    case AV_PIX_FMT_BGR0:
    case AV_PIX_FMT_BGR24:
    case AV_PIX_FMT_ABGR:
    case AV_PIX_FMT_0BGR:
      out = YuvFormat::bgra8;
      return true;
    default:
      return false;
  }
}

bool is_rgb_output_format(YuvFormat format) noexcept {
  return format == YuvFormat::rgba8 || format == YuvFormat::bgra8;
}

bool is_10bit_output_format(YuvFormat format) noexcept {
  return format == YuvFormat::p010 || format == YuvFormat::yuv420p10le ||
         format == YuvFormat::yuv422p10le || format == YuvFormat::yuv444p10le ||
         format == YuvFormat::yuva420p10le || format == YuvFormat::yuva422p10le ||
         format == YuvFormat::yuva444p10le;
}

bool is_alpha_av_format(int format) noexcept {
  switch (format) {
    case AV_PIX_FMT_YUVA420P:
    case AV_PIX_FMT_YUVA422P:
    case AV_PIX_FMT_YUVA444P:
    case AV_PIX_FMT_YUVA420P10LE:
    case AV_PIX_FMT_YUVA422P10LE:
    case AV_PIX_FMT_YUVA444P10LE:
    case AV_PIX_FMT_YUVA422P12LE:
    case AV_PIX_FMT_YUVA444P12LE:
    case AV_PIX_FMT_YUVA420P16LE:
    case AV_PIX_FMT_YUVA422P16LE:
    case AV_PIX_FMT_YUVA444P16LE:
    case AV_PIX_FMT_RGBA:
    case AV_PIX_FMT_BGRA:
    case AV_PIX_FMT_ARGB:
    case AV_PIX_FMT_ABGR:
    case AV_PIX_FMT_GBRAP:
    case AV_PIX_FMT_YA8:
    case AV_PIX_FMT_PAL8:
      return true;
    default:
      return false;
  }
}

AVPixelFormat av_format_of(YuvFormat format) noexcept {
  switch (format) {
    case YuvFormat::yuv420p:
      return AV_PIX_FMT_YUV420P;
    case YuvFormat::yuv420p10le:
      return AV_PIX_FMT_YUV420P10LE;
    case YuvFormat::yuv422p:
      return AV_PIX_FMT_YUV422P;
    case YuvFormat::yuv422p10le:
      return AV_PIX_FMT_YUV422P10LE;
    case YuvFormat::yuv444p:
      return AV_PIX_FMT_YUV444P;
    case YuvFormat::yuv444p10le:
      return AV_PIX_FMT_YUV444P10LE;
    case YuvFormat::nv12:
      return AV_PIX_FMT_NV12;
    case YuvFormat::p010:
      return AV_PIX_FMT_P010LE;
    case YuvFormat::yuva420p:
      return AV_PIX_FMT_YUVA420P;
    case YuvFormat::yuva420p10le:
      return AV_PIX_FMT_YUVA420P10LE;
    case YuvFormat::yuva422p:
      return AV_PIX_FMT_YUVA422P;
    case YuvFormat::yuva422p10le:
      return AV_PIX_FMT_YUVA422P10LE;
    case YuvFormat::yuva444p:
      return AV_PIX_FMT_YUVA444P;
    case YuvFormat::yuva444p10le:
      return AV_PIX_FMT_YUVA444P10LE;
    case YuvFormat::rgba8:
      return AV_PIX_FMT_RGBA;
    case YuvFormat::bgra8:
      return AV_PIX_FMT_BGRA;
  }
  return AV_PIX_FMT_NONE;
}

hal::DecodedPixelFormat decoded_pixel_format_of(YuvFormat format) noexcept {
  switch (format) {
    case YuvFormat::yuv420p:
      return hal::DecodedPixelFormat::yuv420p;
    case YuvFormat::yuv422p:
      return hal::DecodedPixelFormat::yuv422p;
    case YuvFormat::yuv444p:
      return hal::DecodedPixelFormat::yuv444p;
    case YuvFormat::nv12:
      return hal::DecodedPixelFormat::nv12;
    case YuvFormat::p010:
      return hal::DecodedPixelFormat::p010;
    case YuvFormat::yuv420p10le:
      return hal::DecodedPixelFormat::yuv420p10le;
    case YuvFormat::yuv422p10le:
      return hal::DecodedPixelFormat::yuv422p10le;
    case YuvFormat::yuv444p10le:
      return hal::DecodedPixelFormat::yuv444p10le;
    case YuvFormat::yuva420p:
      return hal::DecodedPixelFormat::yuva420p;
    case YuvFormat::yuva422p:
      return hal::DecodedPixelFormat::yuva422p;
    case YuvFormat::yuva444p:
      return hal::DecodedPixelFormat::yuva444p;
    case YuvFormat::yuva420p10le:
      return hal::DecodedPixelFormat::yuva420p10le;
    case YuvFormat::yuva422p10le:
      return hal::DecodedPixelFormat::yuva422p10le;
    case YuvFormat::yuva444p10le:
      return hal::DecodedPixelFormat::yuva444p10le;
    case YuvFormat::rgba8:
      return hal::DecodedPixelFormat::rgba8;
    case YuvFormat::bgra8:
      return hal::DecodedPixelFormat::bgra8;
  }
  return hal::DecodedPixelFormat::unknown;
}

AVPixelFormat select_supported_pixel_format(AVCodecContext* /*context*/,
                                            const AVPixelFormat* formats) {
  AVPixelFormat normalized_candidate = AV_PIX_FMT_NONE;
  for (const AVPixelFormat* candidate = formats; *candidate != AV_PIX_FMT_NONE; ++candidate) {
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(*candidate);
    if (desc != nullptr && (desc->flags & AV_PIX_FMT_FLAG_HWACCEL) != 0) {
      continue;
    }
    YuvFormat mapped = YuvFormat::yuv420p;
    if (map_direct_av_format(*candidate, mapped)) {
      return *candidate;
    }
    if (normalized_candidate == AV_PIX_FMT_NONE && map_normalized_av_format(*candidate, mapped)) {
      normalized_candidate = *candidate;
    }
  }
  return normalized_candidate;
}

void copy_planes(const AVFrame& frame, const YuvLayout& layout, const int (&linesizes)[4],
                 std::uint8_t* destination) noexcept {
  std::size_t offset = 0;
  for (std::size_t plane = 0; plane < layout.plane_sizes.size(); ++plane) {
    const int row_bytes = linesizes[plane];
    if (row_bytes <= 0 || frame.data[plane] == nullptr) {
      return;
    }
    if (frame.linesize[plane] == row_bytes) {
      std::memcpy(destination + offset, frame.data[plane], layout.plane_sizes[plane]);
    } else {
      const std::size_t rows =
          layout.plane_sizes[plane] / static_cast<std::size_t>(row_bytes);
      for (std::size_t row = 0; row < rows; ++row) {
        std::memcpy(destination + offset + row * static_cast<std::size_t>(row_bytes),
                    frame.data[plane] + static_cast<std::ptrdiff_t>(row) * frame.linesize[plane],
                    static_cast<std::size_t>(row_bytes));
      }
    }
    offset += layout.plane_sizes[plane];
  }
}

bool normalize_frame_to_layout(const AVFrame& frame, const YuvLayout& layout,
                               std::uint8_t* dst) noexcept {
  if (layout.width == 0 || layout.height == 0 || dst == nullptr) {
    return false;
  }
  return normalize_yuv8_frame(frame, layout, dst) ||
         normalize_rgb8_or_gray_frame(frame, layout, dst) ||
         normalize_high_bit_depth_frame(frame, layout, dst);
}

YuvLayout make_yuv_layout(YuvFormat format, std::uint32_t width, std::uint32_t height) {
  YuvLayout layout;
  layout.width = width;
  layout.height = height;
  layout.format = format;
  layout.bytes_per_sample = is_10bit_output_format(format) ? 2 : 1;
  if (width == 0 || height == 0) {
    return layout;
  }

  const AVPixelFormat av_format = av_format_of(format);
  if (av_format == AV_PIX_FMT_NONE) {
    return layout;
  }
  int linesizes[4] = {};
  if (av_image_fill_linesizes(linesizes, av_format, static_cast<int>(width)) < 0) {
    return layout;
  }
  // 用紧凑行宽算平面大小，即去掉行对齐填充后的排布。
  const std::ptrdiff_t strides[4] = {linesizes[0], linesizes[1], linesizes[2], linesizes[3]};
  std::size_t sizes[4] = {};
  if (av_image_fill_plane_sizes(sizes, av_format, static_cast<int>(height), strides) < 0) {
    return layout;
  }
  for (int plane = 0; plane < 4; ++plane) {
    if (sizes[plane] == 0) {
      break;
    }
    layout.plane_sizes.push_back(sizes[plane]);
  }
  return layout;
}

}  // namespace yacut::ffmpeg
