// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/ffmpeg/soft_video_decoder.hpp"
#include "yacut/ffmpeg/soft_frame_normalizer.hpp"
#include "yacut/ffmpeg/video_decoder_common.hpp"

#include <algorithm>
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
  const std::string canonical = canonical_codec_name(name);

  if (canonical == "av1") {
    if (const AVCodec* dav1d = avcodec_find_decoder_by_name("libdav1d"); dav1d != nullptr) {
      return dav1d;
    }
    return avcodec_find_decoder(AV_CODEC_ID_AV1);
  }
  if (canonical == "vp9") {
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
  if (canonical == "vp8") {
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
  if (const AVCodecID known_id = codec_id_for_canonical(canonical);
      known_id != AV_CODEC_ID_NONE) {
    return avcodec_find_decoder(known_id);
  }
  if (canonical == "jpeg") {
    return avcodec_find_decoder(AV_CODEC_ID_MJPEG);
  }
  if (canonical == "mpeg1video" || canonical == "mpeg1") {
    return avcodec_find_decoder(AV_CODEC_ID_MPEG1VIDEO);
  }
  if (canonical == "wmv2") {
    return avcodec_find_decoder(AV_CODEC_ID_WMV2);
  }
  if (canonical == "wmv1") {
    return avcodec_find_decoder(AV_CODEC_ID_WMV1);
  }
  if (canonical == "vvc" || canonical == "h266" || canonical == "vvc1" || canonical == "vvi1") {
    return avcodec_find_decoder_by_name("vvc");
  }
  if (canonical == "prores" || canonical == "prores_ks" || canonical == "apch" ||
      canonical == "apcn" || canonical == "apcs" || canonical == "apco" || canonical == "ap4h" ||
      canonical == "ap4x") {
    return avcodec_find_decoder(AV_CODEC_ID_PRORES);
  }
  if (canonical == "gif") {
    return avcodec_find_decoder(AV_CODEC_ID_GIF);
  }
  if (canonical == "apng") {
    return avcodec_find_decoder(AV_CODEC_ID_APNG);
  }
  if (canonical == "theora") {
    return avcodec_find_decoder(AV_CODEC_ID_THEORA);
  }
  if (canonical == "flv1" || canonical == "flv") {
    return avcodec_find_decoder(AV_CODEC_ID_FLV1);
  }
  if (canonical == "h263") {
    return avcodec_find_decoder(AV_CODEC_ID_H263);
  }
  if (canonical == "msmpeg4v3" || canonical == "msmpeg4") {
    return avcodec_find_decoder(AV_CODEC_ID_MSMPEG4V3);
  }
  if (canonical == "msmpeg4v2") {
    return avcodec_find_decoder(AV_CODEC_ID_MSMPEG4V2);
  }
  if (canonical == "msmpeg4v1") {
    return avcodec_find_decoder(AV_CODEC_ID_MSMPEG4V1);
  }

  if (const AVCodec* by_name = avcodec_find_decoder_by_name(canonical.c_str());
      by_name != nullptr && by_name->type == AVMEDIA_TYPE_VIDEO) {
    return by_name;
  }
  return nullptr;
}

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

}  // namespace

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

    if (!attach_decoder_extradata(*context_, config, nalu_stream)) {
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
    nal_length_size_ =
        nalu_stream ? resolve_avcc_nal_length_size(
                          canonical_codec_name(config.selected_capabilities.codec),
                          config.extradata)
                    : 4U;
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
    nal_length_size_ = 4U;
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
    decoded.pts = resolve_frame_pts(frame_, last_submitted_pts_);
    decoded.completion_fence = 0;

    const hal::BitDepth default_depth =
        is_10bit_output_format(layout_->format) ? hal::BitDepth::bit10 : hal::BitDepth::bit8;
    hal::ColorInfo color = populate_decoded_frame_color(
        frame_, static_cast<AVPixelFormat>(frame_->format), output_color_, default_depth);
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
    if (color.bit_depth == hal::BitDepth::bit12 && is_10bit_output_format(layout_->format)) {
      color.bit_depth = hal::BitDepth::bit10;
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

  void log_error(const char* operation, int error) const {
    options_.tracer.logf(core::LogLevel::error, core::TraceContext{},
                         "decode: %s failed: %s", operation, error_text(error).c_str());
  }

  SoftDecoderOptions options_;
  bool configured_ = false;
  bool is_raw_rgba_anim_ = false;
  bool is_nalu_codec_ = true;
  std::uint8_t nal_length_size_ = 4U;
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
