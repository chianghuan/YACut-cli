// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/ffmpeg/soft_video_encoder.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
#include <libavutil/pixfmt.h>
}

#include "yacut/core/pixel_pack_utils.hpp"
#include "yacut/ffmpeg/color_mapping.hpp"
#include "yacut/ffmpeg/parameter_sets.hpp"
#include "yacut/ffmpeg/video_encoder_common.hpp"

namespace yacut::ffmpeg {
namespace {

constexpr std::int64_t kNanosecondsPerSecond = 1'000'000'000LL;
constexpr AVRational kNanosecondsTimeBase{1, 1'000'000'000};

constexpr std::uint32_t kMaxSoftWidth = 7680;
constexpr std::uint32_t kMaxSoftHeight = 4320;
constexpr std::uint32_t kMaxSoftSessions = 16;

const AVCodec* find_soft_encoder(hal::VideoCodec codec, bool allow_gpl) noexcept {
  switch (codec) {
    case hal::VideoCodec::h264: {
#if YACUT_ALLOW_GPL_CODECS
      if (allow_gpl) {
        if (const AVCodec* x264 = avcodec_find_encoder_by_name("libx264"); x264 != nullptr) {
          return x264;
        }
      }
#else
      (void)allow_gpl;
#endif
      // 商业闭源或无 libx264 时仅探测 BSD-2 协议的 libopenh264，绝不回退到可能命中 GPL 的默认编码器。
      return avcodec_find_encoder_by_name("libopenh264");
    }
    case hal::VideoCodec::hevc: {
#if YACUT_ALLOW_GPL_CODECS
      if (allow_gpl) {
        if (const AVCodec* x265 = avcodec_find_encoder_by_name("libx265"); x265 != nullptr) {
          return x265;
        }
      }
#else
      (void)allow_gpl;
#endif
      return nullptr;
    }
    case hal::VideoCodec::av1: {
      // SVT-AV1（BSD-3 + 免专利）为商业/开源共用的主力软编；缺失时回退 libaom-av1（BSD-2）。
      if (const AVCodec* svt = avcodec_find_encoder_by_name("libsvtav1"); svt != nullptr) {
        return svt;
      }
      return avcodec_find_encoder_by_name("libaom-av1");
    }
    case hal::VideoCodec::vp9: {
      // libvpx-vp9（BSD-3 + 免专利），开源与商业闭源均可用。
      return avcodec_find_encoder_by_name("libvpx-vp9");
    }
    case hal::VideoCodec::prores: {
      // prores_ks / prores_aw 均为 FFmpeg 内置 LGPL v2.1+ 编码器。
      if (const AVCodec* ks = avcodec_find_encoder_by_name("prores_ks"); ks != nullptr) {
        return ks;
      }
      return avcodec_find_encoder_by_name("prores_aw");
    }
  }
  return nullptr;
}

int preset_to_crf(hal::VideoQualityPreset preset, hal::VideoCodec codec) noexcept {
  if (codec == hal::VideoCodec::av1) {
    switch (preset) {
      case hal::VideoQualityPreset::low:
        return 45;
      case hal::VideoQualityPreset::standard:
        return 36;
      case hal::VideoQualityPreset::high:
        return 30;
      case hal::VideoQualityPreset::ultra:
        return 24;
    }
    return 30;
  }
  if (codec == hal::VideoCodec::vp9) {
    switch (preset) {
      case hal::VideoQualityPreset::low:
        return 40;
      case hal::VideoQualityPreset::standard:
        return 32;
      case hal::VideoQualityPreset::high:
        return 26;
      case hal::VideoQualityPreset::ultra:
        return 18;
    }
    return 26;
  }
  const int offset = (codec == hal::VideoCodec::hevc) ? 2 : 0;
  switch (preset) {
    case hal::VideoQualityPreset::low:
      return 28 + offset;
    case hal::VideoQualityPreset::standard:
      return 23 + offset;
    case hal::VideoQualityPreset::high:
      return 19 + offset;
    case hal::VideoQualityPreset::ultra:
      return 15 + offset;
  }
  return 19 + offset;
}

const char* svtav1_preset_name(hal::EncoderSpeedPreset preset) noexcept {
  switch (preset) {
    case hal::EncoderSpeedPreset::fast:
      return "10";
    case hal::EncoderSpeedPreset::balanced:
      return "8";
    case hal::EncoderSpeedPreset::quality:
      return "6";
  }
  return "8";
}

const char* prores_ks_profile_name(hal::VideoProfile profile) noexcept {
  switch (profile) {
    case hal::VideoProfile::prores_proxy:
      return "proxy";
    case hal::VideoProfile::prores_lt:
      return "lt";
    case hal::VideoProfile::prores_422_hq:
      return "hq";
    case hal::VideoProfile::prores_422:
    case hal::VideoProfile::auto_select:
    default:
      return "standard";
  }
}

const char* speed_preset_name(hal::EncoderSpeedPreset preset) noexcept {
  switch (preset) {
    case hal::EncoderSpeedPreset::fast:
      return "veryfast";
    case hal::EncoderSpeedPreset::balanced:
      return "medium";
    case hal::EncoderSpeedPreset::quality:
      return "slow";
  }
  return "medium";
}

const char* profile_option_name(hal::VideoProfile profile, hal::VideoCodec codec) noexcept {
  if (codec == hal::VideoCodec::h264) {
    switch (profile) {
      case hal::VideoProfile::h264_baseline:
        return "baseline";
      case hal::VideoProfile::h264_main:
        return "main";
      case hal::VideoProfile::h264_high:
      case hal::VideoProfile::auto_select:
        return "high";
      default:
        return nullptr;
    }
  }
  if (codec == hal::VideoCodec::hevc) {
    switch (profile) {
      case hal::VideoProfile::hevc_main:
      case hal::VideoProfile::auto_select:
        return "main";
      case hal::VideoProfile::hevc_main10:
        return "main10";
      default:
        return nullptr;
    }
  }
  return nullptr;
}

}  // namespace

class FFmpegSoftVideoEncoder::Impl {
 public:
  explicit Impl(SoftVideoEncoderOptions options) : options_(options) {}
  ~Impl() { close(); }

  hal::VideoEncoderCapabilities query_capabilities() const noexcept {
    return hal::VideoEncoderCapabilities{
        .codec = hal::VideoCodec::h264,
        .max_width = kMaxSoftWidth,
        .max_height = kMaxSoftHeight,
        .max_session_count = kMaxSoftSessions,
        .supports_hdr = false,
    };
  }

  core::Status configure(const hal::VideoEncoderConfig& config) {
    if (config.width < 2 || config.height < 2 || (config.width & 1U) != 0U ||
        (config.height & 1U) != 0U || config.fps_numerator == 0 || config.fps_denominator == 0) {
      return core::ErrorCode::invalid_argument;
    }
    if (config.width > kMaxSoftWidth || config.height > kMaxSoftHeight) {
      return core::ErrorCode::unsupported_format;
    }
    if (config.input_color.bit_depth == hal::BitDepth::bit12) {
      return core::ErrorCode::unsupported_format;
    }
    const bool allows_10bit = (config.codec == hal::VideoCodec::prores ||
                               config.codec == hal::VideoCodec::vp9 ||
                               config.codec == hal::VideoCodec::av1);
    if (config.input_color.bit_depth == hal::BitDepth::bit10 && !allows_10bit) {
      return core::ErrorCode::unsupported_format;
    }

    const AVCodec* codec = find_soft_encoder(config.codec, options_.allow_gpl_codecs);
    if (codec == nullptr) {
      return core::ErrorCode::unsupported_format;
    }

    close();

    context_ = avcodec_alloc_context3(codec);
    if (context_ == nullptr) {
      return core::ErrorCode::backend_creation_failed;
    }

    const hal::ExportVideoTimeBase tb =
        hal::compute_export_video_time_base(config.fps_numerator, config.fps_denominator);

    AVPixelFormat target_pix_fmt = AV_PIX_FMT_YUV420P;
    if (config.codec == hal::VideoCodec::prores) {
      target_pix_fmt = AV_PIX_FMT_YUV422P10LE;
    } else if (config.input_color.bit_depth == hal::BitDepth::bit10) {
      target_pix_fmt = AV_PIX_FMT_YUV420P10LE;
    }

    context_->width = static_cast<int>(config.width);
    context_->height = static_cast<int>(config.height);
    context_->pix_fmt = target_pix_fmt;
    context_->time_base = AVRational{1, static_cast<int>(tb.timescale)};
    context_->framerate = AVRational{static_cast<int>(tb.fps_num), static_cast<int>(tb.fps_den)};
    context_->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (config.closed_gop) {
      context_->flags |= AV_CODEC_FLAG_CLOSED_GOP;
    }
    context_->thread_count = 0;  // 自动按 CPU 核数启用多线程编码

    // 色彩元数据写入码流 VUI，确保播放器与浏览器颜色还原一致。
    hal::ColorInfo color = normalize_encoder_color(config.input_color);
    if (config.codec == hal::VideoCodec::prores) {
      color.bit_depth = hal::BitDepth::bit10;
    }
    effective_color_ = color;

    context_->color_primaries = to_av_color_primaries(color.primaries);
    context_->color_trc = to_av_color_transfer(color.transfer);
    context_->colorspace = to_av_color_space(color.matrix);
    context_->color_range = to_av_color_range(color.range);

    const std::string codec_name = codec->name != nullptr ? codec->name : "";
    const bool is_x264_or_x265 = (codec_name == "libx264" || codec_name == "libx265");
    const bool is_svtav1 = (codec_name == "libsvtav1");
    const bool is_aom_av1 = (codec_name == "libaom-av1");
    const bool is_vp9 = (codec_name == "libvpx-vp9");
    const bool is_prores = (codec_name == "prores_ks" || codec_name == "prores_aw");
    const bool is_openh264 = (codec_name == "libopenh264");
    const bool supports_crf = is_x264_or_x265 || is_svtav1 || is_aom_av1 || is_vp9;

    // GOP 与 B 帧结构（OpenH264 不支持 B 帧，ProRes 为全帧内）。
    apply_gop_and_bframes(context_, config,
                          /*force_all_intra=*/config.codec == hal::VideoCodec::prores,
                          /*force_no_bframes=*/is_openh264);

    if (is_openh264) {
      if (const char* prof = profile_option_name(config.profile, config.codec); prof != nullptr) {
        av_opt_set(context_->priv_data, "profile", prof, 0);
      }
    } else if (is_x264_or_x265) {
      av_opt_set(context_->priv_data, "preset", speed_preset_name(config.speed_preset), 0);
      if (codec_name == "libx265") {
        av_opt_set(context_->priv_data, "log-level", "error", 0);
      }
      if (const char* prof = profile_option_name(config.profile, config.codec); prof != nullptr) {
        av_opt_set(context_->priv_data, "profile", prof, 0);
      }
    } else if (is_svtav1) {
      av_opt_set(context_->priv_data, "preset", svtav1_preset_name(config.speed_preset), 0);
    } else if (is_aom_av1) {
      const char* cpu_used = config.speed_preset == hal::EncoderSpeedPreset::fast     ? "8"
                             : config.speed_preset == hal::EncoderSpeedPreset::quality ? "4"
                                                                                       : "6";
      av_opt_set(context_->priv_data, "cpu-used", cpu_used, 0);
    } else if (is_vp9) {
      const char* cpu_used = config.speed_preset == hal::EncoderSpeedPreset::fast     ? "6"
                             : config.speed_preset == hal::EncoderSpeedPreset::quality ? "2"
                                                                                       : "4";
      av_opt_set(context_->priv_data, "cpu-used", cpu_used, 0);
      av_opt_set(context_->priv_data, "deadline", "good", 0);
      av_opt_set(context_->priv_data, "row-mt", "1", 0);
    } else if (is_prores) {
      av_opt_set(context_->priv_data, "profile", prores_ks_profile_name(config.profile), 0);
      av_opt_set(context_->priv_data, "vendor", "apl0", 0);
    }

    // 码控模式映射：preset_auto / constant_quality / vbr / cbr（ProRes 为固定 profile 量化，不设目标码率）。
    const hal::VideoRateControlMode mode =
        (config.rate_control == hal::VideoRateControlMode::preset_auto && config.bitrate > 0)
            ? hal::VideoRateControlMode::vbr
            : config.rate_control;

    if (is_prores) {
      // ProRes 按 profile (proxy / lt / standard / hq) 自动控制目标码率。
    } else if (mode == hal::VideoRateControlMode::preset_auto) {
      if (supports_crf) {
        const int crf = preset_to_crf(config.quality_preset, config.codec);
        if (is_vp9) {
          context_->bit_rate = 0;  // libvpx-vp9 需 bit_rate=0 才启用纯 CRF 模式
        }
        av_opt_set(context_->priv_data, "crf", std::to_string(crf).c_str(), 0);
      } else {
        const std::uint64_t target = core::estimate_auto_video_bitrate(config);
        context_->bit_rate = static_cast<std::int64_t>(target);
      }
    } else if (mode == hal::VideoRateControlMode::constant_quality) {
      const float clamped_q = std::clamp(config.quality, 0.0F, 1.0F);
      const int crf =
          (config.codec == hal::VideoCodec::av1 || config.codec == hal::VideoCodec::vp9)
              ? std::clamp(static_cast<int>(std::lround(52.0 - clamped_q * 32.0)), 14, 56)
              : std::clamp(
                    static_cast<int>(std::lround(
                        static_cast<double>((config.codec == hal::VideoCodec::hevc) ? 40 : 38) -
                        clamped_q * 24.0)),
                    10, 45);
      if (supports_crf) {
        if (is_vp9) {
          context_->bit_rate = 0;
        }
        av_opt_set(context_->priv_data, "crf", std::to_string(crf).c_str(), 0);
      } else {
        context_->bit_rate = static_cast<std::int64_t>(core::estimate_auto_video_bitrate(config));
      }
    } else if (mode == hal::VideoRateControlMode::vbr) {
      const std::uint64_t target =
          config.bitrate > 0 ? config.bitrate : core::estimate_auto_video_bitrate(config);
      const std::uint64_t max_br =
          config.max_bitrate > 0 ? std::max(config.max_bitrate, target) : (target * 3 / 2);
      context_->bit_rate = static_cast<std::int64_t>(target);
      context_->rc_max_rate = static_cast<std::int64_t>(max_br);
      context_->rc_buffer_size = static_cast<int>(
          std::min<std::uint64_t>(max_br * 2, static_cast<std::uint64_t>(INT32_MAX)));
    } else if (mode == hal::VideoRateControlMode::cbr) {
      const std::uint64_t target =
          config.bitrate > 0 ? config.bitrate : core::estimate_auto_video_bitrate(config);
      context_->bit_rate = static_cast<std::int64_t>(target);
      context_->rc_min_rate = static_cast<std::int64_t>(target);
      context_->rc_max_rate = static_cast<std::int64_t>(target);
      context_->rc_buffer_size = static_cast<int>(
          std::min<std::uint64_t>(target, static_cast<std::uint64_t>(INT32_MAX)));
    }

    if (avcodec_open2(context_, codec, nullptr) < 0) {
      close();
      return core::ErrorCode::backend_creation_failed;
    }

    frame_ = av_frame_alloc();
    packet_ = av_packet_alloc();
    if (frame_ == nullptr || packet_ == nullptr) {
      close();
      return core::ErrorCode::backend_creation_failed;
    }
    frame_->format = target_pix_fmt;
    frame_->width = static_cast<int>(config.width);
    frame_->height = static_cast<int>(config.height);
    if (av_frame_get_buffer(frame_, 32) < 0) {
      close();
      return core::ErrorCode::backend_creation_failed;
    }

    // 立即解析 GLOBAL_HEADER 产生的 extradata，使 stream_params() 在开封装器前就绪。
    if (!extract_encoder_extradata(context_, config.codec, parameter_sets_, raw_extradata_)) {
      close();
      return core::ErrorCode::backend_creation_failed;
    }

    config_ = config;
    time_base_ = tb;
    backend_name_ = "ffmpeg-" + codec_name;
    flushed_ = false;
    configured_ = true;
    return {};
  }

  core::Status submit_frame(const core::FrameRef& frame, std::chrono::nanoseconds pts) {
    if (!configured_ || context_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    const std::int64_t pts_ticks =
        av_rescale_q_rnd(pts.count(), kNanosecondsTimeBase, context_->time_base, AV_ROUND_NEAR_INF);
    return submit_frame_internal(frame, pts_ticks);
  }

  core::Status submit_frame_ticks(const core::FrameRef& frame, std::int64_t pts_ticks,
                                  std::uint32_t time_base_num, std::uint32_t time_base_den) {
    if (!configured_ || context_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    if (time_base_num == 0 || time_base_den == 0) {
      return core::ErrorCode::invalid_argument;
    }
    const std::int64_t scaled =
        (time_base_num == 1U && time_base_den == time_base_.timescale)
            ? pts_ticks
            : av_rescale_q_rnd(pts_ticks,
                               AVRational{static_cast<int>(time_base_num),
                                          static_cast<int>(time_base_den)},
                               context_->time_base, AV_ROUND_NEAR_INF);
    return submit_frame_internal(frame, scaled);
  }

  core::Status submit_frame_internal(const core::FrameRef& frame, std::int64_t pts_ticks) {
    if (!configured_ || context_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    if (flushed_) {
      return core::ErrorCode::invalid_argument;
    }
    const core::Expected<const hal::GpuTexture*> validated =
        validate_cpu_video_frame(frame, config_.width, config_.height);
    if (!validated) {
      return validated.error();
    }
    if (const core::Status packed =
            pack_cpu_texture_to_avframe(*validated.value(), effective_color_, frame_);
        !packed.ok()) {
      return packed;
    }
    return stamp_and_send_frame(context_, frame_, pts_ticks, time_base_.ticks_per_frame);
  }

  core::Expected<hal::EncodedPacket> retrieve_packet_sync() {
    if (!configured_ || context_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    return receive_encoded_packet(context_, packet_, config_.codec, time_base_);
  }

  core::Status flush() {
    if (!configured_ || context_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    if (flushed_) {
      return {};
    }
    const int sent = avcodec_send_frame(context_, nullptr);
    if (sent < 0 && sent != AVERROR_EOF) {
      return core::ErrorCode::encode_failed;
    }
    flushed_ = true;
    return {};
  }

  std::chrono::nanoseconds latency() const noexcept {
    if (!configured_ || config_.fps_numerator == 0) {
      return std::chrono::nanoseconds::zero();
    }
    const std::int64_t frame_ns =
        kNanosecondsPerSecond * static_cast<std::int64_t>(config_.fps_denominator) /
        static_cast<std::int64_t>(config_.fps_numerator);
    const std::int64_t delay_frames =
        (context_ != nullptr && context_->max_b_frames > 0) ? (context_->max_b_frames + 2) : 1;
    return std::chrono::nanoseconds{frame_ns * delay_frames};
  }

  hal::VideoStreamParams stream_params() const {
    if (!configured_) {
      return hal::VideoStreamParams{};
    }
    return build_video_stream_params(config_, time_base_, effective_color_, parameter_sets_,
                                     raw_extradata_);
  }

  std::string_view backend_name() const noexcept { return backend_name_; }

 private:
  void close() noexcept {
    if (packet_ != nullptr) {
      av_packet_free(&packet_);
    }
    if (frame_ != nullptr) {
      av_frame_free(&frame_);
    }
    if (context_ != nullptr) {
      avcodec_free_context(&context_);
    }
    parameter_sets_.clear();
    raw_extradata_.clear();
    backend_name_.clear();
    flushed_ = false;
    configured_ = false;
  }

  SoftVideoEncoderOptions options_;
  AVCodecContext* context_ = nullptr;
  AVFrame* frame_ = nullptr;
  AVPacket* packet_ = nullptr;
  ParameterSetStore parameter_sets_;
  std::vector<std::uint8_t> raw_extradata_;
  hal::VideoEncoderConfig config_;
  hal::ExportVideoTimeBase time_base_{};
  hal::ColorInfo effective_color_;
  std::string backend_name_;
  bool flushed_ = false;
  bool configured_ = false;
};

FFmpegSoftVideoEncoder::FFmpegSoftVideoEncoder(SoftVideoEncoderOptions options)
    : impl_(std::make_unique<Impl>(options)) {}

FFmpegSoftVideoEncoder::~FFmpegSoftVideoEncoder() = default;

hal::VideoEncoderCapabilities FFmpegSoftVideoEncoder::query_capabilities() const noexcept {
  return impl_->query_capabilities();
}

core::Status FFmpegSoftVideoEncoder::configure(const hal::VideoEncoderConfig& config) {
  return impl_->configure(config);
}

core::Status FFmpegSoftVideoEncoder::submit_frame(const core::FrameRef& frame,
                                                  std::chrono::nanoseconds pts) {
  return impl_->submit_frame(frame, pts);
}

core::Status FFmpegSoftVideoEncoder::submit_frame_ticks(const core::FrameRef& frame,
                                                        std::int64_t pts_ticks,
                                                        std::uint32_t time_base_num,
                                                        std::uint32_t time_base_den) {
  return impl_->submit_frame_ticks(frame, pts_ticks, time_base_num, time_base_den);
}

core::Task<core::Expected<hal::EncodedPacket>> FFmpegSoftVideoEncoder::retrieve_packet() {
  co_return impl_->retrieve_packet_sync();
}

core::Status FFmpegSoftVideoEncoder::flush() { return impl_->flush(); }

std::chrono::nanoseconds FFmpegSoftVideoEncoder::latency() const noexcept {
  return impl_->latency();
}

hal::VideoStreamParams FFmpegSoftVideoEncoder::stream_params() const {
  return impl_->stream_params();
}

std::string_view FFmpegSoftVideoEncoder::backend_name() const noexcept {
  return impl_->backend_name();
}

}  // namespace yacut::ffmpeg
