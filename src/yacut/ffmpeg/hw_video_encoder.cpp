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
#if defined(_WIN32)
#include <libavutil/hwcontext_d3d11va.h>
#elif defined(__linux__)
#include <libavutil/hwcontext_drm.h>
#endif
}

#if defined(_WIN32)
#include <d3d11_1.h>
#endif

#include "yacut/core/pixel_pack_utils.hpp"
#include "yacut/ffmpeg/color_mapping.hpp"
#include "yacut/ffmpeg/parameter_sets.hpp"
#include "yacut/ffmpeg/video_encoder_common.hpp"
#include "yacut/hal/external_platform_buffer.hpp"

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
      if (try_open_candidate(codec, name, config, color, tb, is_10bit, /*try_d3d11_hw=*/true) ||
          (close(),
           try_open_candidate(codec, name, config, color, tb, is_10bit, /*try_d3d11_hw=*/false))) {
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

  bool accepts_platform_buffer() const noexcept {
    return configured_ &&
           (hw_upload_mode_ == HwUploadMode::d3d11 || hw_upload_mode_ == HwUploadMode::vaapi);
  }

 private:
  enum class HwUploadMode : std::uint8_t { none = 0, vaapi, d3d11 };

  bool try_open_candidate(const AVCodec* codec, std::string_view name,
                          const hal::VideoEncoderConfig& config, const hal::ColorInfo& color,
                          const hal::ExportVideoTimeBase& tb, bool is_10bit, bool try_d3d11_hw) {
    const bool is_vaapi = ends_with(name, "_vaapi");
    const bool is_nvenc = ends_with(name, "_nvenc");
    const bool is_qsv = ends_with(name, "_qsv");
    const bool is_amf = ends_with(name, "_amf");
    const bool is_mf = ends_with(name, "_mf");
    const bool is_v4l2 = ends_with(name, "_v4l2m2m");

#if defined(_WIN32)
    const bool want_d3d11 =
        try_d3d11_hw && (is_nvenc || is_qsv || is_amf) &&
        codec_supports_pix_fmt(codec, AV_PIX_FMT_D3D11);
#else
    (void)try_d3d11_hw;
    const bool want_d3d11 = false;
#endif
    if (!want_d3d11 && try_d3d11_hw && !is_vaapi) {
      // 无 D3D11 硬件输入可用时，跳过第一次尝试，直接进入常规路径。
      return false;
    }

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
      hw_upload_mode_ = HwUploadMode::vaapi;
    } else if (want_d3d11) {
#if defined(_WIN32)
      if (av_hwdevice_ctx_create(&hw_device_ctx_, AV_HWDEVICE_TYPE_D3D11VA, nullptr, nullptr, 0) <
              0 ||
          hw_device_ctx_ == nullptr) {
        return false;
      }
      hw_frames_ctx_ = av_hwframe_ctx_alloc(hw_device_ctx_);
      if (hw_frames_ctx_ == nullptr) {
        return false;
      }
      auto* frames_ctx = reinterpret_cast<AVHWFramesContext*>(hw_frames_ctx_->data);
      frames_ctx->format = AV_PIX_FMT_D3D11;
      frames_ctx->sw_format = sw_fmt;
      frames_ctx->width = static_cast<int>(config.width);
      frames_ctx->height = static_cast<int>(config.height);
      frames_ctx->initial_pool_size = 0;
      auto* d3d11_frames = static_cast<AVD3D11VAFramesContext*>(frames_ctx->hwctx);
      if (d3d11_frames != nullptr) {
        d3d11_frames->BindFlags = D3D11_BIND_SHADER_RESOURCE;
      }
      if (av_hwframe_ctx_init(hw_frames_ctx_) < 0) {
        return false;
      }
      context_->hw_frames_ctx = av_buffer_ref(hw_frames_ctx_);
      context_->pix_fmt = AV_PIX_FMT_D3D11;
      hw_upload_mode_ = HwUploadMode::d3d11;
#else
      return false;
#endif
    } else {
      context_->pix_fmt = sw_fmt;
      hw_upload_mode_ = HwUploadMode::none;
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
        config.bitrate > 0 ? config.bitrate : hal::estimate_auto_video_bitrate(config);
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
    if (hw_upload_mode_ != HwUploadMode::none) {
      hw_frame_ = av_frame_alloc();
      if (hw_frame_ == nullptr) {
        return false;
      }
    }

    return extract_encoder_extradata(context_, config.codec, parameter_sets_, raw_extradata_);
  }

  core::Status submit_platform_buffer(const hal::GpuTexture& tex, std::int64_t pts_ticks) {
    const auto* box = static_cast<const hal::ExternalPlatformBufferBox*>(tex.native_texture);
    if (box == nullptr || box->magic != hal::kExternalPlatformBufferMagic ||
        box->width != config_.width || box->height != config_.height) {
      return core::ErrorCode::unsupported_format;
    }
    const bool expect_p010 = (sw_frame_ != nullptr && sw_frame_->format == AV_PIX_FMT_P010LE);
    const hal::PixelFormat expected_fmt =
        expect_p010 ? hal::PixelFormat::p010 : hal::PixelFormat::nv12;
    if (box->format != expected_fmt) {
      return core::ErrorCode::unsupported_format;
    }

#if defined(_WIN32)
    if (hw_upload_mode_ == HwUploadMode::d3d11 &&
        box->kind == hal::ExternalMemoryHandleKind::win32_nt_handle &&
        box->win32_nt_handle != nullptr && hw_device_ctx_ != nullptr && hw_frames_ctx_ != nullptr) {
      auto* dev_ctx_base = reinterpret_cast<AVHWDeviceContext*>(hw_device_ctx_->data);
      auto* d3d_ctx = static_cast<AVD3D11VADeviceContext*>(dev_ctx_base->hwctx);
      if (d3d_ctx == nullptr || d3d_ctx->device == nullptr || d3d_ctx->device_context == nullptr) {
        return core::ErrorCode::unsupported_format;
      }
      struct D3D11LockGuard {
        AVD3D11VADeviceContext* ctx;
        explicit D3D11LockGuard(AVD3D11VADeviceContext* c) : ctx(c) {
          if (ctx != nullptr && ctx->lock != nullptr) ctx->lock(ctx->lock_ctx);
        }
        ~D3D11LockGuard() {
          if (ctx != nullptr && ctx->unlock != nullptr) ctx->unlock(ctx->lock_ctx);
        }
      } lock_guard(d3d_ctx);

      ID3D11Texture2D* shared_tex = nullptr;
      for (const D3D11SharedCacheEntry& e : d3d11_shared_cache_) {
        if (e.nt_handle == box->win32_nt_handle) {
          shared_tex = e.texture;
          break;
        }
      }
      if (shared_tex == nullptr) {
        ID3D11Device1* dev1 = nullptr;
        if (FAILED(d3d_ctx->device->QueryInterface(__uuidof(ID3D11Device1),
                                                   reinterpret_cast<void**>(&dev1))) ||
            dev1 == nullptr) {
          return core::ErrorCode::unsupported_format;
        }
        const HRESULT hr = dev1->OpenSharedResource1(
            static_cast<HANDLE>(box->win32_nt_handle), __uuidof(ID3D11Texture2D),
            reinterpret_cast<void**>(&shared_tex));
        dev1->Release();
        if (FAILED(hr) || shared_tex == nullptr) {
          return core::ErrorCode::unsupported_format;
        }
        if (d3d11_shared_cache_.size() >= 8U) {
          if (d3d11_shared_cache_.front().texture != nullptr) {
            d3d11_shared_cache_.front().texture->Release();
          }
          d3d11_shared_cache_.erase(d3d11_shared_cache_.begin());
        }
        d3d11_shared_cache_.push_back(D3D11SharedCacheEntry{box->win32_nt_handle, shared_tex});
      }

      av_frame_unref(hw_frame_);
      if (av_hwframe_get_buffer(hw_frames_ctx_, hw_frame_, 0) < 0) {
        return core::ErrorCode::encode_failed;
      }
      auto* dst_tex = reinterpret_cast<ID3D11Texture2D*>(hw_frame_->data[0]);
      const UINT dst_idx = static_cast<UINT>(reinterpret_cast<std::uintptr_t>(hw_frame_->data[1]));
      if (dst_tex == nullptr) {
        return core::ErrorCode::encode_failed;
      }
      d3d_ctx->device_context->CopySubresourceRegion(dst_tex, dst_idx, 0, 0, 0, shared_tex,
                                                     box->subresource_index, nullptr);
      d3d_ctx->device_context->Flush();
      return stamp_and_send_frame(context_, hw_frame_, pts_ticks, time_base_.ticks_per_frame);
    }
#elif defined(__linux__)
    if (hw_upload_mode_ == HwUploadMode::vaapi &&
        box->kind == hal::ExternalMemoryHandleKind::linux_dma_buf && box->object_count > 0 &&
        box->object_fds[0] >= 0 && box->plane_count >= 2 && hw_frames_ctx_ != nullptr) {
      constexpr std::uint32_t kDrmFormatNv12 = 0x3231564EU;
      constexpr std::uint32_t kDrmFormatP010 = 0x30313050U;
      AVDRMFrameDescriptor drm_desc{};
      drm_desc.nb_objects = 1;
      drm_desc.objects[0].fd = box->object_fds[0];
      drm_desc.objects[0].size = static_cast<size_t>(box->object_sizes[0]);
      drm_desc.objects[0].format_modifier = box->object_modifiers[0];
      drm_desc.nb_layers = 1;
      drm_desc.layers[0].format = expect_p010 ? kDrmFormatP010 : kDrmFormatNv12;
      drm_desc.layers[0].nb_planes = 2;
      drm_desc.layers[0].planes[0].object_index = 0;
      drm_desc.layers[0].planes[0].offset = box->plane_offset[0];
      drm_desc.layers[0].planes[0].pitch = box->plane_pitch[0];
      drm_desc.layers[0].planes[1].object_index = 0;
      drm_desc.layers[0].planes[1].offset = box->plane_offset[1];
      drm_desc.layers[0].planes[1].pitch = box->plane_pitch[1];

      AVFrame* drm_frame = av_frame_alloc();
      if (drm_frame == nullptr) {
        return core::ErrorCode::encode_failed;
      }
      drm_frame->format = AV_PIX_FMT_DRM_PRIME;
      drm_frame->width = static_cast<int>(config_.width);
      drm_frame->height = static_cast<int>(config_.height);
      drm_frame->data[0] = reinterpret_cast<std::uint8_t*>(&drm_desc);

      av_frame_unref(hw_frame_);
      hw_frame_->format = AV_PIX_FMT_VAAPI;
      hw_frame_->hw_frames_ctx = av_buffer_ref(hw_frames_ctx_);
      const int map_ret = av_hwframe_map(hw_frame_, drm_frame, AV_HWFRAME_MAP_READ);
      av_frame_free(&drm_frame);
      if (map_ret < 0) {
        return core::ErrorCode::unsupported_format;
      }
      return stamp_and_send_frame(context_, hw_frame_, pts_ticks, time_base_.ticks_per_frame);
    }
#endif
    return core::ErrorCode::unsupported_format;
  }

  core::Status submit_frame_internal(const core::FrameRef& frame, std::int64_t pts_ticks) {
    if (!configured_ || context_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    if (flushed_) {
      return core::ErrorCode::invalid_argument;
    }
    if (const auto* gpu_tex = frame.as<hal::GpuTexture>();
        gpu_tex != nullptr && gpu_tex->kind == hal::TextureKind::platform_buffer) {
      return submit_platform_buffer(*gpu_tex, pts_ticks);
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
    if (hw_upload_mode_ != HwUploadMode::none) {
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
#if defined(_WIN32)
    for (D3D11SharedCacheEntry& e : d3d11_shared_cache_) {
      if (e.texture != nullptr) {
        e.texture->Release();
      }
    }
    d3d11_shared_cache_.clear();
#endif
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
    hw_upload_mode_ = HwUploadMode::none;
    flushed_ = false;
    configured_ = false;
  }

#if defined(_WIN32)
  struct D3D11SharedCacheEntry {
    void* nt_handle = nullptr;
    ID3D11Texture2D* texture = nullptr;
  };
  std::vector<D3D11SharedCacheEntry> d3d11_shared_cache_;
#endif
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
  HwUploadMode hw_upload_mode_ = HwUploadMode::none;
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

bool FFmpegHwVideoEncoder::accepts_platform_buffer() const noexcept {
  return impl_->accepts_platform_buffer();
}

}  // namespace yacut::ffmpeg
