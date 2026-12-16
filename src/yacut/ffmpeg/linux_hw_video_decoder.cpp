// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/ffmpeg/linux_hw_video_decoder.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <deque>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/ffmpeg/color_mapping.hpp"
#include "yacut/hal/external_platform_buffer.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#if defined(__linux__)
#include <libavutil/hwcontext_drm.h>
#endif
#include <libavutil/pixfmt.h>
}

namespace yacut::ffmpeg {
namespace {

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
  if (lower == "h264" || lower == "avc" || lower == "avc1") return "h264";
  if (lower == "hevc" || lower == "h265" || lower == "hvc1" || lower == "hev1") return "hevc";
  if (lower == "av1" || lower == "av01") return "av1";
  if (lower == "vp9" || lower == "vp09") return "vp9";
  if (lower == "vp8" || lower == "vp08") return "vp8";
  if (lower == "mjpeg" || lower == "mjpg") return "mjpeg";
  if (lower == "mpeg4" || lower == "mp4v" || lower == "xvid" || lower == "divx") return "mpeg4";
  if (lower == "mpeg2video" || lower == "mpeg2" || lower == "mpg2") return "mpeg2video";
  if (lower == "vc1" || lower == "wvc1") return "vc1";
  if (lower == "wmv3") return "wmv3";
  return lower;
}

#if defined(__linux__)

constexpr AVRational kNanosecondsTimeBase{1, 1'000'000'000};
constexpr std::uint32_t kMaxDimension = 8192;

AVCodecID codec_id_for_canonical(std::string_view canonical) noexcept {
  if (canonical == "h264") return AV_CODEC_ID_H264;
  if (canonical == "hevc") return AV_CODEC_ID_HEVC;
  if (canonical == "av1") return AV_CODEC_ID_AV1;
  if (canonical == "vp9") return AV_CODEC_ID_VP9;
  if (canonical == "vp8") return AV_CODEC_ID_VP8;
  if (canonical == "mjpeg") return AV_CODEC_ID_MJPEG;
  if (canonical == "mpeg4") return AV_CODEC_ID_MPEG4;
  if (canonical == "mpeg2video") return AV_CODEC_ID_MPEG2VIDEO;
  if (canonical == "vc1") return AV_CODEC_ID_VC1;
  if (canonical == "wmv3") return AV_CODEC_ID_WMV3;
  return AV_CODEC_ID_NONE;
}

const char* v4l2_decoder_name(std::string_view canonical) noexcept {
  if (canonical == "h264") return "h264_v4l2m2m";
  if (canonical == "hevc") return "hevc_v4l2m2m";
  if (canonical == "vp9") return "vp9_v4l2m2m";
  if (canonical == "vp8") return "vp8_v4l2m2m";
  if (canonical == "mjpeg") return "mjpeg_v4l2m2m";
  if (canonical == "mpeg4") return "mpeg4_v4l2m2m";
  if (canonical == "mpeg2video") return "mpeg2_v4l2m2m";
  if (canonical == "vc1") return "vc1_v4l2m2m";
  return nullptr;
}

const AVCodec* find_hw_device_codec(AVCodecID codec_id, AVHWDeviceType dev_type,
                                    AVPixelFormat& out_hw_pix_fmt) noexcept {
  out_hw_pix_fmt = AV_PIX_FMT_NONE;
  if (codec_id == AV_CODEC_ID_NONE) {
    return nullptr;
  }
  void* opaque = nullptr;
  while (const AVCodec* codec = av_codec_iterate(&opaque)) {
    if (!av_codec_is_decoder(codec) || codec->id != codec_id) {
      continue;
    }
    for (int i = 0;; ++i) {
      const AVCodecHWConfig* cfg = avcodec_get_hw_config(codec, i);
      if (cfg == nullptr) {
        break;
      }
      if ((cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) != 0 &&
          cfg->device_type == dev_type) {
        out_hw_pix_fmt = cfg->pix_fmt;
        return codec;
      }
    }
  }
  return nullptr;
}

LinuxHwDecoderCapabilityReport probe_linux_hw_once() {
  LinuxHwDecoderCapabilityReport report;
  static constexpr const char* kAllCodecs[] = {
      "h264", "hevc", "av1", "vp9", "vp8", "mjpeg", "mpeg4", "mpeg2video", "vc1", "wmv3",
  };
  auto is_10bit_capable = [](std::string_view c) noexcept {
    return c == "hevc" || c == "av1" || c == "vp9";
  };

  auto add_unique = [](std::vector<std::string>& vec, const char* name) {
    if (std::find(vec.begin(), vec.end(), name) == vec.end()) {
      vec.emplace_back(name);
    }
  };

  // 1. 探测 NVDEC（CUDA）
  AVBufferRef* cuda_dev = nullptr;
  if (av_hwdevice_ctx_create(&cuda_dev, AV_HWDEVICE_TYPE_CUDA, nullptr, nullptr, 0) >= 0 &&
      cuda_dev != nullptr) {
    av_buffer_unref(&cuda_dev);
    for (const char* name : kAllCodecs) {
      AVPixelFormat fmt = AV_PIX_FMT_NONE;
      if (find_hw_device_codec(codec_id_for_canonical(name), AV_HWDEVICE_TYPE_CUDA, fmt) !=
          nullptr) {
        add_unique(report.supported_codecs, name);
        if (is_10bit_capable(name)) {
          add_unique(report.supported_10bit_codecs, name);
        }
      }
    }
    if (!report.supported_codecs.empty()) {
      report.preferred_device = "cuda";
    }
  }

  // 2. 探测 VA-API（Intel / AMD）
  AVBufferRef* vaapi_dev = nullptr;
  if (av_hwdevice_ctx_create(&vaapi_dev, AV_HWDEVICE_TYPE_VAAPI, nullptr, nullptr, 0) >= 0 &&
      vaapi_dev != nullptr) {
    av_buffer_unref(&vaapi_dev);
    for (const char* name : kAllCodecs) {
      AVPixelFormat fmt = AV_PIX_FMT_NONE;
      if (find_hw_device_codec(codec_id_for_canonical(name), AV_HWDEVICE_TYPE_VAAPI, fmt) !=
          nullptr) {
        add_unique(report.supported_codecs, name);
        if (is_10bit_capable(name)) {
          add_unique(report.supported_10bit_codecs, name);
        }
      }
    }
    if (report.preferred_device.empty() && !report.supported_codecs.empty()) {
      report.preferred_device = "vaapi";
    }
  }

  // 3. 探测 V4L2 M2M（嵌入式 Linux SoC，如树莓派 / RK3588）
  for (const char* name : kAllCodecs) {
    const char* v4l2_name = v4l2_decoder_name(name);
    if (v4l2_name != nullptr && avcodec_find_decoder_by_name(v4l2_name) != nullptr) {
      add_unique(report.supported_codecs, name);
      if (report.preferred_device.empty()) {
        report.preferred_device = "v4l2m2m";
      }
    }
  }

  report.available = !report.supported_codecs.empty();
  return report;
}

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

bool avcc_to_annexb_into(std::span<const std::uint8_t> input, std::uint8_t* out) noexcept {
  std::size_t pos = 0;
  while (pos < input.size()) {
    if (input.size() - pos < 4) return false;
    const std::size_t len = (static_cast<std::size_t>(input[pos]) << 24) |
                            (static_cast<std::size_t>(input[pos + 1]) << 16) |
                            (static_cast<std::size_t>(input[pos + 2]) << 8) |
                            static_cast<std::size_t>(input[pos + 3]);
    pos += 4;
    if (len == 0 || len > input.size() - pos) return false;
    pos += len;
  }
  pos = 0;
  while (pos < input.size()) {
    const std::size_t len = (static_cast<std::size_t>(input[pos]) << 24) |
                            (static_cast<std::size_t>(input[pos + 1]) << 16) |
                            (static_cast<std::size_t>(input[pos + 2]) << 8) |
                            static_cast<std::size_t>(input[pos + 3]);
    out[pos] = 0;
    out[pos + 1] = 0;
    out[pos + 2] = 0;
    out[pos + 3] = 1;
    pos += 4;
    std::memcpy(out + pos, input.data() + pos, len);
    pos += len;
  }
  return true;
}

AVPixelFormat select_hw_pix_fmt(AVCodecContext* ctx, const AVPixelFormat* pix_fmts) {
  const auto target = static_cast<AVPixelFormat>(reinterpret_cast<std::intptr_t>(ctx->opaque));
  for (const AVPixelFormat* p = pix_fmts; *p != AV_PIX_FMT_NONE; ++p) {
    if (*p == target) {
      return *p;
    }
  }
  return AV_PIX_FMT_NONE;
}

    std::size_t semi_planar_bytes(std::uint32_t w, std::uint32_t h, std::size_t bps) noexcept {
      const std::size_t y_bytes = static_cast<std::size_t>(w) * h * bps;
      const std::size_t cw = (static_cast<std::size_t>(w) + 1U) / 2U;
      const std::size_t ch = (static_cast<std::size_t>(h) + 1U) / 2U;
      return y_bytes + cw * 2U * ch * bps;
    }

    bool copy_sw_frame_to_compact(const AVFrame* sw_frame, std::uint8_t* dst,
                                  hal::DecodedPixelFormat& out_fmt) noexcept {
      if (sw_frame == nullptr || sw_frame->width <= 0 || sw_frame->height <= 0 || dst == nullptr) {
        return false;
      }
      const auto w = static_cast<std::size_t>(sw_frame->width);
      const auto h = static_cast<std::size_t>(sw_frame->height);
      const auto cw = (w + 1U) / 2U;
      const auto ch = (h + 1U) / 2U;

      if (sw_frame->format == AV_PIX_FMT_NV12) {
        out_fmt = hal::DecodedPixelFormat::nv12;
        const std::size_t y_bytes = w * h;
        const std::size_t uv_row = cw * 2U;
        for (std::size_t y = 0; y < h; ++y) {
          std::memcpy(dst + y * w,
                      sw_frame->data[0] + y * static_cast<std::size_t>(sw_frame->linesize[0]), w);
        }
        std::uint8_t* uv_dst = dst + y_bytes;
        for (std::size_t cy = 0; cy < ch; ++cy) {
          std::memcpy(uv_dst + cy * uv_row,
                      sw_frame->data[1] + cy * static_cast<std::size_t>(sw_frame->linesize[1]),
                      uv_row);
        }
        return true;
      }
      if (sw_frame->format == AV_PIX_FMT_P010LE) {
        out_fmt = hal::DecodedPixelFormat::p010;
        const std::size_t y_row = w * 2U;
        const std::size_t uv_row = cw * 4U;
        for (std::size_t y = 0; y < h; ++y) {
          std::memcpy(dst + y * y_row,
                      sw_frame->data[0] + y * static_cast<std::size_t>(sw_frame->linesize[0]),
                      y_row);
        }
        std::uint8_t* uv_dst = dst + y_row * h;
        for (std::size_t cy = 0; cy < ch; ++cy) {
          std::memcpy(uv_dst + cy * uv_row,
                      sw_frame->data[1] + cy * static_cast<std::size_t>(sw_frame->linesize[1]),
                      uv_row);
        }
        return true;
      }
      if (sw_frame->format == AV_PIX_FMT_YUV420P) {
        out_fmt = hal::DecodedPixelFormat::nv12;
        const std::size_t y_bytes = w * h;
        const std::size_t uv_row = cw * 2U;
        for (std::size_t y = 0; y < h; ++y) {
          std::memcpy(dst + y * w,
                      sw_frame->data[0] + y * static_cast<std::size_t>(sw_frame->linesize[0]), w);
        }
        std::uint8_t* uv_dst = dst + y_bytes;
        for (std::size_t cy = 0; cy < ch; ++cy) {
          const std::uint8_t* u_src =
              sw_frame->data[1] + cy * static_cast<std::size_t>(sw_frame->linesize[1]);
          const std::uint8_t* v_src =
              sw_frame->data[2] + cy * static_cast<std::size_t>(sw_frame->linesize[2]);
          std::uint8_t* dst_row = uv_dst + cy * uv_row;
          for (std::size_t cx = 0; cx < cw; ++cx) {
            dst_row[cx * 2U + 0] = u_src[cx];
            dst_row[cx * 2U + 1] = v_src[cx];
          }
        }
        return true;
      }
      return false;
    }

#endif  // defined(__linux__)

}  // namespace

bool LinuxHwDecoderCapabilityReport::supports(std::string_view codec) const noexcept {
  const std::string canonical = canonical_codec_name(codec);
  return std::find(supported_codecs.begin(), supported_codecs.end(), canonical) !=
         supported_codecs.end();
}

bool LinuxHwDecoderCapabilityReport::supports_10bit(std::string_view codec) const noexcept {
  const std::string canonical = canonical_codec_name(codec);
  return std::find(supported_10bit_codecs.begin(), supported_10bit_codecs.end(), canonical) !=
         supported_10bit_codecs.end();
}

const LinuxHwDecoderCapabilityReport& probe_linux_hw_decoder_capabilities() {
#if defined(__linux__)
  static const LinuxHwDecoderCapabilityReport kReport = probe_linux_hw_once();
  return kReport;
#else
  static const LinuxHwDecoderCapabilityReport kEmpty{};
  return kEmpty;
#endif
}

class FFmpegLinuxHwVideoDecoder::Impl {
 public:
  explicit Impl(LinuxHwDecoderOptions options) : tracer_(std::move(options.tracer)) {}
  ~Impl() { close(); }

  hal::DecoderCapabilities query_capabilities() const noexcept {
#if defined(__linux__)
    const auto& report = probe_linux_hw_decoder_capabilities();
    return hal::DecoderCapabilities{
        .codec = report.available ? std::string_view("h264") : std::string_view(""),
        .max_width = report.available ? kMaxDimension : 0U,
        .max_height = report.available ? kMaxDimension : 0U,
        .max_session_count = report.available ? 8U : 0U,
        .supports_adaptive_resolution = true,
        .hardware_accelerated = true,
    };
#else
    return hal::DecoderCapabilities{};
#endif
  }

  bool supports_codec(std::string_view codec) const noexcept {
#if defined(__linux__)
    return probe_linux_hw_decoder_capabilities().supports(codec);
#else
    (void)codec;
    return false;
#endif
  }

  core::Status configure(const hal::DecoderConfig& config) {
#if !defined(__linux__)
    (void)config;
    return core::ErrorCode::unsupported_format;
#else
    if (config.width == 0 || config.height == 0 || config.selected_capabilities.codec.empty()) {
      return core::ErrorCode::invalid_argument;
    }
    if (config.width > kMaxDimension || config.height > kMaxDimension) {
      return core::ErrorCode::unsupported_format;
    }
    if (config.output_color.bit_depth == hal::BitDepth::bit12 || config.has_alpha) {
      return core::ErrorCode::unsupported_format;
    }
    const std::string canonical = canonical_codec_name(config.selected_capabilities.codec);
    const auto& report = probe_linux_hw_decoder_capabilities();
    if (!report.supports(canonical)) {
      return core::ErrorCode::unsupported_format;
    }
    const bool need_10bit =
        (config.output_color.bit_depth == hal::BitDepth::bit10 || config.output_color.hdr());
    if (need_10bit && !report.supports_10bit(canonical)) {
      return core::ErrorCode::unsupported_format;
    }

    close();

    const AVCodecID codec_id = codec_id_for_canonical(canonical);
    const bool is_nalu = (canonical == "h264" || canonical == "hevc");

    auto attach_extradata_for = [&](AVCodecContext& ctx) -> bool {
      if (is_nalu) {
        if (!config.parameter_sets.empty()) {
          return attach_annexb_extradata(ctx, config.parameter_sets);
        }
        return attach_raw_extradata(ctx, config.extradata);
      }
      return attach_raw_extradata(ctx, config.extradata);
    };

    auto try_open_device = [&](AVHWDeviceType dev_type) -> bool {
      AVPixelFormat hw_fmt = AV_PIX_FMT_NONE;
      const AVCodec* codec = find_hw_device_codec(codec_id, dev_type, hw_fmt);
      if (codec == nullptr || hw_fmt == AV_PIX_FMT_NONE) {
        return false;
      }
      if (av_hwdevice_ctx_create(&hw_device_ctx_, dev_type, nullptr, nullptr, 0) < 0 ||
          hw_device_ctx_ == nullptr) {
        return false;
      }
      context_ = avcodec_alloc_context3(codec);
      if (context_ == nullptr) {
        return false;
      }
      context_->width = static_cast<int>(config.width);
      context_->height = static_cast<int>(config.height);
      context_->pkt_timebase = kNanosecondsTimeBase;
      context_->hw_device_ctx = av_buffer_ref(hw_device_ctx_);
      context_->opaque = reinterpret_cast<void*>(static_cast<std::intptr_t>(hw_fmt));
      context_->get_format = &select_hw_pix_fmt;
      if (!attach_extradata_for(*context_) || avcodec_open2(context_, codec, nullptr) < 0) {
        return false;
      }
      hw_pix_fmt_ = hw_fmt;
      return true;
    };

    auto try_open_v4l2 = [&]() -> bool {
      if (need_10bit) {
        return false;
      }
      const char* v4l2_name = v4l2_decoder_name(canonical);
      if (v4l2_name == nullptr) {
        return false;
      }
      const AVCodec* codec = avcodec_find_decoder_by_name(v4l2_name);
      if (codec == nullptr) {
        return false;
      }
      context_ = avcodec_alloc_context3(codec);
      if (context_ == nullptr) {
        return false;
      }
      context_->width = static_cast<int>(config.width);
      context_->height = static_cast<int>(config.height);
      context_->pkt_timebase = kNanosecondsTimeBase;
      if (!attach_extradata_for(*context_) || avcodec_open2(context_, codec, nullptr) < 0) {
        return false;
      }
      hw_pix_fmt_ = AV_PIX_FMT_NONE;
      return true;
    };

    bool opened = try_open_device(AV_HWDEVICE_TYPE_CUDA);
    if (!opened) {
      close();
      opened = try_open_device(AV_HWDEVICE_TYPE_VAAPI);
    }
    if (!opened) {
      close();
      opened = try_open_v4l2();
    }
    if (!opened) {
      close();
      return core::ErrorCode::unsupported_format;
    }

    hw_frame_ = av_frame_alloc();
    sw_frame_ = av_frame_alloc();
    packet_ = av_packet_alloc();
    if (hw_frame_ == nullptr || sw_frame_ == nullptr || packet_ == nullptr) {
      close();
      return core::ErrorCode::backend_creation_failed;
    }
    is_nalu_codec_ = is_nalu;
    fallback_color_ = config.output_color;
    prefer_platform_buffer_ = config.prefer_platform_buffer;
    platform_zero_copy_failed_ = false;
    configured_ = true;
    eos_sent_ = false;
    return {};
#endif
  }

  core::Status submit_packet(const hal::EncodedPacket& packet) {
#if !defined(__linux__)
    (void)packet;
    return core::ErrorCode::unsupported_format;
#else
    if (!configured_ || context_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    if (packet.kind != hal::StreamKind::video || packet.data.empty()) {
      return core::ErrorCode::invalid_argument;
    }
    av_packet_unref(packet_);
    if (av_new_packet(packet_, static_cast<int>(packet.data.size())) < 0) {
      return core::ErrorCode::decode_failed;
    }
    if (is_nalu_codec_ && packet.bitstream_format == hal::BitstreamFormat::avcc) {
      if (!avcc_to_annexb_into(packet.data, packet_->data)) {
        av_packet_unref(packet_);
        return core::ErrorCode::invalid_argument;
      }
    } else {
      std::memcpy(packet_->data, packet.data.data(), packet.data.size());
    }
    packet_->pts = packet.pts.count();
    packet_->dts = packet.dts.count();
    packet_->flags = packet.is_key_frame ? AV_PKT_FLAG_KEY : 0;

    const int sent = avcodec_send_packet(context_, packet_);
    av_packet_unref(packet_);
    if (sent == AVERROR(EAGAIN)) {
      return core::ErrorCode::not_ready;
    }
    if (sent < 0) {
      return core::ErrorCode::decode_failed;
    }
    return {};
#endif
  }

  core::Expected<hal::DecodedFrame> retrieve_sync(const core::VideoToken& token) {
#if !defined(__linux__)
    (void)token;
    return core::ErrorCode::unsupported_format;
#else
    if (!configured_ || context_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    if (token.context.cancelled()) {
      return core::ErrorCode::cancelled;
    }
    av_frame_unref(hw_frame_);
    const int received = avcodec_receive_frame(context_, hw_frame_);
    if (received == AVERROR(EAGAIN)) {
      return core::ErrorCode::not_ready;
    }
    if (received == AVERROR_EOF) {
      return core::ErrorCode::container_eof;
    }
    if (received < 0) {
      return core::ErrorCode::decode_failed;
    }

    // Linux VA-API -> DRM_PRIME DMA-BUF 零拷贝直通路径：
    // 导出 DMA-BUF fd 供 Vulkan VK_EXT_external_memory_dma_buf 零拷贝采样；失败无感回落 CPU 拷贝。
    if (hw_pix_fmt_ == AV_PIX_FMT_VAAPI && hw_frame_->format == AV_PIX_FMT_VAAPI &&
        prefer_platform_buffer_ && !platform_zero_copy_failed_) {
      AVFrame* drm_raw = av_frame_alloc();
      if (drm_raw != nullptr) {
        drm_raw->format = AV_PIX_FMT_DRM_PRIME;
        if (av_hwframe_map(drm_raw, hw_frame_, AV_FRAME_MAP_READ) == 0 &&
            drm_raw->data[0] != nullptr) {
          std::shared_ptr<AVFrame> drm_owner(drm_raw, [](AVFrame* f) { av_frame_free(&f); });
          const auto* desc = reinterpret_cast<const AVDRMFrameDescriptor*>(drm_owner->data[0]);
          AVPixelFormat sw_fmt = AV_PIX_FMT_NV12;
          if (hw_frame_->hw_frames_ctx != nullptr) {
            const auto* fctx =
                reinterpret_cast<const AVHWFramesContext*>(hw_frame_->hw_frames_ctx->data);
            if (fctx != nullptr) {
              sw_fmt = fctx->sw_format;
            }
          }
          const bool is_nv12 = (sw_fmt == AV_PIX_FMT_NV12);
          const bool is_p010 = (sw_fmt == AV_PIX_FMT_P010LE);
          if (desc != nullptr && desc->nb_objects >= 1 && desc->nb_objects <= 4 &&
              desc->nb_layers >= 1 && (is_nv12 || is_p010) && hw_frame_->width > 0 &&
              hw_frame_->height > 0) {
            if (!platform_pool_) {
              core::BufferTraits pt;
              pt.create = []() -> void* { return new hal::ExternalPlatformBufferBox{}; };
              pt.destroy = [](void* p) {
                delete static_cast<hal::ExternalPlatformBufferBox*>(p);
              };
              pt.reset = [](void* p) {
                auto* b = static_cast<hal::ExternalPlatformBufferBox*>(p);
                *b = hal::ExternalPlatformBufferBox{};
              };
              pt.payload_size = 0;
              platform_pool_ = std::make_unique<core::FrameBufferPool>(pt, 32);
            }
            core::BufferHandle handle = platform_pool_->acquire();
            if (handle.valid()) {
              auto* box = static_cast<hal::ExternalPlatformBufferBox*>(handle.data());
              *box = hal::ExternalPlatformBufferBox{};
              box->kind = hal::ExternalMemoryHandleKind::linux_dma_buf;
              box->width = static_cast<std::uint32_t>(hw_frame_->width);
              box->height = static_cast<std::uint32_t>(hw_frame_->height);
              box->format = is_p010 ? hal::PixelFormat::p010 : hal::PixelFormat::nv12;
              box->object_count = static_cast<std::uint32_t>(desc->nb_objects);
              for (int oi = 0; oi < desc->nb_objects; ++oi) {
                box->object_fds[static_cast<std::size_t>(oi)] = desc->objects[oi].fd;
                box->object_sizes[static_cast<std::size_t>(oi)] = desc->objects[oi].size;
                box->object_modifiers[static_cast<std::size_t>(oi)] =
                    desc->objects[oi].format_modifier;
              }
              std::uint32_t p_idx = 0;
              for (int li = 0; li < desc->nb_layers && p_idx < 4U; ++li) {
                for (int pi = 0; pi < desc->layers[li].nb_planes && p_idx < 4U; ++pi) {
                  box->plane_object_index[p_idx] =
                      static_cast<std::uint32_t>(desc->layers[li].planes[pi].object_index);
                  box->plane_offset[p_idx] =
                      static_cast<std::uint32_t>(desc->layers[li].planes[pi].offset);
                  box->plane_pitch[p_idx] =
                      static_cast<std::uint32_t>(desc->layers[li].planes[pi].pitch);
                  ++p_idx;
                }
              }
              box->plane_count = p_idx;
              box->native_owner = std::move(drm_owner);

              if (box->plane_count >= 2U) {
                hal::DecodedFrame out;
                out.frame = core::FrameRef(std::move(handle));
                const std::int64_t best_ts = (hw_frame_->best_effort_timestamp != AV_NOPTS_VALUE)
                                                 ? hw_frame_->best_effort_timestamp
                                                 : hw_frame_->pts;
                out.pts = std::chrono::nanoseconds{best_ts != AV_NOPTS_VALUE ? best_ts : 0};
                out.width = box->width;
                out.height = box->height;
                out.pixel_format =
                    is_p010 ? hal::DecodedPixelFormat::p010 : hal::DecodedPixelFormat::nv12;
                out.texture_kind = hal::TextureKind::platform_buffer;
                const hal::ColorInfo frame_color = extract_av_color_info(
                    hw_frame_->color_primaries, hw_frame_->color_trc, hw_frame_->colorspace,
                    hw_frame_->color_range, sw_fmt);
                out.color = merge_unspecified_color(fallback_color_, frame_color);
                if (out.color.bit_depth == hal::BitDepth::unknown) {
                  out.color.bit_depth = is_p010 ? hal::BitDepth::bit10 : hal::BitDepth::bit8;
                }
                return out;
              }
            }
          }
        } else {
          av_frame_free(&drm_raw);
        }
      }
      platform_zero_copy_failed_ = true;
    }

    const AVFrame* cpu_frame = hw_frame_;
    if (hw_pix_fmt_ != AV_PIX_FMT_NONE && hw_frame_->format == hw_pix_fmt_) {
      av_frame_unref(sw_frame_);
      if (av_hwframe_transfer_data(sw_frame_, hw_frame_, 0) < 0) {
        return core::ErrorCode::decode_failed;
      }
      av_frame_copy_props(sw_frame_, hw_frame_);
      cpu_frame = sw_frame_;
    }

    const bool is_p010 = (cpu_frame->format == AV_PIX_FMT_P010LE);
    const bool supported_sw = (cpu_frame->format == AV_PIX_FMT_NV12 ||
                               cpu_frame->format == AV_PIX_FMT_P010LE ||
                               cpu_frame->format == AV_PIX_FMT_YUV420P);
    if (!supported_sw || cpu_frame->width <= 0 || cpu_frame->height <= 0) {
      return core::ErrorCode::unsupported_format;
    }

    const auto w = static_cast<std::uint32_t>(cpu_frame->width);
    const auto h = static_cast<std::uint32_t>(cpu_frame->height);
    const std::size_t bps = is_p010 ? 2U : 1U;
    if (!pool_ || cached_width_ != w || cached_height_ != h || cached_bps_ != bps) {
      cached_width_ = w;
      cached_height_ = h;
      cached_bps_ = bps;
      pool_ = std::make_unique<core::FrameBufferPool>(
          core::byte_buffer_traits(semi_planar_bytes(w, h, bps)), 32);
    }
    core::BufferHandle handle = pool_->acquire();
    if (!handle.valid()) {
      return core::ErrorCode::decode_failed;
    }
    hal::DecodedPixelFormat pix_fmt = hal::DecodedPixelFormat::nv12;
    if (!copy_sw_frame_to_compact(cpu_frame, static_cast<std::uint8_t*>(handle.data()), pix_fmt)) {
      return core::ErrorCode::unsupported_format;
    }

    hal::DecodedFrame out;
    out.frame = core::FrameRef(std::move(handle));
    const std::int64_t best_ts = (cpu_frame->best_effort_timestamp != AV_NOPTS_VALUE)
                                     ? cpu_frame->best_effort_timestamp
                                     : cpu_frame->pts;
    out.pts = std::chrono::nanoseconds{best_ts != AV_NOPTS_VALUE ? best_ts : 0};
    out.width = w;
    out.height = h;
    out.pixel_format = pix_fmt;
    out.texture_kind = hal::TextureKind::cpu_buffer;
    const hal::ColorInfo frame_color = extract_av_color_info(
        cpu_frame->color_primaries, cpu_frame->color_trc, cpu_frame->colorspace,
        cpu_frame->color_range, static_cast<AVPixelFormat>(cpu_frame->format));
    out.color = merge_unspecified_color(fallback_color_, frame_color);
    if (out.color.bit_depth == hal::BitDepth::unknown) {
      out.color.bit_depth = is_p010 ? hal::BitDepth::bit10 : hal::BitDepth::bit8;
    }
    return out;
#endif
  }

  core::Status signal_end_of_stream() {
#if !defined(__linux__)
    return core::ErrorCode::unsupported_format;
#else
    if (!configured_ || context_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    if (!eos_sent_) {
      const int sent = avcodec_send_packet(context_, nullptr);
      if (sent < 0 && sent != AVERROR_EOF) {
        return core::ErrorCode::decode_failed;
      }
      eos_sent_ = true;
    }
    return {};
#endif
  }

  core::Status flush() {
#if !defined(__linux__)
    return core::ErrorCode::unsupported_format;
#else
    if (!configured_ || context_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    avcodec_flush_buffers(context_);
    eos_sent_ = false;
    return {};
#endif
  }

  std::chrono::nanoseconds latency() const noexcept {
    return std::chrono::milliseconds(33);
  }

 private:
  void close() noexcept {
#if defined(__linux__)
    if (packet_ != nullptr) av_packet_free(&packet_);
    if (sw_frame_ != nullptr) av_frame_free(&sw_frame_);
    if (hw_frame_ != nullptr) av_frame_free(&hw_frame_);
    if (context_ != nullptr) avcodec_free_context(&context_);
    if (hw_device_ctx_ != nullptr) av_buffer_unref(&hw_device_ctx_);
    pool_.reset();
    platform_pool_.reset();
    cached_width_ = 0;
    cached_height_ = 0;
    cached_bps_ = 0;
    hw_pix_fmt_ = AV_PIX_FMT_NONE;
    is_nalu_codec_ = false;
    prefer_platform_buffer_ = false;
    platform_zero_copy_failed_ = false;
    configured_ = false;
    eos_sent_ = false;
#endif
  }

  core::TokenTracer tracer_;
#if defined(__linux__)
  AVBufferRef* hw_device_ctx_ = nullptr;
  AVCodecContext* context_ = nullptr;
  AVFrame* hw_frame_ = nullptr;
  AVFrame* sw_frame_ = nullptr;
  AVPacket* packet_ = nullptr;
  AVPixelFormat hw_pix_fmt_ = AV_PIX_FMT_NONE;
  std::unique_ptr<core::FrameBufferPool> pool_;
  std::unique_ptr<core::FrameBufferPool> platform_pool_;
  std::uint32_t cached_width_ = 0;
  std::uint32_t cached_height_ = 0;
  std::size_t cached_bps_ = 0;
  hal::ColorInfo fallback_color_;
  bool is_nalu_codec_ = false;
  bool prefer_platform_buffer_ = false;
  bool platform_zero_copy_failed_ = false;
  bool configured_ = false;
  bool eos_sent_ = false;
#endif
};

FFmpegLinuxHwVideoDecoder::FFmpegLinuxHwVideoDecoder(LinuxHwDecoderOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

FFmpegLinuxHwVideoDecoder::~FFmpegLinuxHwVideoDecoder() = default;

hal::DecoderCapabilities FFmpegLinuxHwVideoDecoder::query_capabilities() const noexcept {
  return impl_->query_capabilities();
}

bool FFmpegLinuxHwVideoDecoder::supports_codec(std::string_view codec) const noexcept {
  return impl_->supports_codec(codec);
}

core::Status FFmpegLinuxHwVideoDecoder::configure(const hal::DecoderConfig& config) {
  return impl_->configure(config);
}

core::Status FFmpegLinuxHwVideoDecoder::submit_packet(const hal::EncodedPacket& packet) {
  return impl_->submit_packet(packet);
}

core::Task<core::Expected<hal::DecodedFrame>> FFmpegLinuxHwVideoDecoder::retrieve(
    const core::VideoToken& token) {
  co_return impl_->retrieve_sync(token);
}

core::Status FFmpegLinuxHwVideoDecoder::signal_end_of_stream() {
  return impl_->signal_end_of_stream();
}

core::Status FFmpegLinuxHwVideoDecoder::flush() { return impl_->flush(); }

std::chrono::nanoseconds FFmpegLinuxHwVideoDecoder::latency() const noexcept {
  return impl_->latency();
}

}  // namespace yacut::ffmpeg
