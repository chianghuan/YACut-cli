// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/media_probe.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

#include "yacut/ffmpeg/file_probe.hpp"
#include "yacut/pipeline/lottie_decoder.hpp"
#include "yacut/pipeline/svg_image_decoder.hpp"

namespace yacut::editor {

using core::Expected;

Expected<MediaProbe> probe_media(std::string_view path) {
  if (const std::optional<pipeline::SvgProbeInfo> svg = pipeline::probe_svg_file(path); svg.has_value()) {
    MediaProbe out;
    out.kind = MediaKind::image;
    out.container_format = "svg";
    out.file_size_bytes = svg->file_size_bytes;
    out.width = svg->width;
    out.height = svg->height;

    VideoStreamProbe v;
    v.stream_index = 0;
    v.width = svg->width;
    v.height = svg->height;
    v.display_width = svg->width;
    v.display_height = svg->height;
    v.codec_name = "svg";
    v.pixel_format = "bgra";
    v.has_alpha = true;
    v.color = hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::srgb,
                             hal::MatrixCoefficients::identity, hal::ColorRange::full,
                             hal::BitDepth::bit8, hal::AlphaMode::straight};
    out.video = std::move(v);
    return out;
  }

  if (const std::optional<pipeline::LottieProbeInfo> lottie = pipeline::probe_lottie_file(path); lottie.has_value()) {
    MediaProbe out;
    out.kind = MediaKind::video;
    out.container_format = "lottie";
    out.file_size_bytes = lottie->file_size_bytes;
    out.duration = lottie->duration;
    out.width = lottie->width;
    out.height = lottie->height;

    VideoStreamProbe v;
    v.stream_index = 0;
    v.width = lottie->width;
    v.height = lottie->height;
    v.display_width = lottie->width;
    v.display_height = lottie->height;
    // fps 字段为整数类型，校验有限且为正后钳位并四舍五入，避免浮点截断误差及异常值未定义行为。
    if (std::isfinite(lottie->fps) && lottie->fps > 0.0) {
      const double clamped_fps = (std::min)(lottie->fps, 1000000.0);
      v.fps = static_cast<std::uint32_t>(std::lround(clamped_fps));
    } else {
      v.fps = 0U;
    }
    v.codec_name = "lottie";
    v.pixel_format = "bgra";
    v.has_alpha = true;
    v.color = hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::srgb,
                             hal::MatrixCoefficients::identity, hal::ColorRange::full,
                             hal::BitDepth::bit8, hal::AlphaMode::straight};
    out.video = std::move(v);
    return out;
  }

  Expected<ffmpeg::ProbedFileInfo> probed = ffmpeg::probe_file(path);
  if (!probed) {
    return probed.error();
  }

  const ffmpeg::ProbedFileInfo& src = probed.value();
  MediaProbe out;
  switch (src.kind) {
    case ffmpeg::ProbedMediaKind::video:
      out.kind = MediaKind::video;
      break;
    case ffmpeg::ProbedMediaKind::audio:
      out.kind = MediaKind::audio;
      break;
    case ffmpeg::ProbedMediaKind::image:
      out.kind = MediaKind::image;
      break;
    default:
      out.kind = MediaKind::unknown;
      break;
  }
  out.container_format = src.container_format;
  out.file_size_bytes = src.file_size_bytes;
  out.bitrate_bps = src.bitrate_bps;
  out.duration = src.duration;

  if (src.video.has_value()) {
    VideoStreamProbe v;
    v.stream_index = src.video->stream_index;
    v.width = src.video->width;
    v.height = src.video->height;
    v.rotation_cw = src.video->rotation_cw;
    v.flip_horizontal = src.video->flip_horizontal;
    v.sar_num = src.video->sar_num;
    v.sar_den = src.video->sar_den;
    v.display_width = src.video->display_width;
    v.display_height = src.video->display_height;
    v.fps = src.video->fps;
    v.codec_name = src.video->codec_name;
    v.pixel_format = src.video->pixel_format;
    v.bitrate_bps = src.video->bitrate_bps;
    v.has_alpha = src.video->has_alpha;
    v.color = src.video->color;
    v.hdr_metadata = src.video->hdr_metadata;
    v.dolby_vision = src.video->dolby_vision;
    out.width = v.display_width;
    out.height = v.display_height;
    out.video = std::move(v);
  }
  auto copy_audio = [](const ffmpeg::ProbedAudioStream& s) {
    AudioStreamProbe a;
    a.stream_index = s.stream_index;
    a.sample_rate = s.sample_rate;
    a.channel_count = s.channel_count;
    a.channel_layout = s.channel_layout;
    a.codec_name = s.codec_name;
    a.language = s.language;
    a.title = s.title;
    a.is_default = s.is_default;
    a.bitrate_bps = s.bitrate_bps;
    a.duration = s.duration;
    return a;
  };
  if (src.audio.has_value()) {
    out.audio = copy_audio(*src.audio);
  }
  out.audio_streams.reserve(src.audio_streams.size());
  for (const auto& s : src.audio_streams) {
    out.audio_streams.push_back(copy_audio(s));
  }
  out.subtitle_streams.reserve(src.subtitle_streams.size());
  for (const auto& s : src.subtitle_streams) {
    SubtitleStreamProbe sub;
    sub.stream_index = s.stream_index;
    sub.codec_name = s.codec_name;
    sub.language = s.language;
    sub.title = s.title;
    sub.is_default = s.is_default;
    out.subtitle_streams.push_back(std::move(sub));
  }
  return out;
}

}  // namespace yacut::editor
