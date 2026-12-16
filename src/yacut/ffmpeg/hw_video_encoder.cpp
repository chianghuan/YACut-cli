// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/ffmpeg/hw_video_encoder.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/buffer.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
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
constexpr std::uint32_t kMaxHwWidth = 8192;
constexpr std::uint32_t kMaxHwHeight = 4320;
constexpr std::uint32_t kMaxHwSessions = 8;

std::vector<const char*> candidate_names_for_platform(hal::VideoCodec codec) {
#if defined(_WIN32)
  switch (codec) {
    case hal::VideoCodec::h264:
      return {"h264_nvenc", "h264_qsv", "h264_amf", "h264_mf"};
    case hal::VideoCodec::hevc:
      return {"hevc_nvenc", "hevc_qsv", "hevc_amf", "hevc_mf"};
    case hal::VideoCodec::av1:
      return {"av1_nvenc", "av1_qsv", "av1_amf", "av1_mf"};
    case hal::VideoCodec::vp9:
      return {"vp9_qsv"};
    case hal::VideoCodec::prores:
      return {};
  }
#elif defined(__linux__)
  switch (codec) {
    case hal::VideoCodec::h264:
      return {"h264_nvenc", "h264_vaapi", "h264_v4l2m2m"};
    case hal::VideoCodec::hevc:
      return {"hevc_nvenc", "hevc_vaapi", "hevc_v4l2m2m"};
    case hal::VideoCodec::av1:
      return {"av1_nvenc", "av1_vaapi"};
    case hal::VideoCodec::vp9:
      return {"vp9_vaapi", "vp9_qsv"};
    case hal::VideoCodec::prores:
      return {};
  }
#elif defined(__APPLE__)
  switch (codec) {
    case hal::VideoCodec::h264:
      return {"h264_videotoolbox"};
    case hal::VideoCodec::hevc:
      return {"hevc_videotoolbox"};
    case hal::VideoCodec::prores:
      return {"prores_videotoolbox"};
    case hal::VideoCodec::av1:
    case hal::VideoCodec::vp9:
      return {};
  }
#else
  (void)codec;
#endif
  return {};
}

bool codec_supports_pix_fmt(const AVCodec* codec, AVPixelFormat target) noexcept {
  if (codec == nullptr) {
    return false;
  }
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
  const void* raw_fmts = nullptr;
  int count = 0;
  if (avcodec_get_supported_config(nullptr, codec, AV_CODEC_CONFIG_PIX_FORMAT, 0, &raw_fmts,
                                   &count) >= 0 &&
      raw_fmts != nullptr && count > 0) {
    const auto* fmts = static_cast<const AVPixelFormat*>(raw_fmts);
    for (int i = 0; i < count; ++i) {
      if (fmts[i] == target) {
        return true;
      }
    }
    return false;
  }
#else
  if (codec->pix_fmts != nullptr) {
    for (const AVPixelFormat* p = codec->pix_fmts; *p != AV_PIX_FMT_NONE; ++p) {
      if (*p == target) {
        return true;
      }
    }
    return false;
  }
#endif
  return true;
}

int quality_to_qp(const hal::VideoEncoderConfig& config) noexcept {
  if (config.rate_control == hal::VideoRateControlMode::constant_quality) {
    const float q = std::clamp(config.quality, 0.0F, 1.0F);
    return std::clamp(static_cast<int>(std::lround(40.0 - q * 24.0)), 14, 42);
  }
  switch (config.quality_preset) {
    case hal::VideoQualityPreset::low:
      return 30;
    case hal::VideoQualityPreset::standard:
      return 25;
    case hal::VideoQualityPreset::high:
      return 20;
    case hal::VideoQualityPreset::ultra:
      return 16;
  }
  return 20;
}

bool ends_with(std::string_view text, std::string_view suffix) noexcept {
  return text.size() >= suffix.size() &&
         text.substr(text.size() - suffix.size()) == suffix;
}

}  // namespace

std::vector<std::string> probe_hw_video_encoder_candidates(hal::VideoCodec codec) {
  std::vector<std::string> available;
  for (const char* name : candidate_names_for_platform(codec)) {
    if (avcodec_find_encoder_by_name(name) != nullptr) {
      available.emplace_back(name);
    }
  }
  return available;
}

class FFmpegHwVideoEncoder::Impl {
 public:
  ~Impl() { close(); }

  hal::VideoEncoderCapabilities query_capabilities() const noexcept {
    return hal::VideoEncoderCapabilities{
        .codec = hal::VideoCodec::h264,
        .max_width = kMaxHwWidth,
        .max_height = kMaxHwHeight,
        .max_session_count = kMaxHwSessions,
        .supports_hdr = true,
    };
  }

  core::Status configure(const hal::VideoEncoderConfig& config) {
    if (config.width < 2 || config.height < 2 || (config.width & 1U) != 0U ||
        (config.height & 1U) != 0U || config.fps_numerator == 0 || config.fps_denominator == 0) {
      return core::ErrorCode::invalid_argument;
    }
    if (config.width > kMaxHwWidth || config.height > kMaxHwHeight) {
      return core::ErrorCode::unsupported_format;
    }
    if (config.input_color.bit_depth == hal::BitDepth::bit12) {
      return core::ErrorCode::unsupported_format;
    }
    if (config.preserve_alpha || config.profile == hal::VideoProfile::prores_4444 ||
        config.profile == hal::VideoProfile::prores_4444_xq) {
      // NVENC / QSV / AMF / VAAPI / MediaFoundation 均不支持带 Alpha 通道编码，交由软编或 Apple VideoToolbox。
      return core::ErrorCode::unsupported_format;
    }
    const bool is_10bit = (config.input_color.bit_depth == hal::BitDepth::bit10 ||
                           config.profile == hal::VideoProfile::hevc_main10);
    if (is_10bit && config.codec == hal::VideoCodec::h264) {
      return core::ErrorCode::unsupported_format;
    }

    close();

    const hal::ColorInfo color = normalize_encoder_color(
        config.input_color, is_10bit ? hal::BitDepth::bit10 : hal::BitDepth::bit8);

    const hal::ExportVideoTimeBase tb =
        hal::compute_export_video_time_base(config.fps_numerator, config.fps_denominator);

    for (const char* name : candidate_names_for_platform(config.codec)) {
      const AVCodec* codec = avcodec_find_encoder_by_name(name);
      if (codec == nullptr) {
        continue;
      }
      if (try_open_candidate(codec, name, config, color, tb, is_10bit)) {
        config_ = config;
        effective_color_ = color;
        time_base_ = tb;
        backend_name_ = std::string("ffmpeg-") + name;
        flushed_ = false;
        configured_ = true;
        return {};
      }
      close();
    }

    return core::ErrorCode::unsupported_format;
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
        (context_ != nullptr && context_->max_b_frames > 0) ? (context_->max_b_frames + 2) : 2;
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
  bool try_open_candidate(const AVCodec* codec, std::string_view name,
                          const hal::VideoEncoderConfig& config, const hal::ColorInfo& color,
                          const hal::ExportVideoTimeBase& tb, bool is_10bit) {
    const bool is_vaapi = ends_with(name, "_vaapi");
    const bool is_nvenc = ends_with(name, "_nvenc");
    const bool is_qsv = ends_with(name, "_qsv");
    const bool is_amf = ends_with(name, "_amf");
    const bool is_mf = ends_with(name, "_mf");
    const bool is_v4l2 = ends_with(name, "_v4l2m2m");

    AVPixelFormat sw_fmt = AV_PIX_FMT_NONE;
    if (is_10bit) {
      if (is_vaapi || codec_supports_pix_fmt(codec, AV_PIX_FMT_P010LE)) {
        sw_fmt = AV_PIX_FMT_P010LE;
      } else {
        return false;
      }
    } else {
      if (is_vaapi || codec_supports_pix_fmt(codec, AV_PIX_FMT_NV12)) {
        sw_fmt = AV_PIX_FMT_NV12;
      } else if (codec_supports_pix_fmt(codec, AV_PIX_FMT_YUV420P)) {
        sw_fmt = AV_PIX_FMT_YUV420P;
      } else {
        return false;
      }
    }

    context_ = avcodec_alloc_context3(codec);
    if (context_ == nullptr) {
      return false;
    }

    context_->width = static_cast<int>(config.width);
    context_->height = static_cast<int>(config.height);
    context_->time_base = AVRational{1, static_cast<int>(tb.timescale)};
    context_->framerate = AVRational{static_cast<int>(tb.fps_num), static_cast<int>(tb.fps_den)};
    context_->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (config.closed_gop) {
      context_->flags |= AV_CODEC_FLAG_CLOSED_GOP;
    }
    context_->color_primaries = to_av_color_primaries(color.primaries);
    context_->color_trc = to_av_color_transfer(color.transfer);
    context_->colorspace = to_av_color_space(color.matrix);
    context_->color_range = to_av_color_range(color.range);

    if (is_vaapi) {
      if (av_hwdevice_ctx_create(&hw_device_ctx_, AV_HWDEVICE_TYPE_VAAPI, nullptr, nullptr, 0) <
              0 ||
          hw_device_ctx_ == nullptr) {
        return false;
      }
      hw_frames_ctx_ = av_hwframe_ctx_alloc(hw_device_ctx_);
      if (hw_frames_ctx_ == nullptr) {
        return false;
      }
      auto* frames_ctx = reinterpret_cast<AVHWFramesContext*>(hw_frames_ctx_->data);
      frames_ctx->format = AV_PIX_FMT_VAAPI;
      frames_ctx->sw_format = sw_fmt;
      frames_ctx->width = static_cast<int>(config.width);
      frames_ctx->height = static_cast<int>(config.height);
      frames_ctx->initial_pool_size = 8;
      if (av_hwframe_ctx_init(hw_frames_ctx_) < 0) {
        return false;
      }
      context_->hw_frames_ctx = av_buffer_ref(hw_frames_ctx_);
      context_->pix_fmt = AV_PIX_FMT_VAAPI;
      use_vaapi_upload_ = true;
    } else {
      context_->pix_fmt = sw_fmt;
      use_vaapi_upload_ = false;
    }

    apply_gop_and_bframes(context_, config, /*force_all_intra=*/false,
                          /*force_no_bframes=*/is_v4l2);

    // 按各厂商硬件编码器映射速度档位与码控参数。
    const hal::VideoRateControlMode mode =
        (config.rate_control == hal::VideoRateControlMode::preset_auto && config.bitrate > 0)
            ? hal::VideoRateControlMode::vbr
            : config.rate_control;
    const int qp = quality_to_qp(config);
    const std::uint64_t target_br =
        config.bitrate > 0 ? config.bitrate : core::estimate_auto_video_bitrate(config);
    const std::uint64_t max_br =
        config.max_bitrate > 0 ? std::max(config.max_bitrate, target_br) : (target_br * 3U / 2U);

    if (is_nvenc) {
      const char* preset = config.speed_preset == hal::EncoderSpeedPreset::fast     ? "p1"
                           : config.speed_preset == hal::EncoderSpeedPreset::quality ? "p6"
                                                                                     : "p4";
      av_opt_set(context_->priv_data, "preset", preset, 0);
      if (mode == hal::VideoRateControlMode::preset_auto ||
          mode == hal::VideoRateControlMode::constant_quality) {
        av_opt_set(context_->priv_data, "rc", "vbr", 0);
        av_opt_set_int(context_->priv_data, "cq", qp, 0);
        context_->bit_rate = 0;
      } else if (mode == hal::VideoRateControlMode::cbr) {
        av_opt_set(context_->priv_data, "rc", "cbr", 0);
        context_->bit_rate = static_cast<std::int64_t>(target_br);
        context_->rc_max_rate = static_cast<std::int64_t>(target_br);
        context_->rc_buffer_size = static_cast<int>(
            std::min<std::uint64_t>(target_br, static_cast<std::uint64_t>(INT32_MAX)));
      } else {
        av_opt_set(context_->priv_data, "rc", "vbr", 0);
        context_->bit_rate = static_cast<std::int64_t>(target_br);
        context_->rc_max_rate = static_cast<std::int64_t>(max_br);
      }
    } else if (is_qsv) {
      const char* preset = config.speed_preset == hal::EncoderSpeedPreset::fast     ? "veryfast"
                           : config.speed_preset == hal::EncoderSpeedPreset::quality ? "slow"
                                                                                     : "medium";
      av_opt_set(context_->priv_data, "preset", preset, 0);
      if (mode == hal::VideoRateControlMode::preset_auto ||
          mode == hal::VideoRateControlMode::constant_quality) {
        av_opt_set_int(context_->priv_data, "global_quality", qp, 0);
      } else {
        context_->bit_rate = static_cast<std::int64_t>(target_br);
        context_->rc_max_rate = static_cast<std::int64_t>(
            mode == hal::VideoRateControlMode::cbr ? target_br : max_br);
      }
    } else if (is_amf) {
      const char* quality = config.speed_preset == hal::EncoderSpeedPreset::fast     ? "speed"
                            : config.speed_preset == hal::EncoderSpeedPreset::quality ? "quality"
                                                                                      : "balanced";
      av_opt_set(context_->priv_data, "quality", quality, 0);
      if (mode == hal::VideoRateControlMode::preset_auto ||
          mode == hal::VideoRateControlMode::constant_quality) {
        av_opt_set(context_->priv_data, "rc", "cqp", 0);
        av_opt_set_int(context_->priv_data, "qp_i", qp, 0);
        av_opt_set_int(context_->priv_data, "qp_p", qp, 0);
      } else if (mode == hal::VideoRateControlMode::cbr) {
        av_opt_set(context_->priv_data, "rc", "cbr", 0);
        context_->bit_rate = static_cast<std::int64_t>(target_br);
      } else {
        av_opt_set(context_->priv_data, "rc", "vbr_peak", 0);
        context_->bit_rate = static_cast<std::int64_t>(target_br);
        context_->rc_max_rate = static_cast<std::int64_t>(max_br);
      }
    } else if (is_mf) {
      if (mode == hal::VideoRateControlMode::cbr) {
        av_opt_set(context_->priv_data, "rate_control", "cbr", 0);
        context_->bit_rate = static_cast<std::int64_t>(target_br);
      } else if (mode == hal::VideoRateControlMode::vbr) {
        av_opt_set(context_->priv_data, "rate_control", "u_vbr", 0);
        context_->bit_rate = static_cast<std::int64_t>(target_br);
      } else {
        const int mf_q = std::clamp(100 - qp * 2, 20, 95);
        av_opt_set(context_->priv_data, "rate_control", "quality", 0);
        av_opt_set_int(context_->priv_data, "quality", mf_q, 0);
      }
    } else if (is_vaapi) {
      if (mode == hal::VideoRateControlMode::preset_auto ||
          mode == hal::VideoRateControlMode::constant_quality) {
        av_opt_set(context_->priv_data, "rc_mode", "CQP", 0);
        av_opt_set_int(context_->priv_data, "qp", qp, 0);
      } else {
        av_opt_set(context_->priv_data, "rc_mode",
                   mode == hal::VideoRateControlMode::cbr ? "CBR" : "VBR", 0);
        context_->bit_rate = static_cast<std::int64_t>(target_br);
        context_->rc_max_rate = static_cast<std::int64_t>(
            mode == hal::VideoRateControlMode::cbr ? target_br : max_br);
      }
    } else {
      // V4L2 M2M / VideoToolbox 等统一走 bit_rate。
      context_->bit_rate = static_cast<std::int64_t>(target_br);
    }

    if (avcodec_open2(context_, codec, nullptr) < 0) {
      return false;
    }

    sw_frame_ = av_frame_alloc();
    packet_ = av_packet_alloc();
    if (sw_frame_ == nullptr || packet_ == nullptr) {
      return false;
    }
    sw_frame_->format = sw_fmt;
    sw_frame_->width = static_cast<int>(config.width);
    sw_frame_->height = static_cast<int>(config.height);
    if (av_frame_get_buffer(sw_frame_, 32) < 0) {
      return false;
    }
    if (use_vaapi_upload_) {
      hw_frame_ = av_frame_alloc();
      if (hw_frame_ == nullptr) {
        return false;
      }
    }

    return extract_encoder_extradata(context_, config.codec, parameter_sets_, raw_extradata_);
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
            pack_cpu_texture_to_avframe(*validated.value(), effective_color_, sw_frame_);
        !packed.ok()) {
      return packed;
    }

    AVFrame* frame_to_send = sw_frame_;
    if (use_vaapi_upload_) {
      av_frame_unref(hw_frame_);
      if (av_hwframe_get_buffer(hw_frames_ctx_, hw_frame_, 0) < 0) {
        return core::ErrorCode::encode_failed;
      }
      if (av_hwframe_transfer_data(hw_frame_, sw_frame_, 0) < 0) {
        return core::ErrorCode::encode_failed;
      }
      frame_to_send = hw_frame_;
    }

    return stamp_and_send_frame(context_, frame_to_send, pts_ticks, time_base_.ticks_per_frame);
  }

  void close() noexcept {
    if (packet_ != nullptr) {
      av_packet_free(&packet_);
    }
    if (hw_frame_ != nullptr) {
      av_frame_free(&hw_frame_);
    }
    if (sw_frame_ != nullptr) {
      av_frame_free(&sw_frame_);
    }
    if (context_ != nullptr) {
      avcodec_free_context(&context_);
    }
    if (hw_frames_ctx_ != nullptr) {
      av_buffer_unref(&hw_frames_ctx_);
    }
    if (hw_device_ctx_ != nullptr) {
      av_buffer_unref(&hw_device_ctx_);
    }
    parameter_sets_.clear();
    raw_extradata_.clear();
    backend_name_.clear();
    use_vaapi_upload_ = false;
    flushed_ = false;
    configured_ = false;
  }

  AVCodecContext* context_ = nullptr;
  AVBufferRef* hw_device_ctx_ = nullptr;
  AVBufferRef* hw_frames_ctx_ = nullptr;
  AVFrame* sw_frame_ = nullptr;
  AVFrame* hw_frame_ = nullptr;
  AVPacket* packet_ = nullptr;
  ParameterSetStore parameter_sets_;
  std::vector<std::uint8_t> raw_extradata_;
  hal::VideoEncoderConfig config_;
  hal::ExportVideoTimeBase time_base_{};
  hal::ColorInfo effective_color_;
  std::string backend_name_;
  bool use_vaapi_upload_ = false;
  bool flushed_ = false;
  bool configured_ = false;
};

FFmpegHwVideoEncoder::FFmpegHwVideoEncoder() : impl_(std::make_unique<Impl>()) {}

FFmpegHwVideoEncoder::~FFmpegHwVideoEncoder() = default;

hal::VideoEncoderCapabilities FFmpegHwVideoEncoder::query_capabilities() const noexcept {
  return impl_->query_capabilities();
}

core::Status FFmpegHwVideoEncoder::configure(const hal::VideoEncoderConfig& config) {
  return impl_->configure(config);
}

core::Status FFmpegHwVideoEncoder::submit_frame(const core::FrameRef& frame,
                                                std::chrono::nanoseconds pts) {
  return impl_->submit_frame(frame, pts);
}

core::Status FFmpegHwVideoEncoder::submit_frame_ticks(const core::FrameRef& frame,
                                                      std::int64_t pts_ticks,
                                                      std::uint32_t time_base_num,
                                                      std::uint32_t time_base_den) {
  return impl_->submit_frame_ticks(frame, pts_ticks, time_base_num, time_base_den);
}

core::Task<core::Expected<hal::EncodedPacket>> FFmpegHwVideoEncoder::retrieve_packet() {
  co_return impl_->retrieve_packet_sync();
}

core::Status FFmpegHwVideoEncoder::flush() { return impl_->flush(); }

std::chrono::nanoseconds FFmpegHwVideoEncoder::latency() const noexcept {
  return impl_->latency();
}

hal::VideoStreamParams FFmpegHwVideoEncoder::stream_params() const {
  return impl_->stream_params();
}

std::string_view FFmpegHwVideoEncoder::backend_name() const noexcept {
  return impl_->backend_name();
}

}  // namespace yacut::ffmpeg
