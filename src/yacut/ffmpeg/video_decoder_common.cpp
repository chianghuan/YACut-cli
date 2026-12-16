// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/ffmpeg/video_decoder_common.hpp"

#include <cctype>
#include <cstddef>
#include <cstring>

extern "C" {
#include <libavutil/error.h>
#include <libavutil/mem.h>
}

#include "yacut/ffmpeg/color_mapping.hpp"

namespace yacut::ffmpeg {

std::string error_text(int errnum) {
  char buffer[AV_ERROR_MAX_STRING_SIZE] = {};
  av_strerror(errnum, buffer, sizeof(buffer));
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

std::string canonical_codec_name(std::string_view name) {
  const std::string lower = to_lower_ascii(name);
  if (lower == "h264" || lower == "avc" || lower == "avc1") {
    return "h264";
  }
  if (lower == "hevc" || lower == "h265" || lower == "hvc1" || lower == "hev1") {
    return "hevc";
  }
  if (lower == "av1" || lower == "av01") {
    return "av1";
  }
  if (lower == "vp9" || lower == "vp09") {
    return "vp9";
  }
  if (lower == "vp8" || lower == "vp08") {
    return "vp8";
  }
  if (lower == "mjpeg" || lower == "mjpg") {
    return "mjpeg";
  }
  if (lower == "mpeg4" || lower == "mp4v" || lower == "xvid" || lower == "divx") {
    return "mpeg4";
  }
  if (lower == "mpeg2video" || lower == "mpeg2" || lower == "mpg2") {
    return "mpeg2video";
  }
  if (lower == "vc1" || lower == "wvc1") {
    return "vc1";
  }
  if (lower == "wmv3") {
    return "wmv3";
  }
  return lower;
}

AVCodecID codec_id_for_canonical(std::string_view canonical) noexcept {
  if (canonical == "h264") {
    return AV_CODEC_ID_H264;
  }
  if (canonical == "hevc") {
    return AV_CODEC_ID_HEVC;
  }
  if (canonical == "av1") {
    return AV_CODEC_ID_AV1;
  }
  if (canonical == "vp9") {
    return AV_CODEC_ID_VP9;
  }
  if (canonical == "vp8") {
    return AV_CODEC_ID_VP8;
  }
  if (canonical == "mjpeg") {
    return AV_CODEC_ID_MJPEG;
  }
  if (canonical == "mpeg4") {
    return AV_CODEC_ID_MPEG4;
  }
  if (canonical == "mpeg2video") {
    return AV_CODEC_ID_MPEG2VIDEO;
  }
  if (canonical == "vc1") {
    return AV_CODEC_ID_VC1;
  }
  if (canonical == "wmv3") {
    return AV_CODEC_ID_WMV3;
  }
  return AV_CODEC_ID_NONE;
}

bool attach_annexb_extradata(AVCodecContext& context,
                             const std::vector<std::span<const std::uint8_t>>& sets) {
  std::size_t total = 0;
  for (const auto& set : sets) {
    total += 4U + set.size();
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

bool attach_decoder_extradata(AVCodecContext& context, const hal::DecoderConfig& config,
                              bool is_nalu) {
  if (is_nalu && !config.parameter_sets.empty()) {
    return attach_annexb_extradata(context, config.parameter_sets);
  }
  if (!config.extradata.empty()) {
    return attach_raw_extradata(context, config.extradata);
  }
  return true;
}

bool avcc_to_annexb_into(std::span<const std::uint8_t> input, std::uint8_t* out) noexcept {
  std::size_t position = 0;
  while (position < input.size()) {
    if (input.size() - position < 4U) {
      return false;
    }
    const std::size_t length = (static_cast<std::size_t>(input[position]) << 24U) |
                               (static_cast<std::size_t>(input[position + 1U]) << 16U) |
                               (static_cast<std::size_t>(input[position + 2U]) << 8U) |
                               static_cast<std::size_t>(input[position + 3U]);
    position += 4U;
    if (length == 0 || length > input.size() - position) {
      return false;
    }
    position += length;
  }

  position = 0;
  while (position < input.size()) {
    const std::size_t length = (static_cast<std::size_t>(input[position]) << 24U) |
                               (static_cast<std::size_t>(input[position + 1U]) << 16U) |
                               (static_cast<std::size_t>(input[position + 2U]) << 8U) |
                               static_cast<std::size_t>(input[position + 3U]);
    out[position] = 0;
    out[position + 1U] = 0;
    out[position + 2U] = 0;
    out[position + 3U] = 1;
    position += 4U;
    std::memcpy(out + position, input.data() + position, length);
    position += length;
  }
  return true;
}

std::chrono::nanoseconds resolve_frame_pts(const AVFrame* frame,
                                           std::chrono::nanoseconds fallback) noexcept {
  if (frame == nullptr) {
    return fallback;
  }
  const std::int64_t ts =
      frame->best_effort_timestamp != AV_NOPTS_VALUE ? frame->best_effort_timestamp : frame->pts;
  return ts != AV_NOPTS_VALUE ? std::chrono::nanoseconds{ts} : fallback;
}

hal::ColorInfo populate_decoded_frame_color(const AVFrame* frame, AVPixelFormat effective_pix_fmt,
                                            const hal::ColorInfo& base_color,
                                            hal::BitDepth default_bit_depth) noexcept {
  if (frame == nullptr) {
    return base_color;
  }
  const hal::ColorInfo frame_color = extract_av_color_info(
      frame->color_primaries, frame->color_trc, frame->colorspace, frame->color_range,
      effective_pix_fmt);
  hal::ColorInfo color = merge_unspecified_color(base_color, frame_color);
  if (color.bit_depth == hal::BitDepth::unknown) {
    color.bit_depth = default_bit_depth;
  }
  return color;
}

}  // namespace yacut::ffmpeg
