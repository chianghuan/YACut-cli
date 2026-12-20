// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/ffmpeg/d3d11va_video_decoder.hpp"

#include <algorithm>
#include <mutex>
#include <cstring>
#include <deque>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <d3d11.h>
#include <dxgi1_2.h>
#include <guiddef.h>
#endif

#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/ffmpeg/ffmpeg_common.hpp"
#include "yacut/ffmpeg/video_decoder_common.hpp"
#include "yacut/hal/external_platform_buffer.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixfmt.h>
}

#if defined(_WIN32)
// 必须放在上面的 extern "C" 块之外：hwcontext_d3d11va.h 引入的 <d3d11.h> 在新版 Windows SDK 中
// 含 C++ operator== 重载，置于 C 链接块内会触发 MSVC C2733；FFmpeg 头自带 extern "C" 保护。
#include <libavutil/hwcontext_d3d11va.h>
#endif

namespace yacut::ffmpeg {
namespace {

#if defined(_WIN32)

constexpr std::uint32_t kMaxDimension = 8192;

// 显式定义标准 DXVA / D3D11 解码 Profile GUID，兼容不同版本的 MinGW / Windows SDK 头。
constexpr GUID kGuidH264VldNoFgt = {
    0x1b81be68, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
constexpr GUID kGuidH264VldFgt = {
    0x1b81be69, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
constexpr GUID kGuidHevcVldMain = {
    0x5b11d51b, 0x2f4c, 0x4452, {0xbc, 0xc3, 0x09, 0xf2, 0xa1, 0x16, 0x0c, 0xc0}};
constexpr GUID kGuidHevcVldMain10 = {
    0x107af0e0, 0xef1a, 0x4d19, {0xab, 0xa8, 0x67, 0xa1, 0x63, 0x07, 0x3d, 0x13}};
constexpr GUID kGuidVp9VldProfile0 = {
    0x463707f8, 0xa1d0, 0x4585, {0x87, 0x6d, 0x83, 0xaa, 0x6d, 0x60, 0xb8, 0x9e}};
constexpr GUID kGuidVp9Vld10BitProfile2 = {
    0xa4c749ef, 0x6ecf, 0x48aa, {0x84, 0x48, 0x50, 0xa7, 0xa1, 0x16, 0x5f, 0xf7}};
constexpr GUID kGuidVp8Vld = {
    0x90b899ea, 0x3a62, 0x4705, {0x88, 0xb3, 0x8d, 0xf0, 0x4b, 0x27, 0x44, 0xe7}};
constexpr GUID kGuidAv1VldProfile0 = {
    0xb8be4ccb, 0xcf53, 0x46ba, {0x8d, 0x59, 0xd6, 0xb8, 0xa6, 0xda, 0x5d, 0x2a}};
constexpr GUID kGuidMpeg2Vld = {
    0xee27417f, 0x5e28, 0x4e65, {0xbe, 0xea, 0x1d, 0x26, 0xb5, 0x08, 0xad, 0xc9}};
constexpr GUID kGuidVc1Vld = {
    0x1b81bea3, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
constexpr GUID kGuidVc1D2010 = {
    0x1b81bea4, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
constexpr GUID kGuidMpeg4Pt2VldSimple = {
    0xefd64d74, 0xc9e8, 0x41d7, {0xa5, 0xe9, 0xe9, 0xb0, 0xe3, 0x9f, 0xa3, 0x19}};
constexpr GUID kGuidMpeg4Pt2VldAdvSimpleNoGmc = {
    0xed418a9f, 0x010d, 0x4eda, {0x9a, 0xe3, 0x9a, 0x65, 0x35, 0x8d, 0x8d, 0x2e}};
constexpr GUID kGuidMjpegVld420 = {
    0x91cd2d6e, 0x897b, 0x4fa1, {0xb0, 0xd7, 0x51, 0xdc, 0x88, 0x01, 0x0e, 0x0a}};

bool guid_equal(const GUID& a, const GUID& b) noexcept {
  return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

// 查找支持 AV_HWDEVICE_TYPE_D3D11VA 的 FFmpeg 解码器（例如 AV1 需挑原生 "av1" 而非 libdav1d）。
const AVCodec* find_d3d11va_codec(AVCodecID codec_id) noexcept {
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
          cfg->device_type == AV_HWDEVICE_TYPE_D3D11VA) {
        return codec;
      }
    }
  }
  return nullptr;
}

D3D11VACapabilityReport probe_d3d11va_once() {
  D3D11VACapabilityReport report;
  AVBufferRef* device_ctx = nullptr;
  if (av_hwdevice_ctx_create(&device_ctx, AV_HWDEVICE_TYPE_D3D11VA, nullptr, nullptr, 0) < 0 ||
      device_ctx == nullptr) {
    return report;
  }

  auto* hw_ctx = reinterpret_cast<AVHWDeviceContext*>(device_ctx->data);
  auto* d3d11_ctx =
      hw_ctx != nullptr ? static_cast<AVD3D11VADeviceContext*>(hw_ctx->hwctx) : nullptr;
  if (d3d11_ctx == nullptr || d3d11_ctx->video_device == nullptr) {
    av_buffer_unref(&device_ctx);
    return report;
  }

  ID3D11VideoDevice* video_dev = d3d11_ctx->video_device;
  const UINT count = video_dev->GetVideoDecoderProfileCount();
  std::vector<GUID> profiles;
  profiles.reserve(count);
  for (UINT i = 0; i < count; ++i) {
    GUID g{};
    if (SUCCEEDED(video_dev->GetVideoDecoderProfile(i, &g))) {
      profiles.push_back(g);
    }
  }
  av_buffer_unref(&device_ctx);

  auto has_profile = [&](const GUID& target) noexcept {
    for (const GUID& p : profiles) {
      if (guid_equal(p, target)) {
        return true;
      }
    }
    return false;
  };

  auto try_add = [&](const char* name, bool gpu_supports, bool gpu_supports_10bit = false) {
    if (!gpu_supports && !gpu_supports_10bit) {
      return;
    }
    const AVCodecID id = codec_id_for_canonical(name);
    if (find_d3d11va_codec(id) != nullptr) {
      report.supported_codecs.emplace_back(name);
      if (gpu_supports_10bit) {
        report.supported_10bit_codecs.emplace_back(name);
      }
    }
  };

  try_add("h264", has_profile(kGuidH264VldNoFgt) || has_profile(kGuidH264VldFgt), false);
  try_add("hevc", has_profile(kGuidHevcVldMain), has_profile(kGuidHevcVldMain10));
  try_add("vp9", has_profile(kGuidVp9VldProfile0), has_profile(kGuidVp9Vld10BitProfile2));
  const bool av1_p0 = has_profile(kGuidAv1VldProfile0);
  try_add("av1", av1_p0, av1_p0);
  try_add("vp8", has_profile(kGuidVp8Vld), false);
  try_add("mpeg2video", has_profile(kGuidMpeg2Vld), false);
  const bool vc1_ok = has_profile(kGuidVc1Vld) || has_profile(kGuidVc1D2010);
  try_add("vc1", vc1_ok, false);
  try_add("wmv3", vc1_ok, false);
  // 探测部分 Intel/NVIDIA/AMD GPU + FFmpeg 提供的 MJPEG 与 MPEG-4 Part 2 D3D11VA 硬解；
  // 任一侧未暴露则不加入报告，自动保持软解路径。
  try_add("mjpeg", has_profile(kGuidMjpegVld420), false);
  try_add("mpeg4",
          has_profile(kGuidMpeg4Pt2VldSimple) || has_profile(kGuidMpeg4Pt2VldAdvSimpleNoGmc),
          false);

  report.available = !report.supported_codecs.empty();
  return report;
}

AVPixelFormat select_d3d11_hw_format(AVCodecContext* /*ctx*/, const AVPixelFormat* pix_fmts) {
  for (const AVPixelFormat* p = pix_fmts; *p != AV_PIX_FMT_NONE; ++p) {
    if (*p == AV_PIX_FMT_D3D11) {
      return *p;
    }
  }
  return AV_PIX_FMT_NONE;
}

std::size_t semi_planar_compact_bytes(std::uint32_t width, std::uint32_t height,
                                      std::size_t bytes_per_sample) noexcept {
  const std::size_t y_bytes = static_cast<std::size_t>(width) * height * bytes_per_sample;
  const std::size_t uv_row = ((static_cast<std::size_t>(width) + 1U) / 2U) * 2U * bytes_per_sample;
  const std::size_t uv_rows = (static_cast<std::size_t>(height) + 1U) / 2U;
  return y_bytes + uv_row * uv_rows;
}

bool copy_semi_planar_frame(const AVFrame& sw_frame, std::uint32_t width, std::uint32_t height,
                            std::size_t bytes_per_sample, std::uint8_t* dst) noexcept {
  if (sw_frame.data[0] == nullptr || sw_frame.data[1] == nullptr) {
    return false;
  }
  const std::size_t y_row = static_cast<std::size_t>(width) * bytes_per_sample;
  for (std::uint32_t r = 0; r < height; ++r) {
    std::memcpy(dst + static_cast<std::size_t>(r) * y_row,
                sw_frame.data[0] + static_cast<std::ptrdiff_t>(r) * sw_frame.linesize[0], y_row);
  }
  const std::size_t uv_row = ((static_cast<std::size_t>(width) + 1U) / 2U) * 2U * bytes_per_sample;
  const std::size_t uv_rows = (static_cast<std::size_t>(height) + 1U) / 2U;
  std::uint8_t* uv_dst = dst + y_row * height;
  for (std::size_t r = 0; r < uv_rows; ++r) {
    std::memcpy(uv_dst + r * uv_row,
                sw_frame.data[1] + static_cast<std::ptrdiff_t>(r) * sw_frame.linesize[1], uv_row);
  }
  return true;
}

bool is_non_420_source_format(std::string_view pix_fmt) noexcept {
  return pix_fmt.find("422") != std::string_view::npos ||
         pix_fmt.find("444") != std::string_view::npos ||
         pix_fmt.find("rgb") != std::string_view::npos ||
         pix_fmt.find("bgr") != std::string_view::npos ||
         pix_fmt.find("gbr") != std::string_view::npos;
}

#else

D3D11VACapabilityReport probe_d3d11va_once() { return D3D11VACapabilityReport{}; }

#endif

}  // namespace

bool D3D11VACapabilityReport::supports(std::string_view codec) const noexcept {
  if (!available || codec.empty()) {
    return false;
  }
  const std::string canonical = canonical_codec_name(codec);
  return std::find(supported_codecs.begin(), supported_codecs.end(), canonical) !=
         supported_codecs.end();
}

bool D3D11VACapabilityReport::supports_10bit(std::string_view codec) const noexcept {
  if (!available || codec.empty()) {
    return false;
  }
  const std::string canonical = canonical_codec_name(codec);
  return std::find(supported_10bit_codecs.begin(), supported_10bit_codecs.end(), canonical) !=
         supported_10bit_codecs.end();
}

const D3D11VACapabilityReport& probe_d3d11va_capabilities() {
  static const D3D11VACapabilityReport kReport = probe_d3d11va_once();
  return kReport;
}

class FFmpegD3D11VAVideoDecoder::Impl {
 public:
  explicit Impl(D3D11VADecoderOptions options) : options_(options) {}
  ~Impl() { reset_session(); }

  // NOLINTNEXTLINE(bugprone-exception-escape) — probe_d3d11va_capabilities() initializes static once
  hal::DecoderCapabilities capabilities() const noexcept {
    const auto& report = probe_d3d11va_capabilities();
    return hal::DecoderCapabilities{
        .codec = report.available ? std::string_view("h264") : std::string_view(""),
        .max_width = report.available ? 8192U : 0U,
        .max_height = report.available ? 8192U : 0U,
        .max_session_count = report.available ? 8U : 0U,
        .supports_adaptive_resolution = true,
        .hardware_accelerated = true,
    };
  }

  bool supports_codec(std::string_view codec) const noexcept {
    return probe_d3d11va_capabilities().supports(codec);
  }

  core::Status configure(const hal::DecoderConfig& config) {
#if !defined(_WIN32)
    (void)config;
    return core::ErrorCode::unsupported_format;
#else
    if (config.width == 0 || config.height == 0) {
      return core::ErrorCode::invalid_argument;
    }
    if (config.width > kMaxDimension || config.height > kMaxDimension) {
      return core::ErrorCode::unsupported_format;
    }
    // D3D11VA 仅支持 4:2:0（8-bit NV12 / 10-bit P010）；Alpha、12-bit 或 4:2:2/4:4:4 回落软解。
    if (config.has_alpha || config.output_color.bit_depth == hal::BitDepth::bit12 ||
        is_non_420_source_format(config.source_pixel_format)) {
      return core::ErrorCode::unsupported_format;
    }

    const std::string canonical = canonical_codec_name(config.selected_capabilities.codec);
    const bool needs_10bit =
        (config.output_color.bit_depth == hal::BitDepth::bit10 || config.output_color.hdr());
    const auto& caps = probe_d3d11va_capabilities();
    if (!caps.supports(canonical) || (needs_10bit && !caps.supports_10bit(canonical))) {
      return core::ErrorCode::unsupported_format;
    }

    const AVCodecID codec_id = codec_id_for_canonical(canonical);
    const AVCodec* codec = find_d3d11va_codec(codec_id);
    if (codec == nullptr) {
      return core::ErrorCode::unsupported_format;
    }

    reset_session();

    if (av_hwdevice_ctx_create(&hw_device_ctx_, AV_HWDEVICE_TYPE_D3D11VA, nullptr, nullptr, 0) <
            0 ||
        hw_device_ctx_ == nullptr) {
      reset_session();
      return core::ErrorCode::backend_creation_failed;
    }

    context_ = avcodec_alloc_context3(codec);
    if (context_ == nullptr) {
      reset_session();
      return core::ErrorCode::decode_failed;
    }
    context_->pkt_timebase = kNanosecondsTimeBase;
    context_->width = static_cast<int>(config.width);
    context_->height = static_cast<int>(config.height);
    context_->hw_device_ctx = av_buffer_ref(hw_device_ctx_);
    context_->get_format = select_d3d11_hw_format;
    context_->thread_count = 1;  // D3D11VA 硬件解码避免多线程争用 DXGI 设备锁

    const bool nalu_stream = (codec_id == AV_CODEC_ID_H264 || codec_id == AV_CODEC_ID_HEVC);
    if (!attach_decoder_extradata(*context_, config, nalu_stream)) {
      reset_session();
      return core::ErrorCode::decode_failed;
    }

    const int opened = avcodec_open2(context_, codec, nullptr);
    if (opened < 0) {
      log_ffmpeg_error(options_.tracer, "d3d11va", "avcodec_open2(d3d11va)", opened);
      reset_session();
      return core::ErrorCode::unsupported_format;
    }

    hw_frame_ = av_frame_alloc();
    sw_frame_ = av_frame_alloc();
    packet_ = av_packet_alloc();
    if (hw_frame_ == nullptr || sw_frame_ == nullptr || packet_ == nullptr) {
      reset_session();
      return core::ErrorCode::decode_failed;
    }

    is_nalu_codec_ = nalu_stream;
    nal_length_size_ = nalu_stream ? resolve_avcc_nal_length_size(canonical, config.extradata) : 4U;
    output_color_ = config.output_color;
    prefer_platform_buffer_ = config.prefer_platform_buffer;
    platform_zero_copy_failed_ = false;
    has_parameter_sets_ =
        !nalu_stream || !config.parameter_sets.empty() || !config.extradata.empty();
    configured_ = true;
    return {};
#endif
  }

  core::Status submit(const hal::EncodedPacket& packet) {
#if !defined(_WIN32)
    (void)packet;
    return core::ErrorCode::unsupported_format;
#else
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

    PendingPacket pending;
    pending.pts = packet.pts;
    pending.dts = packet.dts;
    pending.is_discard = packet.is_discard;

    if (is_nalu_codec_ && packet.bitstream_format == hal::BitstreamFormat::avcc) {
      const std::size_t annexb_size = avcc_to_annexb_size(packet.data, nal_length_size_);
      if (annexb_size == 0 ||
          annexb_size > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        return core::ErrorCode::invalid_argument;
      }
      AvPacketPtr pkt(av_packet_alloc());
      if (!pkt || av_new_packet(pkt.get(), static_cast<int>(annexb_size)) < 0) {
        return core::ErrorCode::decode_failed;
      }
      if (!avcc_to_annexb_into(packet.data, pkt->data, nal_length_size_)) {
        return core::ErrorCode::invalid_argument;
      }
      pkt->pts = packet.pts.count();
      // 异常源流出现 dts > pts 时置 AV_NOPTS_VALUE，避免干扰 best_effort_timestamp 推算。
      pkt->dts = (packet.dts <= packet.pts) ? packet.dts.count() : AV_NOPTS_VALUE;
      if (packet.is_discard) {
        pkt->flags |= AV_PKT_FLAG_DISCARD;
      }
      pending.av_packet = std::move(pkt);
    } else {
      pending.data = packet.data;
      pending.owner = packet.owner;
    }
    queue_.push_back(std::move(pending));
    return {};
#endif
  }

  core::Status signal_end_of_stream() {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    eos_signaled_ = true;
    return {};
  }

  core::Expected<hal::DecodedFrame> retrieve(const core::VideoToken& token) {
#if !defined(_WIN32)
    (void)token;
    return core::ErrorCode::unsupported_format;
#else
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    if (token.cancelled()) {
      return core::ErrorCode::cancelled;
    }

    const auto started = std::chrono::steady_clock::now();
    for (;;) {
      const int received = avcodec_receive_frame(context_, hw_frame_);
      if (received == 0) {
        if ((hw_frame_->flags & AV_FRAME_FLAG_DISCARD) != 0) {
          av_frame_unref(hw_frame_);
          continue;
        }
        if (discard_before_pts_.has_value()) {
          const std::chrono::nanoseconds frame_pts =
              resolve_frame_pts(hw_frame_, last_submitted_pts_);
          if (frame_pts < *discard_before_pts_) {
            av_frame_unref(hw_frame_);
            continue;
          }
        }
        core::Expected<hal::DecodedFrame> decoded = emit_frame(started);
        av_frame_unref(hw_frame_);
        av_frame_unref(sw_frame_);
        return decoded;
      }
      if (received == AVERROR_EOF) {
        return core::ErrorCode::container_eof;
      }
      if (received != AVERROR(EAGAIN)) {
        log_ffmpeg_error(options_.tracer, "d3d11va", "avcodec_receive_frame(d3d11va)", received);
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
            log_ffmpeg_error(options_.tracer, "d3d11va", "avcodec_send_packet(d3d11va drain)",
                             sent);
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
        if (av_new_packet(packet_, static_cast<int>(pending.data.size())) < 0) {
          return core::ErrorCode::decode_failed;
        }
        std::memcpy(packet_->data, pending.data.data(), pending.data.size());
        packet_->pts = pending.pts.count();
        packet_->dts = (pending.dts <= pending.pts) ? pending.dts.count() : AV_NOPTS_VALUE;
        if (pending.is_discard) {
          packet_->flags |= AV_PKT_FLAG_DISCARD;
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
        log_ffmpeg_error(options_.tracer, "d3d11va", "avcodec_send_packet(d3d11va)", sent);
        return core::ErrorCode::decode_failed;
      }
      last_submitted_pts_ = pending.pts;
    }
#endif
  }

  core::Status flush() {
#if defined(_WIN32)
    if (!configured_) {
      return {};
    }
    avcodec_flush_buffers(context_);
    queue_.clear();
    eos_signaled_ = false;
    eos_sent_ = false;
    discard_before_pts_.reset();
    has_pending_export_flush_ = false;
#endif
    return {};
  }

  void set_discard_before_pts(std::optional<std::chrono::nanoseconds> min_pts) noexcept {
    discard_before_pts_ = min_pts;
  }

  void set_defer_export_flush(bool defer) noexcept {
    defer_export_flush_ = defer;
    if (!defer) {
      commit_pending_exports();
    }
  }

  void commit_pending_exports() noexcept {
#if defined(_WIN32)
    if (!has_pending_export_flush_ || hw_device_ctx_ == nullptr) {
      has_pending_export_flush_ = false;
      return;
    }
    has_pending_export_flush_ = false;
    auto* hw_ctx = reinterpret_cast<AVHWDeviceContext*>(hw_device_ctx_->data);
    auto* d3d11_ctx =
        hw_ctx != nullptr ? static_cast<AVD3D11VADeviceContext*>(hw_ctx->hwctx) : nullptr;
    if (d3d11_ctx == nullptr || d3d11_ctx->device_context == nullptr) {
      return;
    }
    if (d3d11_ctx->lock != nullptr) {
      d3d11_ctx->lock(d3d11_ctx->lock_ctx);
    }
    d3d11_ctx->device_context->Flush();
    if (d3d11_ctx->unlock != nullptr) {
      d3d11_ctx->unlock(d3d11_ctx->lock_ctx);
    }
#endif
  }

  std::chrono::nanoseconds latency() const noexcept { return latency_; }

 private:
#if defined(_WIN32)
  struct PendingPacket {
    AvPacketPtr av_packet;
    std::span<const std::uint8_t> data;
    std::shared_ptr<const void> owner;
    std::chrono::nanoseconds pts{0};
    std::chrono::nanoseconds dts{0};
    bool is_discard = false;
  };

  struct SharedD3D11Slot {
    ID3D11Texture2D* texture = nullptr;
    HANDLE nt_handle = nullptr;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;

    ~SharedD3D11Slot() {
      if (nt_handle != nullptr) {
        CloseHandle(nt_handle);
      }
      if (texture != nullptr) {
        texture->Release();
      }
    }
  };

  struct SharedD3D11TexturePool : std::enable_shared_from_this<SharedD3D11TexturePool> {
    static constexpr std::size_t kMaxIdleSlots = 40;

    std::mutex mutex;
    std::vector<std::unique_ptr<SharedD3D11Slot>> idle;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    bool closed = false;

    void close() noexcept {
      std::vector<std::unique_ptr<SharedD3D11Slot>> to_destroy;
      {
        std::lock_guard<std::mutex> lock(mutex);
        closed = true;
        to_destroy.swap(idle);
      }
    }

    std::shared_ptr<SharedD3D11Slot> acquire(ID3D11Device* device, std::uint32_t w,
                                             std::uint32_t h, DXGI_FORMAT fmt) {
      std::unique_ptr<SharedD3D11Slot> slot;
      {
        std::lock_guard<std::mutex> lock(mutex);
        if (!closed && width == w && height == h && format == fmt && !idle.empty()) {
          slot = std::move(idle.back());
          idle.pop_back();
        }
      }
      if (!slot) {
        D3D11_TEXTURE2D_DESC shared_desc{};
        shared_desc.Width = w;
        shared_desc.Height = h;
        shared_desc.MipLevels = 1;
        shared_desc.ArraySize = 1;
        shared_desc.Format = fmt;
        shared_desc.SampleDesc.Count = 1;
        shared_desc.Usage = D3D11_USAGE_DEFAULT;
        shared_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        shared_desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

        ID3D11Texture2D* shared_tex = nullptr;
        if (FAILED(device->CreateTexture2D(&shared_desc, nullptr, &shared_tex)) ||
            shared_tex == nullptr) {
          return nullptr;
        }

        IDXGIResource1* dxgi_res = nullptr;
        if (FAILED(shared_tex->QueryInterface(__uuidof(IDXGIResource1),
                                              reinterpret_cast<void**>(&dxgi_res))) ||
            dxgi_res == nullptr) {
          shared_tex->Release();
          return nullptr;
        }
        HANDLE nt_handle = nullptr;
        const HRESULT hr_handle =
            dxgi_res->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &nt_handle);
        dxgi_res->Release();
        if (FAILED(hr_handle) || nt_handle == nullptr) {
          shared_tex->Release();
          return nullptr;
        }

        slot = std::make_unique<SharedD3D11Slot>();
        slot->texture = shared_tex;
        slot->nt_handle = nt_handle;
        slot->width = w;
        slot->height = h;
        slot->format = fmt;
      }

      std::weak_ptr<SharedD3D11TexturePool> weak_pool = weak_from_this();
      SharedD3D11Slot* raw = slot.release();
      return std::shared_ptr<SharedD3D11Slot>(raw, [weak_pool](SharedD3D11Slot* s) noexcept {
        if (s == nullptr) {
          return;
        }
        try {
          if (auto pool = weak_pool.lock()) {
            std::lock_guard<std::mutex> lock(pool->mutex);
            if (!pool->closed && pool->width == s->width && pool->height == s->height &&
                pool->format == s->format && pool->idle.size() < kMaxIdleSlots) {
              pool->idle.emplace_back(s);
              return;
            }
          }
        } catch (...) {
          delete s;
          return;
        }
        delete s;
      });
    }
  };

  core::Expected<hal::DecodedFrame> try_emit_d3d11_zero_copy(
      std::chrono::steady_clock::time_point started) {
    if (hw_device_ctx_ == nullptr || hw_frame_->data[0] == nullptr) {
      return core::ErrorCode::unsupported_format;
    }
    auto* hw_ctx = reinterpret_cast<AVHWDeviceContext*>(hw_device_ctx_->data);
    auto* d3d11_ctx =
        hw_ctx != nullptr ? static_cast<AVD3D11VADeviceContext*>(hw_ctx->hwctx) : nullptr;
    if (d3d11_ctx == nullptr || d3d11_ctx->device == nullptr ||
        d3d11_ctx->device_context == nullptr) {
      return core::ErrorCode::unsupported_format;
    }

    auto* src_tex = reinterpret_cast<ID3D11Texture2D*>(hw_frame_->data[0]);
    const UINT src_slice = static_cast<UINT>(reinterpret_cast<std::uintptr_t>(hw_frame_->data[1]));
    D3D11_TEXTURE2D_DESC src_desc{};
    src_tex->GetDesc(&src_desc);
    const bool is_nv12 = (src_desc.Format == DXGI_FORMAT_NV12);
    const bool is_p010 = (src_desc.Format == DXGI_FORMAT_P010);
    if ((!is_nv12 && !is_p010) || hw_frame_->width <= 0 || hw_frame_->height <= 0) {
      return core::ErrorCode::unsupported_format;
    }

    const auto w = static_cast<std::uint32_t>(hw_frame_->width);
    const auto h = static_cast<std::uint32_t>(hw_frame_->height);

    // 按 (width, height, DXGI_FORMAT) 复用共享 D3D11 纹理与 NT 句柄池，避免逐帧建/毁驱动对象。
    if (!shared_tex_pool_ || shared_tex_pool_->width != w || shared_tex_pool_->height != h ||
        shared_tex_pool_->format != src_desc.Format) {
      if (shared_tex_pool_) {
        shared_tex_pool_->close();
      }
      shared_tex_pool_ = std::make_shared<SharedD3D11TexturePool>();
      shared_tex_pool_->width = w;
      shared_tex_pool_->height = h;
      shared_tex_pool_->format = src_desc.Format;
    }

    std::shared_ptr<SharedD3D11Slot> owner =
        shared_tex_pool_->acquire(d3d11_ctx->device, w, h, src_desc.Format);
    if (!owner) {
      return core::ErrorCode::unsupported_format;
    }

    D3D11_BOX src_box{};
    src_box.left = 0;
    src_box.top = 0;
    src_box.front = 0;
    src_box.right = w;
    src_box.bottom = h;
    src_box.back = 1;
    if (d3d11_ctx->lock != nullptr) {
      d3d11_ctx->lock(d3d11_ctx->lock_ctx);
    }
    d3d11_ctx->device_context->CopySubresourceRegion(owner->texture, 0, 0, 0, 0, src_tex, src_slice,
                                                     &src_box);
    if (!defer_export_flush_) {
      d3d11_ctx->device_context->Flush();
    } else {
      has_pending_export_flush_ = true;
    }
    if (d3d11_ctx->unlock != nullptr) {
      d3d11_ctx->unlock(d3d11_ctx->lock_ctx);
    }

    HANDLE nt_handle = owner->nt_handle;

    if (!platform_pool_) {
      core::BufferTraits pt;
      pt.create = []() -> void* { return new hal::ExternalPlatformBufferBox{}; };
      pt.destroy = [](void* p) { delete static_cast<hal::ExternalPlatformBufferBox*>(p); };
      pt.reset = [](void* p) {
        auto* b = static_cast<hal::ExternalPlatformBufferBox*>(p);
        *b = hal::ExternalPlatformBufferBox{};
      };
      pt.payload_size = 0;
      platform_pool_ = std::make_unique<core::FrameBufferPool>(pt, 40);
    }
    core::BufferHandle handle = platform_pool_->acquire();
    if (!handle.valid()) {
      return core::ErrorCode::decode_failed;
    }
    auto* box = static_cast<hal::ExternalPlatformBufferBox*>(handle.data());
    *box = hal::ExternalPlatformBufferBox{};
    box->kind = hal::ExternalMemoryHandleKind::win32_nt_handle;
    box->width = w;
    box->height = h;
    box->format = is_p010 ? hal::PixelFormat::p010 : hal::PixelFormat::nv12;
    box->win32_nt_handle = nt_handle;
    box->subresource_index = 0;
    box->native_owner = std::move(owner);

    hal::DecodedFrame decoded;
    decoded.frame = core::FrameRef(std::move(handle));
    decoded.pts = resolve_frame_pts(hw_frame_, last_submitted_pts_);
    decoded.completion_fence = 0;
    decoded.color = populate_decoded_frame_color(
        hw_frame_, is_p010 ? AV_PIX_FMT_P010LE : AV_PIX_FMT_NV12, output_color_,
        is_p010 ? hal::BitDepth::bit10 : hal::BitDepth::bit8);
    decoded.width = w;
    decoded.height = h;
    decoded.pixel_format = is_p010 ? hal::PixelFormat::p010 : hal::PixelFormat::nv12;
    decoded.texture_kind = hal::TextureKind::platform_buffer;
    decoded.decode_latency = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - started);
    latency_ = decoded.decode_latency;
    return decoded;
  }

  core::Expected<hal::DecodedFrame> emit_frame(std::chrono::steady_clock::time_point started) {
    if (hw_frame_->format == AV_PIX_FMT_D3D11 && prefer_platform_buffer_ &&
        !platform_zero_copy_failed_) {
      auto zc = try_emit_d3d11_zero_copy(started);
      if (zc) {
        return zc;
      }
      platform_zero_copy_failed_ = true;
    }
    const AVFrame* src = hw_frame_;
    if (hw_frame_->format == AV_PIX_FMT_D3D11) {
      av_frame_unref(sw_frame_);
      const int xfer = av_hwframe_transfer_data(sw_frame_, hw_frame_, 0);
      if (xfer < 0) {
        log_ffmpeg_error(options_.tracer, "d3d11va", "av_hwframe_transfer_data(d3d11va)", xfer);
        return core::ErrorCode::decode_failed;
      }
      sw_frame_->pts = hw_frame_->pts;
      sw_frame_->best_effort_timestamp = hw_frame_->best_effort_timestamp;
      sw_frame_->color_primaries = hw_frame_->color_primaries;
      sw_frame_->color_trc = hw_frame_->color_trc;
      sw_frame_->colorspace = hw_frame_->colorspace;
      sw_frame_->color_range = hw_frame_->color_range;
      src = sw_frame_;
    }

    const bool is_nv12 = (src->format == AV_PIX_FMT_NV12);
    const bool is_p010 = (src->format == AV_PIX_FMT_P010LE);
    if ((!is_nv12 && !is_p010) || src->width <= 0 || src->height <= 0) {
      return core::ErrorCode::unsupported_format;
    }

    const auto w = static_cast<std::uint32_t>(src->width);
    const auto h = static_cast<std::uint32_t>(src->height);
    const std::size_t bps = is_p010 ? 2U : 1U;
    if (!pool_ || cached_width_ != w || cached_height_ != h || cached_bps_ != bps) {
      cached_width_ = w;
      cached_height_ = h;
      cached_bps_ = bps;
      pool_ = std::make_unique<core::FrameBufferPool>(
          core::byte_buffer_traits(semi_planar_compact_bytes(w, h, bps)), 64);
    }

    core::BufferHandle handle = pool_->acquire();
    if (!handle.valid()) {
      return core::ErrorCode::decode_failed;
    }
    if (!copy_semi_planar_frame(*src, w, h, bps, static_cast<std::uint8_t*>(handle.data()))) {
      return core::ErrorCode::decode_failed;
    }

    hal::DecodedFrame decoded;
    decoded.frame = core::FrameRef(std::move(handle));
    decoded.pts = resolve_frame_pts(src, last_submitted_pts_);
    decoded.completion_fence = 0;
    decoded.color = populate_decoded_frame_color(
        src, static_cast<AVPixelFormat>(src->format), output_color_,
        is_p010 ? hal::BitDepth::bit10 : hal::BitDepth::bit8);
    decoded.width = w;
    decoded.height = h;
    decoded.pixel_format = is_p010 ? hal::PixelFormat::p010 : hal::PixelFormat::nv12;
    decoded.texture_kind = hal::TextureKind::cpu_buffer;
    decoded.decode_latency = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - started);
    latency_ = decoded.decode_latency;
    return decoded;
  }
#endif

  void reset_session() noexcept {
#if defined(_WIN32)
    queue_.clear();
    if (packet_ != nullptr) {
      av_packet_free(&packet_);
    }
    if (sw_frame_ != nullptr) {
      av_frame_free(&sw_frame_);
    }
    if (hw_frame_ != nullptr) {
      av_frame_free(&hw_frame_);
    }
    if (context_ != nullptr) {
      avcodec_free_context(&context_);
    }
    if (hw_device_ctx_ != nullptr) {
      av_buffer_unref(&hw_device_ctx_);
    }
    pool_.reset();
    platform_pool_.reset();
    if (shared_tex_pool_) {
      shared_tex_pool_->close();
      shared_tex_pool_.reset();
    }
    cached_width_ = 0;
    cached_height_ = 0;
    cached_bps_ = 1;
    prefer_platform_buffer_ = false;
    platform_zero_copy_failed_ = false;
#endif
    configured_ = false;
    is_nalu_codec_ = true;
    nal_length_size_ = 4U;
    has_parameter_sets_ = false;
    eos_signaled_ = false;
    eos_sent_ = false;
    last_submitted_pts_ = std::chrono::nanoseconds{0};
  }

  D3D11VADecoderOptions options_;
  bool configured_ = false;
  bool is_nalu_codec_ = true;
  std::uint8_t nal_length_size_ = 4U;
  bool has_parameter_sets_ = false;
  bool eos_signaled_ = false;
  bool eos_sent_ = false;
  hal::ColorInfo output_color_;
  std::chrono::nanoseconds latency_{0};
  std::chrono::nanoseconds last_submitted_pts_{0};
  std::optional<std::chrono::nanoseconds> discard_before_pts_;
  bool defer_export_flush_ = false;
#if defined(_WIN32)
  bool has_pending_export_flush_ = false;
  AVBufferRef* hw_device_ctx_ = nullptr;
  AVCodecContext* context_ = nullptr;
  AVFrame* hw_frame_ = nullptr;
  AVFrame* sw_frame_ = nullptr;
  AVPacket* packet_ = nullptr;
  std::deque<PendingPacket> queue_;
  std::unique_ptr<core::FrameBufferPool> pool_;
  std::unique_ptr<core::FrameBufferPool> platform_pool_;
  std::shared_ptr<SharedD3D11TexturePool> shared_tex_pool_;
  std::uint32_t cached_width_ = 0;
  std::uint32_t cached_height_ = 0;
  std::size_t cached_bps_ = 1;
  bool prefer_platform_buffer_ = false;
  bool platform_zero_copy_failed_ = false;
#endif
};

FFmpegD3D11VAVideoDecoder::FFmpegD3D11VAVideoDecoder(D3D11VADecoderOptions options)
    : impl_(std::make_unique<Impl>(options)) {}

FFmpegD3D11VAVideoDecoder::~FFmpegD3D11VAVideoDecoder() = default;

hal::DecoderCapabilities FFmpegD3D11VAVideoDecoder::query_capabilities() const noexcept {
  return impl_->capabilities();
}

bool FFmpegD3D11VAVideoDecoder::supports_codec(std::string_view codec) const noexcept {
  return impl_->supports_codec(codec);
}

core::Status FFmpegD3D11VAVideoDecoder::configure(const hal::DecoderConfig& config) {
  return impl_->configure(config);
}

core::Status FFmpegD3D11VAVideoDecoder::submit_packet(const hal::EncodedPacket& packet) {
  return impl_->submit(packet);
}

core::Task<core::Expected<hal::DecodedFrame>> FFmpegD3D11VAVideoDecoder::retrieve(
    const core::VideoToken& token) {
  co_return impl_->retrieve(token);
}

core::Status FFmpegD3D11VAVideoDecoder::signal_end_of_stream() {
  return impl_->signal_end_of_stream();
}

core::Status FFmpegD3D11VAVideoDecoder::flush() { return impl_->flush(); }

void FFmpegD3D11VAVideoDecoder::set_discard_before_pts(
    std::optional<std::chrono::nanoseconds> min_pts) noexcept {
  impl_->set_discard_before_pts(min_pts);
}

void FFmpegD3D11VAVideoDecoder::set_defer_export_flush(bool defer) noexcept {
  impl_->set_defer_export_flush(defer);
}

void FFmpegD3D11VAVideoDecoder::commit_pending_exports() noexcept {
  impl_->commit_pending_exports();
}

std::chrono::nanoseconds FFmpegD3D11VAVideoDecoder::latency() const noexcept {
  return impl_->latency();
}

}  // namespace yacut::ffmpeg
