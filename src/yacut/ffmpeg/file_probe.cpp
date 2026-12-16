// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/ffmpeg/file_probe.hpp"
#include "yacut/ffmpeg/animated_webp.hpp"
#include "yacut/ffmpeg/color_mapping.hpp"
#include "yacut/ffmpeg/display_orientation.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <numeric>
#include <string>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/pixdesc.h>
}

namespace yacut::ffmpeg {

namespace {

using core::ErrorCode;

struct FormatGuard {
  AVFormatContext* ctx = nullptr;
  ~FormatGuard() {
    if (ctx != nullptr) {
      avformat_close_input(&ctx);
    }
  }
};

bool is_still_image_codec(AVCodecID id) noexcept {
  switch (id) {
    case AV_CODEC_ID_PNG:
    case AV_CODEC_ID_MJPEG:
    case AV_CODEC_ID_WEBP:
    case AV_CODEC_ID_BMP:
    case AV_CODEC_ID_TIFF:
    case AV_CODEC_ID_PPM:
    case AV_CODEC_ID_PGM:
    case AV_CODEC_ID_PBM:
    case AV_CODEC_ID_TARGA:
      return true;
    default:
      return false;
  }
}

bool is_image_demuxer(const char* format_name) noexcept {
  if (format_name == nullptr) {
    return false;
  }
  const std::string_view name(format_name);
  return name.find("image2") != std::string_view::npos ||
         name.find("_pipe") != std::string_view::npos;
}

std::chrono::nanoseconds rescale_duration(std::int64_t duration, AVRational time_base) noexcept {
  if (duration == AV_NOPTS_VALUE || duration <= 0 || time_base.num <= 0 || time_base.den <= 0) {
    return std::chrono::nanoseconds{0};
  }
  return std::chrono::nanoseconds{
      av_rescale_q(duration, time_base, AVRational{1, 1'000'000'000})};
}

core::ChannelLayout extract_channel_layout(const AVChannelLayout& av_layout) noexcept {
  const std::uint32_t nb_channels =
      av_layout.nb_channels > 0 ? static_cast<std::uint32_t>(av_layout.nb_channels) : 0U;
  if (nb_channels == 0) {
    return core::ChannelLayout{};
  }
  if (av_layout.order == AV_CHANNEL_ORDER_NATIVE && av_layout.u.mask != 0) {
    return core::ChannelLayout{nb_channels, av_layout.u.mask};
  }
  return core::ChannelLayout::default_for_channels(nb_channels);
}

std::string dict_value(const AVDictionary* dict, const char* key) {
  if (dict == nullptr || key == nullptr) {
    return {};
  }
  const AVDictionaryEntry* entry = av_dict_get(dict, key, nullptr, 0);
  return (entry != nullptr && entry->value != nullptr) ? std::string(entry->value) : std::string{};
}

ProbedAudioStream build_probed_audio(const AVStream* stream, std::chrono::nanoseconds fallback_dur) {
  const AVCodecParameters* par = stream->codecpar;
  ProbedAudioStream a;
  a.stream_index = static_cast<std::uint8_t>(stream->index);
  a.sample_rate = par->sample_rate > 0 ? static_cast<std::uint32_t>(par->sample_rate) : 0U;
  a.channel_count =
      par->ch_layout.nb_channels > 0 ? static_cast<std::uint32_t>(par->ch_layout.nb_channels) : 0U;
  a.channel_layout = extract_channel_layout(par->ch_layout);
  if (const char* cname = avcodec_get_name(par->codec_id); cname != nullptr) {
    a.codec_name = cname;
  }
  a.language = dict_value(stream->metadata, "language");
  a.title = dict_value(stream->metadata, "title");
  a.is_default = (stream->disposition & AV_DISPOSITION_DEFAULT) != 0;
  if (par->bit_rate > 0) {
    a.bitrate_bps = static_cast<std::uint64_t>(par->bit_rate);
  }
  a.duration = rescale_duration(stream->duration, stream->time_base);
  if (a.duration.count() <= 0) {
    a.duration = fallback_dur;
  }
  return a;
}

}  // namespace

core::Expected<ProbedFileInfo> probe_file(std::string_view path) {
  if (path.empty()) {
    return ErrorCode::invalid_argument;
  }

  // Animated WebP（含 VP8X ANIM + ANMF）由内置 RIFF 合成器承载，避免被 FFmpeg 静态 webp 误判或报错。
  if (is_animated_webp_file(path)) {
    auto wp_res = probe_animated_webp(path);
    if (wp_res.has_value()) {
      const AnimatedWebPInfo& wp = wp_res.value();
      ProbedFileInfo info;
      info.kind = ProbedMediaKind::video;
      info.container_format = "webp";
      info.duration = wp.duration;
      {
        std::error_code ec;
        const std::uintmax_t sz = std::filesystem::file_size(std::filesystem::path(path), ec);
        if (!ec) {
          info.file_size_bytes = static_cast<std::uint64_t>(sz);
        }
      }
      ProbedVideoStream v;
      v.stream_index = 0;
      v.width = wp.width;
      v.height = wp.height;
      v.display_width = wp.width;
      v.display_height = wp.height;
      v.fps = wp.fps;
      v.codec_name = "webp_anim";
      v.pixel_format = "rgba";
      v.has_alpha = wp.has_alpha;
      v.color = hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::srgb,
                               hal::MatrixCoefficients::identity, hal::ColorRange::full,
                               hal::BitDepth::bit8, hal::AlphaMode::straight};
      info.video = std::move(v);
      return info;
    }
  }

  FormatGuard guard;
  const std::string path_str(path);
  if (avformat_open_input(&guard.ctx, path_str.c_str(), nullptr, nullptr) < 0) {
    return ErrorCode::container_open_failed;
  }
  if (avformat_find_stream_info(guard.ctx, nullptr) < 0) {
    return ErrorCode::container_read_failed;
  }

  ProbedFileInfo info;
  if (guard.ctx->iformat != nullptr && guard.ctx->iformat->name != nullptr) {
    info.container_format = guard.ctx->iformat->name;
  }
  {
    std::error_code ec;
    const std::uintmax_t sz = std::filesystem::file_size(std::filesystem::path(path_str), ec);
    if (!ec) {
      info.file_size_bytes = static_cast<std::uint64_t>(sz);
    }
  }
  if (guard.ctx->bit_rate > 0) {
    info.bitrate_bps = static_cast<std::uint64_t>(guard.ctx->bit_rate);
  }
  if (guard.ctx->duration != AV_NOPTS_VALUE && guard.ctx->duration > 0) {
    info.duration = std::chrono::nanoseconds{
        av_rescale(guard.ctx->duration, 1'000'000'000, AV_TIME_BASE)};
  }

  AVStream* primary_video = nullptr;
  const AVStream* primary_audio = nullptr;
  for (unsigned i = 0; i < guard.ctx->nb_streams; ++i) {
    AVStream* stream = guard.ctx->streams[i];
    if (stream == nullptr || stream->codecpar == nullptr) {
      continue;
    }
    const AVMediaType type = stream->codecpar->codec_type;
    if (type == AVMEDIA_TYPE_VIDEO && primary_video == nullptr) {
      // 音频文件内嵌专辑封面（attached_pic）不视为主视频流。
      if ((stream->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0) {
        continue;
      }
      primary_video = stream;
    } else if (type == AVMEDIA_TYPE_AUDIO) {
      if (primary_audio == nullptr) {
        primary_audio = stream;
      }
      info.audio_streams.push_back(build_probed_audio(stream, info.duration));
    } else if (type == AVMEDIA_TYPE_SUBTITLE) {
      ProbedSubtitleStream sub;
      sub.stream_index = static_cast<std::uint8_t>(stream->index);
      if (const char* cname = avcodec_get_name(stream->codecpar->codec_id); cname != nullptr) {
        sub.codec_name = cname;
      }
      sub.language = dict_value(stream->metadata, "language");
      sub.title = dict_value(stream->metadata, "title");
      sub.is_default = (stream->disposition & AV_DISPOSITION_DEFAULT) != 0;
      info.subtitle_streams.push_back(std::move(sub));
    }
  }

  if (primary_video == nullptr && primary_audio == nullptr) {
    return ErrorCode::unsupported_format;
  }

  bool detected_image = false;
  if (primary_video != nullptr) {
    const AVCodecParameters* par = primary_video->codecpar;
    ProbedVideoStream v;
    v.stream_index = static_cast<std::uint8_t>(primary_video->index);
    v.width = par->width > 0 ? static_cast<std::uint32_t>(par->width) : 0U;
    v.height = par->height > 0 ? static_cast<std::uint32_t>(par->height) : 0U;

    const bool format_is_image =
        is_image_demuxer(guard.ctx->iformat != nullptr ? guard.ctx->iformat->name : nullptr);
    const bool codec_is_image = is_still_image_codec(par->codec_id);
    if (primary_audio == nullptr &&
        (format_is_image || (codec_is_image && primary_video->nb_frames <= 1))) {
      detected_image = true;
      info.duration = std::chrono::nanoseconds{0};
    }

    const DisplayOrientation orientation = resolve_stream_orientation(primary_video);
    const auto [sar_num, sar_den] =
        detected_image ? std::pair<std::uint32_t, std::uint32_t>{1U, 1U}
                       : resolve_stream_sar(guard.ctx, primary_video);
    const DisplayGeometry geo =
        compute_display_geometry(v.width, v.height, sar_num, sar_den, orientation);
    v.rotation_cw = geo.orientation.rotation_cw;
    v.flip_horizontal = geo.orientation.flip_horizontal;
    v.sar_num = geo.sar_num;
    v.sar_den = geo.sar_den;
    v.display_width = geo.display_width;
    v.display_height = geo.display_height;

    if (const char* cname = avcodec_get_name(par->codec_id); cname != nullptr) {
      v.codec_name = cname;
    }
    const auto pix_fmt = static_cast<AVPixelFormat>(par->format);
    if (const char* pname = av_get_pix_fmt_name(pix_fmt); pname != nullptr) {
      v.pixel_format = pname;
    }
    if (const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(pix_fmt); desc != nullptr) {
      v.has_alpha = (desc->flags & AV_PIX_FMT_FLAG_ALPHA) != 0;
    }
    if (!v.has_alpha) {
      if (const AVDictionaryEntry* am = av_dict_get(primary_video->metadata, "alpha_mode", nullptr, 0);
          am != nullptr && am->value != nullptr && std::string_view(am->value) == "1") {
        v.has_alpha = true;
      }
    }
    v.color = extract_av_color_info(par->color_primaries, par->color_trc, par->color_space,
                                    par->color_range, pix_fmt);
    ExtractedStreamSideData sd =
        extract_coded_side_data(par->coded_side_data, par->nb_coded_side_data);
    v.hdr_metadata = sd.hdr_metadata;
    v.dolby_vision = sd.dolby_vision;
    if (par->bit_rate > 0) {
      v.bitrate_bps = static_cast<std::uint64_t>(par->bit_rate);
    }

    if (!detected_image) {
      AVRational rate = primary_video->avg_frame_rate;
      if (rate.num <= 0 || rate.den <= 0) {
        rate = primary_video->r_frame_rate;
      }
      if (rate.num > 0 && rate.den > 0) {
        v.fps = core::RationalFps{static_cast<std::uint32_t>(rate.num),
                                  static_cast<std::uint32_t>(rate.den)};
      }
      if (info.duration.count() <= 0) {
        info.duration = rescale_duration(primary_video->duration, primary_video->time_base);
      }
      // FFmpeg apng 解复用器通常不回填容器总时长与平均帧率，顺序扫描包头累加精确时长。
      const bool is_apng =
          (par->codec_id == AV_CODEC_ID_APNG || info.container_format == "apng");
      if (is_apng && (info.duration.count() <= 0 || v.fps.num == 0)) {
        std::uint64_t frame_count = 0;
        std::int64_t total_ticks = 0;
        AVPacket* pkt = av_packet_alloc();
        if (pkt != nullptr) {
          while (av_read_frame(guard.ctx, pkt) >= 0) {
            if (pkt->stream_index == primary_video->index) {
              ++frame_count;
              if (pkt->duration > 0) {
                total_ticks += pkt->duration;
              }
            }
            av_packet_unref(pkt);
          }
          av_packet_free(&pkt);
        }
        if (frame_count > 0) {
          if (info.duration.count() <= 0 && total_ticks > 0) {
            info.duration = rescale_duration(total_ticks, primary_video->time_base);
          }
          if (info.duration.count() <= 0) {
            info.duration = std::chrono::milliseconds(frame_count * 100ULL);
          }
          if (v.fps.num == 0 && info.duration.count() > 0) {
            const auto dur_ms = static_cast<std::uint64_t>(
                std::max<std::int64_t>(1, info.duration.count() / 1'000'000));
            const std::uint64_t num = frame_count * 1000ULL;
            const std::uint64_t g = std::gcd(num, dur_ms);
            v.fps = core::RationalFps{static_cast<std::uint32_t>(num / g),
                                      static_cast<std::uint32_t>(dur_ms / g)};
          }
        }
      }
    }
    info.video = std::move(v);
  }

  if (primary_audio != nullptr) {
    ProbedAudioStream a = build_probed_audio(primary_audio, info.duration);
    if (info.duration.count() <= 0) {
      info.duration = a.duration;
    }
    info.audio = std::move(a);
  }

  if (detected_image) {
    info.kind = ProbedMediaKind::image;
  } else if (info.video.has_value()) {
    info.kind = ProbedMediaKind::video;
  } else if (info.audio.has_value()) {
    info.kind = ProbedMediaKind::audio;
  }
  return info;
}

}  // namespace yacut::ffmpeg
