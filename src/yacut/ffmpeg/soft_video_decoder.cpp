// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/ffmpeg/soft_video_decoder.hpp"
#include "yacut/ffmpeg/color_mapping.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <deque>
#include <limits>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "yacut/core/runtime/buffer_pool.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>
}

namespace yacut::ffmpeg {
namespace {

constexpr AVRational kNanosecondsTimeBase{1, 1'000'000'000};
constexpr std::uint32_t kMaxDimension = 8192;

std::string error_text(int error) {
  char buffer[AV_ERROR_MAX_STRING_SIZE] = {};
  av_strerror(error, buffer, sizeof(buffer));
  return std::string(buffer);
}

std::string to_lower_ascii(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char ch : text) {
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  return out;
}

bool is_nalu_codec(AVCodecID id) noexcept {
  return id == AV_CODEC_ID_H264 || id == AV_CODEC_ID_HEVC;
}

bool is_webp_anim_codec(std::string_view name) noexcept {
  return to_lower_ascii(name) == "webp_anim";
}

// 通用视频解码器解析：
// - AV1 优先 libdav1d（BSD-2，高吞吐）；
// - 带 Alpha 的 VP9 / VP8 优先 libvpx-vp9 / libvpx（FFmpeg 原生 vp9/vp8 不解 WebM BlockAdditional Alpha）；
// - 支持 H.264 / HEVC / AV1 / VP9 / VP8 / MJPEG / MPEG-4 / MPEG-2 / MPEG-1 / WMV1-3 / VC-1 / H.266(VVC) / GIF 等；
// - 未知名称回退 avcodec_find_decoder_by_name。
const AVCodec* find_soft_video_decoder(std::string_view name, bool has_alpha) noexcept {
  if (name.empty()) {
    return nullptr;
  }
  const std::string lower = to_lower_ascii(name);

  if (lower == "h264" || lower == "avc" || lower == "avc1") {
    return avcodec_find_decoder(AV_CODEC_ID_H264);
  }
  if (lower == "hevc" || lower == "h265" || lower == "hvc1" || lower == "hev1") {
    return avcodec_find_decoder(AV_CODEC_ID_HEVC);
  }
  if (lower == "av1" || lower == "av01") {
    if (const AVCodec* dav1d = avcodec_find_decoder_by_name("libdav1d"); dav1d != nullptr) {
      return dav1d;
    }
    return avcodec_find_decoder(AV_CODEC_ID_AV1);
  }
  if (lower == "vp9" || lower == "vp09") {
    if (has_alpha) {
      if (const AVCodec* vpx9 = avcodec_find_decoder_by_name("libvpx-vp9"); vpx9 != nullptr) {
        return vpx9;
      }
    }
    if (const AVCodec* native = avcodec_find_decoder(AV_CODEC_ID_VP9); native != nullptr) {
      return native;
    }
    return avcodec_find_decoder_by_name("libvpx-vp9");
  }
  if (lower == "vp8" || lower == "vp08") {
    if (has_alpha) {
      if (const AVCodec* vpx8 = avcodec_find_decoder_by_name("libvpx"); vpx8 != nullptr) {
        return vpx8;
      }
    }
    if (const AVCodec* native = avcodec_find_decoder(AV_CODEC_ID_VP8); native != nullptr) {
      return native;
    }
    return avcodec_find_decoder_by_name("libvpx");
  }
  if (lower == "mjpeg" || lower == "mjpg" || lower == "jpeg") {
    return avcodec_find_decoder(AV_CODEC_ID_MJPEG);
  }
  if (lower == "mpeg4" || lower == "mp4v" || lower == "divx" || lower == "xvid") {
    return avcodec_find_decoder(AV_CODEC_ID_MPEG4);
  }
  if (lower == "mpeg2video" || lower == "mpeg2" || lower == "mpg2") {
    return avcodec_find_decoder(AV_CODEC_ID_MPEG2VIDEO);
  }
  if (lower == "mpeg1video" || lower == "mpeg1") {
    return avcodec_find_decoder(AV_CODEC_ID_MPEG1VIDEO);
  }
  if (lower == "wmv3") {
    return avcodec_find_decoder(AV_CODEC_ID_WMV3);
  }
  if (lower == "wmv2") {
    return avcodec_find_decoder(AV_CODEC_ID_WMV2);
  }
  if (lower == "wmv1") {
    return avcodec_find_decoder(AV_CODEC_ID_WMV1);
  }
  if (lower == "vc1" || lower == "wvc1") {
    return avcodec_find_decoder(AV_CODEC_ID_VC1);
  }
  if (lower == "vvc" || lower == "h266" || lower == "vvc1" || lower == "vvi1") {
    return avcodec_find_decoder_by_name("vvc");
  }
  if (lower == "prores" || lower == "prores_ks" || lower == "apch" || lower == "apcn" ||
      lower == "apcs" || lower == "apco" || lower == "ap4h" || lower == "ap4x") {
    return avcodec_find_decoder(AV_CODEC_ID_PRORES);
  }
  if (lower == "gif") {
    return avcodec_find_decoder(AV_CODEC_ID_GIF);
  }
  if (lower == "apng") {
    return avcodec_find_decoder(AV_CODEC_ID_APNG);
  }
  if (lower == "theora") {
    return avcodec_find_decoder(AV_CODEC_ID_THEORA);
  }
  if (lower == "flv1" || lower == "flv") {
    return avcodec_find_decoder(AV_CODEC_ID_FLV1);
  }
  if (lower == "h263") {
    return avcodec_find_decoder(AV_CODEC_ID_H263);
  }
  if (lower == "msmpeg4v3" || lower == "msmpeg4") {
    return avcodec_find_decoder(AV_CODEC_ID_MSMPEG4V3);
  }
  if (lower == "msmpeg4v2") {
    return avcodec_find_decoder(AV_CODEC_ID_MSMPEG4V2);
  }
  if (lower == "msmpeg4v1") {
    return avcodec_find_decoder(AV_CODEC_ID_MSMPEG4V1);
  }

  if (const AVCodec* by_name = avcodec_find_decoder_by_name(lower.c_str());
      by_name != nullptr && by_name->type == AVMEDIA_TYPE_VIDEO) {
    return by_name;
  }
  return nullptr;
}

// 是否可直接拷贝平面（零转换）；YUVJ* 与对应 YUV* 字节布局一致，范围由 ColorInfo::range=full 携带。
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

// 将非直通 8-bit 及 10/12/16-bit 边缘格式高精度归一化到核心原生格式（零 libswscale 依赖）。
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

// get_format 回调：优先挑选零转换软解格式（原生保留 10-bit 精度不降级），
// 其次挑选支持纯 C++ 高精度归一化的格式；跳过所有 HWACCEL 表面。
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

// 把参数集按 AnnexB 起始码拼成 extradata；调用方在 configure 返回后可释放原始字节。
bool attach_annexb_extradata(AVCodecContext& context,
                             const std::vector<std::span<const std::uint8_t>>& sets) {
  std::size_t total = 0;
  for (const auto& set : sets) {
    total += 4 + set.size();
  }
  if (total == 0) {
    return true;
  }
  auto* buffer = static_cast<std::uint8_t*>(av_mallocz(total + AV_INPUT_BUFFER_PADDING_SIZE));
  if (buffer == nullptr) {
    return false;
  }
  std::size_t offset = 0;
  for (const auto& set : sets) {
    buffer[offset++] = 0;
    buffer[offset++] = 0;
    buffer[offset++] = 0;
    buffer[offset++] = 1;
    if (!set.empty()) {
      std::memcpy(buffer + offset, set.data(), set.size());
      offset += set.size();
    }
  }
  av_freep(&context.extradata);
  context.extradata = buffer;
  context.extradata_size = static_cast<int>(total);
  return true;
}

bool attach_raw_extradata(AVCodecContext& context, std::span<const std::uint8_t> bytes) {
  if (bytes.empty()) {
    return true;
  }
  auto* buffer =
      static_cast<std::uint8_t*>(av_mallocz(bytes.size() + AV_INPUT_BUFFER_PADDING_SIZE));
  if (buffer == nullptr) {
    return false;
  }
  std::memcpy(buffer, bytes.data(), bytes.size());
  av_freep(&context.extradata);
  context.extradata = buffer;
  context.extradata_size = static_cast<int>(bytes.size());
  return true;
}

// 长度前缀（AVCC/HVCC）→ 起始码，直接写入目标缓冲。
bool avcc_to_annexb_into(std::span<const std::uint8_t> input, std::uint8_t* out) noexcept {
  std::size_t position = 0;
  while (position < input.size()) {
    if (input.size() - position < 4) {
      return false;
    }
    const std::size_t length = (static_cast<std::size_t>(input[position]) << 24) |
                               (static_cast<std::size_t>(input[position + 1]) << 16) |
                               (static_cast<std::size_t>(input[position + 2]) << 8) |
                               static_cast<std::size_t>(input[position + 3]);
    position += 4;
    if (length == 0 || length > input.size() - position) {
      return false;
    }
    position += length;
  }

  position = 0;
  while (position < input.size()) {
    const std::size_t length = (static_cast<std::size_t>(input[position]) << 24) |
                               (static_cast<std::size_t>(input[position + 1]) << 16) |
                               (static_cast<std::size_t>(input[position + 2]) << 8) |
                               static_cast<std::size_t>(input[position + 3]);
    out[position] = 0;
    out[position + 1] = 0;
    out[position + 2] = 0;
    out[position + 3] = 1;
    position += 4;
    std::memcpy(out + position, input.data() + position, length);
    position += length;
  }
  return true;
}

struct AvPacketDeleter {
  void operator()(AVPacket* pkt) const noexcept {
    if (pkt != nullptr) {
      av_packet_free(&pkt);
    }
  }
};
using AvPacketPtr = std::unique_ptr<AVPacket, AvPacketDeleter>;

bool attach_packet_side_data(AVPacket* dst, const std::vector<hal::OwnedSideData>& entries) {
  for (const hal::OwnedSideData& entry : entries) {
    if (entry.data.empty()) {
      continue;
    }
    AVPacketSideDataType av_type = AV_PKT_DATA_NB;
    if (entry.type == hal::SideDataType::matroska_block_additional) {
      av_type = AV_PKT_DATA_MATROSKA_BLOCKADDITIONAL;
    } else {
      continue;
    }
    std::uint8_t* dst_buf = av_packet_new_side_data(dst, av_type, entry.data.size());
    if (dst_buf == nullptr) {
      return false;
    }
    std::memcpy(dst_buf, entry.data.data(), entry.data.size());
  }
  return true;
}

// 拷贝直通平面并去掉 AVFrame::linesize 行对齐填充；无填充时按整平面一次 memcpy。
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

void copy_luma_plane(const AVFrame& frame, std::uint32_t width, std::uint32_t height,
                     std::uint8_t* dst_y) noexcept {
  for (std::uint32_t y = 0; y < height; ++y) {
    std::memcpy(dst_y + static_cast<std::size_t>(y) * width,
                frame.data[0] + static_cast<std::ptrdiff_t>(y) * frame.linesize[0], width);
  }
}

// 将非直通 8-bit 像素格式无损转换为目标核心格式（零 libswscale）。
bool normalize_frame_to_layout(const AVFrame& frame, const YuvLayout& layout,
                               std::uint8_t* dst) noexcept {
  const std::uint32_t w = layout.width;
  const std::uint32_t h = layout.height;
  if (w == 0 || h == 0 || dst == nullptr) {
    return false;
  }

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

}  // namespace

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

class FFmpegSoftVideoDecoder::Impl {
 public:
  explicit Impl(SoftDecoderOptions options) : options_(std::move(options)) {}
  ~Impl() { reset_session(); }

  hal::DecoderCapabilities capabilities() const noexcept {
    return hal::DecoderCapabilities{
        .codec = "h264",
        .max_width = kMaxDimension,
        .max_height = kMaxDimension,
        .max_session_count = 16,
        .supports_adaptive_resolution = true,
        .hardware_accelerated = false,
    };
  }

  bool supports_codec(std::string_view codec) const noexcept {
    return is_webp_anim_codec(codec) || find_soft_video_decoder(codec, false) != nullptr;
  }

  core::Status configure(const hal::DecoderConfig& config) {
    if (config.width == 0 || config.height == 0) {
      return core::ErrorCode::invalid_argument;
    }
    if (is_webp_anim_codec(config.selected_capabilities.codec)) {
      reset_session();
      const YuvLayout current = make_yuv_layout(YuvFormat::rgba8, config.width, config.height);
      if (current.width == 0 || current.height == 0 || current.plane_sizes.empty()) {
        return core::ErrorCode::decode_failed;
      }
      is_raw_rgba_anim_ = true;
      is_nalu_codec_ = false;
      has_parameter_sets_ = true;
      output_color_ = hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::srgb,
                                     hal::MatrixCoefficients::identity, hal::ColorRange::full,
                                     hal::BitDepth::bit8, hal::AlphaMode::straight};
      layout_ = current;
      pool_ = std::make_unique<core::FrameBufferPool>(
          core::byte_buffer_traits(layout_->total_bytes()), 16);
      configured_ = true;
      return {};
    }
    const AVCodec* codec =
        find_soft_video_decoder(config.selected_capabilities.codec, config.has_alpha);
    if (codec == nullptr) {
      return core::ErrorCode::unsupported_format;
    }
    const bool nalu_stream = is_nalu_codec(codec->id);
    if (nalu_stream && options_.strict_parameter_sets && config.parameter_sets.empty() &&
        config.extradata.empty()) {
      return core::ErrorCode::missing_parameter_sets;
    }

    reset_session();

    AVCodecContext* context = avcodec_alloc_context3(codec);
    if (context == nullptr) {
      return core::ErrorCode::decode_failed;
    }
    context_ = context;
    context_->pkt_timebase = kNanosecondsTimeBase;
    context_->get_format = select_supported_pixel_format;
    context_->width = static_cast<int>(config.width);
    context_->height = static_cast<int>(config.height);
    if (config.codec_tag != 0) {
      context_->codec_tag = config.codec_tag;
    }
    if (!config.source_pixel_format.empty()) {
      const std::string pix_name(config.source_pixel_format);
      const AVPixelFormat src_fmt = av_get_pix_fmt(pix_name.c_str());
      if (src_fmt != AV_PIX_FMT_NONE) {
        context_->pix_fmt = src_fmt;
      }
    }

    // 开启 FFmpeg 帧级 + 切片级多线程软解：自动模式下按核心数折半并限制在 [2, 6]；
    // APNG / GIF 动图帧依赖前序画布状态，单线程避免帧缓冲延迟。
    const unsigned hw = std::thread::hardware_concurrency();
    const unsigned auto_threads = hw > 0 ? std::clamp(hw / 2U, 2U, 6U) : 2U;
    if (codec->id == AV_CODEC_ID_APNG || codec->id == AV_CODEC_ID_GIF) {
      context_->thread_count = 1;
      context_->thread_type = 0;
    } else {
      context_->thread_count = options_.thread_count > 0
                                   ? static_cast<int>(options_.thread_count)
                                   : static_cast<int>(auto_threads);
      context_->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
    }

    bool extradata_ok = true;
    if (nalu_stream) {
      if (!config.parameter_sets.empty()) {
        extradata_ok = attach_annexb_extradata(*context_, config.parameter_sets);
      } else if (!config.extradata.empty()) {
        extradata_ok = attach_raw_extradata(*context_, config.extradata);
      }
    } else if (!config.extradata.empty()) {
      extradata_ok = attach_raw_extradata(*context_, config.extradata);
    }
    if (!extradata_ok) {
      reset_session();
      return core::ErrorCode::decode_failed;
    }

    const int opened = avcodec_open2(context_, codec, nullptr);
    if (opened < 0) {
      log_error("avcodec_open2", opened);
      reset_session();
      return core::ErrorCode::decode_failed;
    }

    frame_ = av_frame_alloc();
    packet_ = av_packet_alloc();
    if (frame_ == nullptr || packet_ == nullptr) {
      reset_session();
      return core::ErrorCode::decode_failed;
    }

    is_nalu_codec_ = nalu_stream;
    output_color_ = config.output_color;
    has_parameter_sets_ = !nalu_stream || !config.parameter_sets.empty() || !config.extradata.empty();
    configured_ = true;
    return {};
  }

  core::Status submit(const hal::EncodedPacket& packet) {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    if (packet.data.empty() || packet.kind != hal::StreamKind::video) {
      return core::ErrorCode::invalid_argument;
    }
    if (is_nalu_codec_ && packet.is_key_frame && !has_parameter_sets_) {
      if (!packet.contains_parameter_sets) {
        return core::ErrorCode::missing_parameter_sets;
      }
      has_parameter_sets_ = true;
    }

    if (packet.data.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
      return core::ErrorCode::invalid_argument;
    }
    if (is_raw_rgba_anim_ && (!layout_.has_value() || packet.data.size() != layout_->total_bytes())) {
      return core::ErrorCode::invalid_argument;
    }

    PendingPacket pending;
    pending.pts = packet.pts;
    pending.dts = packet.dts;
    pending.is_discard = packet.is_discard;
    if (!packet.side_data.empty()) {
      for (const hal::SideDataEntry& sd : packet.side_data) {
        if (sd.type == hal::SideDataType::matroska_block_additional && !sd.data.empty()) {
          pending.side_data.push_back(hal::OwnedSideData{
              sd.type,
              std::vector<std::uint8_t>(sd.data.begin(), sd.data.end()),
          });
        }
      }
    }

    if (is_nalu_codec_ && packet.bitstream_format == hal::BitstreamFormat::avcc) {
      // AVCC/HVCC 直接转码写入 AVPacket，省去中间 vector 分配与 retrieve 时的二次拷贝。
      AvPacketPtr pkt(av_packet_alloc());
      if (!pkt || av_new_packet(pkt.get(), static_cast<int>(packet.data.size())) < 0) {
        return core::ErrorCode::decode_failed;
      }
      if (!avcc_to_annexb_into(packet.data, pkt->data)) {
        return core::ErrorCode::invalid_argument;
      }
      pkt->pts = packet.pts.count();
      // 异常源流出现 dts > pts 时置 AV_NOPTS_VALUE，避免干扰 best_effort_timestamp 推算。
      pkt->dts = (packet.dts <= packet.pts) ? packet.dts.count() : AV_NOPTS_VALUE;
      if (packet.is_discard) {
        pkt->flags |= AV_PKT_FLAG_DISCARD;
      }
      if (!pending.side_data.empty() && !attach_packet_side_data(pkt.get(), pending.side_data)) {
        return core::ErrorCode::decode_failed;
      }
      pending.av_packet = std::move(pkt);
    } else {
      // AnnexB 与非 NALU（AV1/VP9/VP8/MJPEG/MPEG-4/MPEG-2/WMV/VVC/GIF）保持零拷贝视图。
      pending.data = packet.data;
      pending.owner = packet.owner;
    }
    queue_.push_back(std::move(pending));
    return {};
  }

  core::Status signal_end_of_stream() {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    eos_signaled_ = true;
    return {};
  }

  core::Expected<hal::DecodedFrame> retrieve(const core::VideoToken& token) {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    if (token.cancelled()) {
      return core::ErrorCode::cancelled;
    }

    const auto started = std::chrono::steady_clock::now();
    if (is_raw_rgba_anim_) {
      while (!queue_.empty()) {
        PendingPacket pending = std::move(queue_.front());
        queue_.pop_front();
        if (pending.is_discard) {
          continue;
        }
        if (!pool_ || !layout_.has_value() || pending.data.size() != layout_->total_bytes()) {
          return core::ErrorCode::decode_failed;
        }
        core::BufferHandle handle = pool_->acquire();
        if (!handle.valid()) {
          return core::ErrorCode::decode_failed;
        }
        std::memcpy(handle.data(), pending.data.data(), layout_->total_bytes());
        hal::DecodedFrame decoded;
        decoded.frame = core::FrameRef(std::move(handle));
        decoded.pts = pending.pts;
        decoded.completion_fence = 0;
        decoded.color = hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::srgb,
                                       hal::MatrixCoefficients::identity, hal::ColorRange::full,
                                       hal::BitDepth::bit8, hal::AlphaMode::straight};
        decoded.width = layout_->width;
        decoded.height = layout_->height;
        decoded.pixel_format = hal::DecodedPixelFormat::rgba8;
        decoded.decode_latency = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - started);
        latency_ = decoded.decode_latency;
        return decoded;
      }
      return eos_signaled_ ? core::ErrorCode::container_eof : core::ErrorCode::not_ready;
    }

    for (;;) {
      const int received = avcodec_receive_frame(context_, frame_);
      if (received == 0) {
        if ((frame_->flags & AV_FRAME_FLAG_DISCARD) != 0) {
          av_frame_unref(frame_);
          continue;
        }
        core::Expected<hal::DecodedFrame> decoded = emit_frame(started);
        av_frame_unref(frame_);
        return decoded;
      }
      if (received == AVERROR_EOF) {
        return core::ErrorCode::container_eof;
      }
      if (received != AVERROR(EAGAIN)) {
        log_error("avcodec_receive_frame", received);
        return core::ErrorCode::decode_failed;
      }
      if (queue_.empty()) {
        if (eos_signaled_ && !eos_sent_) {
          const int sent = avcodec_send_packet(context_, nullptr);
          eos_sent_ = true;
          if (sent == AVERROR_EOF) {
            return core::ErrorCode::container_eof;
          }
          if (sent < 0 && sent != AVERROR(EAGAIN)) {
            log_error("avcodec_send_packet(drain)", sent);
            return core::ErrorCode::decode_failed;
          }
          continue;
        }
        return core::ErrorCode::not_ready;
      }

      PendingPacket pending = std::move(queue_.front());
      queue_.pop_front();

      AVPacket* to_send = nullptr;
      if (pending.av_packet != nullptr) {
        to_send = pending.av_packet.get();
      } else {
        av_packet_unref(packet_);
        const int allocated = av_new_packet(packet_, static_cast<int>(pending.data.size()));
        if (allocated < 0) {
          log_error("av_new_packet", allocated);
          return core::ErrorCode::decode_failed;
        }
        std::memcpy(packet_->data, pending.data.data(), pending.data.size());
        packet_->pts = pending.pts.count();
        packet_->dts = (pending.dts <= pending.pts) ? pending.dts.count() : AV_NOPTS_VALUE;
        if (pending.is_discard) {
          packet_->flags |= AV_PKT_FLAG_DISCARD;
        }
        if (!pending.side_data.empty() &&
            !attach_packet_side_data(packet_, pending.side_data)) {
          av_packet_unref(packet_);
          return core::ErrorCode::decode_failed;
        }
        to_send = packet_;
      }

      const int sent = avcodec_send_packet(context_, to_send);
      if (to_send == packet_) {
        av_packet_unref(packet_);
      }
      if (sent == AVERROR(EAGAIN)) {
        queue_.push_front(std::move(pending));
        continue;
      }
      if (sent < 0) {
        log_error("avcodec_send_packet", sent);
        return core::ErrorCode::decode_failed;
      }
      last_submitted_pts_ = pending.pts;
    }
  }

  core::Status flush() {
    if (!configured_) {
      return {};
    }
    if (!is_raw_rgba_anim_ && context_ != nullptr) {
      avcodec_flush_buffers(context_);
    }
    queue_.clear();
    eos_signaled_ = false;
    eos_sent_ = false;
    return {};
  }

  std::chrono::nanoseconds latency() const noexcept { return latency_; }

  std::optional<YuvLayout> layout() const { return layout_; }

  core::Status copy_yuv(const core::FrameRef& frame, std::span<std::uint8_t> out) const {
    if (!layout_.has_value()) {
      return core::ErrorCode::not_ready;
    }
    if (!frame.valid()) {
      return core::ErrorCode::invalid_argument;
    }
    const std::size_t total = layout_->total_bytes();
    if (out.size() != total || frame.size() != total) {
      return core::ErrorCode::invalid_argument;
    }
    std::memcpy(out.data(), frame.payload(), total);
    return {};
  }

 private:
  struct PendingPacket {
    AvPacketPtr av_packet;
    std::span<const std::uint8_t> data;
    std::shared_ptr<const void> owner;
    std::chrono::nanoseconds pts{0};
    std::chrono::nanoseconds dts{0};
    bool is_discard = false;
    std::vector<hal::OwnedSideData> side_data;
  };

  void reset_session() noexcept {
    queue_.clear();
    if (packet_ != nullptr) {
      av_packet_free(&packet_);
    }
    if (frame_ != nullptr) {
      av_frame_free(&frame_);
    }
    if (context_ != nullptr) {
      avcodec_free_context(&context_);
    }
    configured_ = false;
    is_raw_rgba_anim_ = false;
    is_nalu_codec_ = true;
    has_parameter_sets_ = false;
    eos_signaled_ = false;
    eos_sent_ = false;
    layout_.reset();
    pool_.reset();
    cached_av_format_ = AV_PIX_FMT_NONE;
    cached_direct_copy_ = true;
    cached_width_ = 0;
    cached_height_ = 0;
    std::fill(std::begin(cached_linesizes_), std::end(cached_linesizes_), 0);
    last_submitted_pts_ = std::chrono::nanoseconds{0};
  }

  core::Expected<hal::DecodedFrame> emit_frame(std::chrono::steady_clock::time_point started) {
    if (!pool_ || !layout_.has_value() || frame_->format != cached_av_format_ ||
        frame_->width != cached_width_ || frame_->height != cached_height_) {
      YuvFormat format = YuvFormat::yuv420p;
      const bool direct = map_direct_av_format(frame_->format, format);
      if (!direct && !map_normalized_av_format(frame_->format, format)) {
        return core::ErrorCode::unsupported_format;
      }
      const YuvLayout current =
          make_yuv_layout(format, static_cast<std::uint32_t>(frame_->width),
                          static_cast<std::uint32_t>(frame_->height));
      if (current.width == 0 || current.height == 0 || current.plane_sizes.empty()) {
        return core::ErrorCode::decode_failed;
      }
      int linesizes[4] = {};
      if (direct) {
        if (av_image_fill_linesizes(linesizes, av_format_of(format), frame_->width) < 0) {
          return core::ErrorCode::decode_failed;
        }
      }
      layout_ = current;
      cached_av_format_ = frame_->format;
      cached_direct_copy_ = direct;
      cached_width_ = frame_->width;
      cached_height_ = frame_->height;
      std::copy(std::begin(linesizes), std::end(linesizes), std::begin(cached_linesizes_));
      pool_ = std::make_unique<core::FrameBufferPool>(
          core::byte_buffer_traits(layout_->total_bytes()), 64);
    }

    core::BufferHandle handle = pool_->acquire();
    if (!handle.valid()) {
      return core::ErrorCode::decode_failed;
    }
    auto* dst = static_cast<std::uint8_t*>(handle.data());
    if (cached_direct_copy_) {
      copy_planes(*frame_, *layout_, cached_linesizes_, dst);
    } else if (!normalize_frame_to_layout(*frame_, *layout_, dst)) {
      return core::ErrorCode::unsupported_format;
    }

    hal::DecodedFrame decoded;
    decoded.frame = core::FrameRef(std::move(handle));
    decoded.pts = frame_pts();
    decoded.completion_fence = 0;

    const auto src_pix = static_cast<AVPixelFormat>(frame_->format);
    const hal::ColorInfo frame_color = extract_av_color_info(
        frame_->color_primaries, frame_->color_trc, frame_->colorspace, frame_->color_range,
        src_pix);
    hal::ColorInfo color = merge_unspecified_color(output_color_, frame_color);
    if (is_rgb_output_format(layout_->format)) {
      color.matrix = hal::MatrixCoefficients::identity;
      color.range = hal::ColorRange::full;
    } else if (frame_->format == AV_PIX_FMT_GRAY10LE || frame_->format == AV_PIX_FMT_GRAY12LE ||
               frame_->format == AV_PIX_FMT_GRAY16LE) {
      color.range = hal::ColorRange::full;
    }
    if (is_alpha_av_format(frame_->format)) {
      color.alpha = hal::AlphaMode::straight;
    }
    if (color.bit_depth == hal::BitDepth::unknown ||
        (color.bit_depth == hal::BitDepth::bit12 && is_10bit_output_format(layout_->format))) {
      color.bit_depth =
          is_10bit_output_format(layout_->format) ? hal::BitDepth::bit10 : hal::BitDepth::bit8;
    }
    decoded.color = color;
    decoded.width = layout_->width;
    decoded.height = layout_->height;
    decoded.pixel_format = decoded_pixel_format_of(layout_->format);
    decoded.decode_latency = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - started);
    latency_ = decoded.decode_latency;
    return decoded;
  }

  std::chrono::nanoseconds frame_pts() const noexcept {
    const std::int64_t timestamp = frame_->best_effort_timestamp != AV_NOPTS_VALUE
                                       ? frame_->best_effort_timestamp
                                       : frame_->pts;
    if (timestamp == AV_NOPTS_VALUE) {
      return last_submitted_pts_;
    }
    return std::chrono::nanoseconds{timestamp};
  }

  void log_error(const char* operation, int error) const {
    options_.tracer.logf(core::LogLevel::error, core::TraceContext{},
                         "decode: %s failed: %s", operation, error_text(error).c_str());
  }

  SoftDecoderOptions options_;
  bool configured_ = false;
  bool is_raw_rgba_anim_ = false;
  bool is_nalu_codec_ = true;
  bool has_parameter_sets_ = false;
  bool eos_signaled_ = false;
  bool eos_sent_ = false;
  hal::ColorInfo output_color_;
  AVCodecContext* context_ = nullptr;
  AVFrame* frame_ = nullptr;
  AVPacket* packet_ = nullptr;
  std::deque<PendingPacket> queue_;
  std::optional<YuvLayout> layout_;
  std::unique_ptr<core::FrameBufferPool> pool_;
  int cached_av_format_ = AV_PIX_FMT_NONE;
  bool cached_direct_copy_ = true;
  int cached_width_ = 0;
  int cached_height_ = 0;
  int cached_linesizes_[4] = {};
  std::chrono::nanoseconds latency_{0};
  std::chrono::nanoseconds last_submitted_pts_{0};
};

FFmpegSoftVideoDecoder::FFmpegSoftVideoDecoder(SoftDecoderOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

FFmpegSoftVideoDecoder::~FFmpegSoftVideoDecoder() = default;

hal::DecoderCapabilities FFmpegSoftVideoDecoder::query_capabilities() const noexcept {
  return impl_->capabilities();
}

bool FFmpegSoftVideoDecoder::supports_codec(std::string_view codec) const noexcept {
  return impl_->supports_codec(codec);
}

core::Status FFmpegSoftVideoDecoder::configure(const hal::DecoderConfig& config) {
  return impl_->configure(config);
}

core::Status FFmpegSoftVideoDecoder::submit_packet(const hal::EncodedPacket& packet) {
  return impl_->submit(packet);
}

core::Task<core::Expected<hal::DecodedFrame>> FFmpegSoftVideoDecoder::retrieve(
    const core::VideoToken& token) {
  co_return impl_->retrieve(token);
}

core::Status FFmpegSoftVideoDecoder::signal_end_of_stream() {
  return impl_->signal_end_of_stream();
}

core::Status FFmpegSoftVideoDecoder::flush() { return impl_->flush(); }

std::chrono::nanoseconds FFmpegSoftVideoDecoder::latency() const noexcept {
  return impl_->latency();
}

std::optional<YuvLayout> FFmpegSoftVideoDecoder::layout() const { return impl_->layout(); }

core::Status FFmpegSoftVideoDecoder::copy_yuv(const core::FrameRef& frame,
                                              std::span<std::uint8_t> out) const {
  return impl_->copy_yuv(frame, out);
}

}  // namespace yacut::ffmpeg
