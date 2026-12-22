// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/android/mediacodec_video_encoder.hpp"

#include <media/NdkMediaCodec.h>
#include <media/NdkMediaError.h>
#include <media/NdkMediaFormat.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "yacut/core/pixel_pack_utils.hpp"
#include "yacut/hal/renderer.hpp"

namespace yacut::platform::android {
namespace {

constexpr std::int64_t kNanosecondsPerSecond = 1'000'000'000LL;
constexpr std::int64_t kMicrosecondsPerSecond = 1'000'000LL;
constexpr std::uint32_t kMaxEncodeWidth = 4096U;
constexpr std::uint32_t kMaxEncodeHeight = 4096U;
constexpr std::uint32_t kMaxEncodeSessions = 4U;

constexpr std::int64_t kInputTimeoutUs = 10'000LL;
constexpr std::int64_t kFlushDrainTimeoutUs = 10'000LL;
constexpr int kMaxInputRetries = 20;
constexpr int kMaxFlushDrainPolls = 200;

// Android MediaCodecInfo.CodecCapabilities 颜色格式与码控常量（兼容 API 26）。
constexpr std::int32_t kColorFormatYuv420Planar = 19;       // I420 (YUV420P)
constexpr std::int32_t kColorFormatYuv420SemiPlanar = 21;   // NV12
constexpr std::int32_t kColorFormatYuv420Flexible = 0x7F420888;
constexpr std::int32_t kBitrateModeCq = 0;
constexpr std::int32_t kBitrateModeVbr = 1;
constexpr std::int32_t kBitrateModeCbr = 2;

// Android MediaFormat 色彩空间常量。
constexpr std::int32_t kAndroidColorStandardBt709 = 1;
constexpr std::int32_t kAndroidColorStandardBt601Ntsc = 4;
constexpr std::int32_t kAndroidColorStandardBt2020 = 6;
constexpr std::int32_t kAndroidColorTransferLinear = 1;
constexpr std::int32_t kAndroidColorTransferSdrVideo = 3;
constexpr std::int32_t kAndroidColorTransferSt2084 = 6;
constexpr std::int32_t kAndroidColorTransferHlg = 7;
constexpr std::int32_t kAndroidColorRangeFull = 1;
constexpr std::int32_t kAndroidColorRangeLimited = 2;

const char* mime_type_of(hal::VideoCodec codec) noexcept {
  switch (codec) {
    case hal::VideoCodec::h264:
      return "video/avc";
    case hal::VideoCodec::hevc:
      return "video/hevc";
    case hal::VideoCodec::av1:
    case hal::VideoCodec::vp9:
    case hal::VideoCodec::prores:
      return nullptr;
  }
  return nullptr;
}

std::int32_t to_android_color_standard(hal::ColorPrimaries primaries) noexcept {
  switch (primaries) {
    case hal::ColorPrimaries::bt2020:
      return kAndroidColorStandardBt2020;
    case hal::ColorPrimaries::bt601:
      return kAndroidColorStandardBt601Ntsc;
    case hal::ColorPrimaries::bt709:
    case hal::ColorPrimaries::display_p3:
    case hal::ColorPrimaries::unspecified:
    default:
      return kAndroidColorStandardBt709;
  }
}

std::int32_t to_android_color_transfer(hal::TransferFunction tf) noexcept {
  switch (tf) {
    case hal::TransferFunction::pq:
      return kAndroidColorTransferSt2084;
    case hal::TransferFunction::hlg:
      return kAndroidColorTransferHlg;
    case hal::TransferFunction::linear:
      return kAndroidColorTransferLinear;
    case hal::TransferFunction::sdr:
    case hal::TransferFunction::unspecified:
    default:
      return kAndroidColorTransferSdrVideo;
  }
}

std::int32_t to_android_color_range(hal::ColorRange range) noexcept {
  return (range == hal::ColorRange::full) ? kAndroidColorRangeFull : kAndroidColorRangeLimited;
}

std::int64_t ticks_to_ns(std::int64_t ticks, std::uint32_t timescale) noexcept {
  if (timescale == 0U) {
    return 0;
  }
  const std::int64_t den = static_cast<std::int64_t>(timescale);
  const std::int64_t whole = ticks / den;
  const std::int64_t rem = ticks % den;
  return whole * kNanosecondsPerSecond + (rem * kNanosecondsPerSecond) / den;
}

std::int64_t ticks_to_us(std::int64_t ticks, std::uint32_t timescale) noexcept {
  if (timescale == 0U) {
    return 0;
  }
  const std::int64_t den = static_cast<std::int64_t>(timescale);
  const std::int64_t whole = ticks / den;
  const std::int64_t rem = ticks % den;
  return whole * kMicrosecondsPerSecond + (rem * kMicrosecondsPerSecond) / den;
}

std::size_t find_start_code(std::span<const std::uint8_t> data, std::size_t from,
                            std::size_t& code_len) noexcept {
  for (std::size_t i = from; i + 2U < data.size(); ++i) {
    if (data[i] == 0U && data[i + 1U] == 0U) {
      if (data[i + 2U] == 1U) {
        code_len = 3U;
        return i;
      }
      if (i + 3U < data.size() && data[i + 2U] == 0U && data[i + 3U] == 1U) {
        code_len = 4U;
        return i;
      }
    }
  }
  code_len = 0U;
  return data.size();
}

bool is_parameter_set_nalu(hal::VideoCodec codec, std::span<const std::uint8_t> nalu) noexcept {
  if (nalu.empty()) {
    return false;
  }
  if (codec == hal::VideoCodec::h264) {
    const unsigned type = static_cast<unsigned>(nalu[0]) & 0x1FU;
    return type == 7U || type == 8U;
  }
  if (codec == hal::VideoCodec::hevc) {
    const unsigned type = (static_cast<unsigned>(nalu[0]) >> 1U) & 0x3FU;
    return type == 32U || type == 33U || type == 34U;
  }
  return false;
}

bool extract_annexb_parameter_sets(std::span<const std::uint8_t> input, hal::VideoCodec codec,
                                   std::vector<std::vector<std::uint8_t>>& out) {
  std::size_t code_len = 0U;
  std::size_t pos = find_start_code(input, 0U, code_len);
  bool found_any = false;
  while (pos < input.size()) {
    const std::size_t nalu_start = pos + code_len;
    std::size_t next_code_len = 0U;
    const std::size_t next_pos = find_start_code(input, nalu_start, next_code_len);
    const std::size_t nalu_size = next_pos - nalu_start;
    if (nalu_size > 0U) {
      const std::span<const std::uint8_t> nalu = input.subspan(nalu_start, nalu_size);
      if (is_parameter_set_nalu(codec, nalu)) {
        out.emplace_back(nalu.begin(), nalu.end());
        found_any = true;
      }
    }
    pos = next_pos;
    code_len = next_code_len;
  }
  return found_any;
}

bool has_leading_parameter_set(std::span<const std::uint8_t> annexb,
                               hal::VideoCodec codec) noexcept {
  std::size_t code_len = 0U;
  const std::size_t pos = find_start_code(annexb, 0U, code_len);
  if (pos >= annexb.size() || pos + code_len >= annexb.size()) {
    return false;
  }
  return is_parameter_set_nalu(codec, annexb.subspan(pos + code_len));
}

void append_annexb_nalu(std::vector<std::uint8_t>& out, const std::vector<std::uint8_t>& nalu) {
  if (nalu.empty()) {
    return;
  }
  out.push_back(0x00U);
  out.push_back(0x00U);
  out.push_back(0x00U);
  out.push_back(0x01U);
  out.insert(out.end(), nalu.begin(), nalu.end());
}

void pack_nv12_to_i420(const std::uint8_t* src, std::uint32_t w, std::uint32_t h,
                       std::uint8_t* dst_y, std::uint8_t* dst_u, std::uint8_t* dst_v) noexcept {
  const std::size_t y_bytes = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
  std::memcpy(dst_y, src, y_bytes);
  const std::size_t cw = static_cast<std::size_t>((w + 1U) / 2U);
  const std::size_t ch = static_cast<std::size_t>((h + 1U) / 2U);
  const std::uint8_t* src_uv = src + y_bytes;
  for (std::size_t i = 0; i < cw * ch; ++i) {
    dst_u[i] = src_uv[i * 2U];
    dst_v[i] = src_uv[i * 2U + 1U];
  }
}

void pack_i420_to_nv12(const std::uint8_t* src, std::uint32_t w, std::uint32_t h,
                       std::uint8_t* dst_y, std::uint8_t* dst_uv) noexcept {
  const std::size_t y_bytes = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
  std::memcpy(dst_y, src, y_bytes);
  const std::size_t cw = static_cast<std::size_t>((w + 1U) / 2U);
  const std::size_t ch = static_cast<std::size_t>((h + 1U) / 2U);
  const std::uint8_t* src_u = src + y_bytes;
  const std::uint8_t* src_v = src_u + cw * ch;
  for (std::size_t i = 0; i < cw * ch; ++i) {
    dst_uv[i * 2U] = src_u[i];
    dst_uv[i * 2U + 1U] = src_v[i];
  }
}

}  // namespace

class MediaCodecVideoEncoder::Impl {
 public:
  explicit Impl(MediaCodecEncoderOptions options) : options_(options) {}
  ~Impl() { close(); }

  hal::VideoEncoderCapabilities query_capabilities() const noexcept {
    return hal::VideoEncoderCapabilities{
        .codec = hal::VideoCodec::h264,
        .max_width = kMaxEncodeWidth,
        .max_height = kMaxEncodeHeight,
        .max_session_count = kMaxEncodeSessions,
        .supports_hdr = false,
        .supports_alpha = false,
    };
  }

  core::Status configure(const hal::VideoEncoderConfig& config) {
    if (config.width == 0U || config.height == 0U || config.fps_numerator == 0U ||
        config.fps_denominator == 0U) {
      return core::ErrorCode::invalid_argument;
    }
    if (config.width > kMaxEncodeWidth || config.height > kMaxEncodeHeight ||
        (config.width % 2U) != 0U || (config.height % 2U) != 0U) {
      return core::ErrorCode::unsupported_format;
    }
    if (mime_type_of(config.codec) == nullptr || config.preserve_alpha) {
      return core::ErrorCode::unsupported_format;
    }
    if (config.input_color.bit_depth == hal::BitDepth::bit10 ||
        config.input_color.bit_depth == hal::BitDepth::bit12 ||
        config.profile == hal::VideoProfile::hevc_main10) {
      return core::ErrorCode::unsupported_format;
    }

    close();

    hal::ColorInfo color = config.input_color;
    if (color.primaries == hal::ColorPrimaries::unspecified) {
      color.primaries = hal::ColorPrimaries::bt709;
    }
    if (color.transfer == hal::TransferFunction::unspecified) {
      color.transfer = hal::TransferFunction::sdr;
    }
    if (color.matrix == hal::MatrixCoefficients::identity ||
        color.matrix == hal::MatrixCoefficients::unspecified) {
      color.matrix = hal::MatrixCoefficients::bt709;
    }
    if (color.range == hal::ColorRange::unspecified) {
      color.range = hal::ColorRange::limited;
    }
    color.bit_depth = hal::BitDepth::bit8;

    config_ = config;
    effective_color_ = color;
    time_base_ =
        hal::compute_export_video_time_base(config.fps_numerator, config.fps_denominator);

    // 1. 建立探测会话并编码一帧空白帧，验证硬件支持并预提取 SPS/PPS/VPS（供写 MP4 头前调用 stream_params）。
    if (const core::Status st = create_and_start_codec(); !st.ok()) {
      close();
      return st;
    }
    if (!probe_parameter_sets()) {
      close();
      return core::ErrorCode::unsupported_format;
    }

    // 2. 重建干净的正式编码会话，确保第 0 帧的 GOP / 时间戳 / 码控状态完全干净。
    destroy_codec();
    if (const core::Status st = create_and_start_codec(); !st.ok()) {
      close();
      return st;
    }

    backend_name_ = (config_.codec == hal::VideoCodec::hevc) ? "android-mediacodec-hevc"
                                                             : "android-mediacodec-h264";
    flushed_ = false;
    configured_ = true;
    return {};
  }

  core::Status submit_frame(const core::FrameRef& frame, std::chrono::nanoseconds pts) {
    if (session_invalidated_.load(std::memory_order_acquire)) {
      teardown_broken_session();
      return core::ErrorCode::session_invalidated;
    }
    if (!configured_ || codec_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    const std::int64_t ticks = static_cast<std::int64_t>(
        std::llround(static_cast<double>(pts.count()) * static_cast<double>(time_base_.timescale) /
                     static_cast<double>(kNanosecondsPerSecond)));
    return submit_frame_internal(frame, ticks);
  }

  core::Status submit_frame_ticks(const core::FrameRef& frame, std::int64_t pts_ticks,
                                  std::uint32_t time_base_num, std::uint32_t time_base_den) {
    if (session_invalidated_.load(std::memory_order_acquire)) {
      teardown_broken_session();
      return core::ErrorCode::session_invalidated;
    }
    if (!configured_ || codec_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    if (time_base_num == 0U || time_base_den == 0U) {
      return core::ErrorCode::invalid_argument;
    }
    const std::int64_t scaled =
        (time_base_num == 1U && time_base_den == time_base_.timescale)
            ? pts_ticks
            : static_cast<std::int64_t>(std::llround(
                  static_cast<double>(pts_ticks) * static_cast<double>(time_base_num) *
                  static_cast<double>(time_base_.timescale) / static_cast<double>(time_base_den)));
    return submit_frame_internal(frame, scaled);
  }

  core::Expected<hal::EncodedPacket> retrieve_packet_sync() {
    if (session_invalidated_.load(std::memory_order_acquire)) {
      teardown_broken_session();
      return core::ErrorCode::session_invalidated;
    }
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    if (codec_ != nullptr && !output_eos_seen_) {
      const core::Status st = drain_outputs(/*timeout_us=*/0, /*probing=*/false);
      if (!st.ok()) {
        return st.error();
      }
    }
    if (!packets_.empty()) {
      hal::EncodedPacket pkt = std::move(packets_.front());
      packets_.pop_front();
      return pkt;
    }
    return (flushed_ && output_eos_seen_) ? core::ErrorCode::container_eof
                                          : core::ErrorCode::not_ready;
  }

  core::Status flush() {
    if (session_invalidated_.load(std::memory_order_acquire)) {
      teardown_broken_session();
      return core::ErrorCode::session_invalidated;
    }
    if (!configured_ || codec_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    if (flushed_) {
      return {};
    }
    flushed_ = true;

    // 提交空 EOS 输入包，并循环排空编码器内部剩余输出直至收到 OUTPUT EOS。
    bool eos_queued = false;
    for (int attempt = 0; attempt < kMaxInputRetries; ++attempt) {
      const core::Status dst = drain_outputs(/*timeout_us=*/0, /*probing=*/false);
      if (!dst.ok()) {
        return dst;
      }
      const ssize_t idx = AMediaCodec_dequeueInputBuffer(codec_, kInputTimeoutUs);
      if (idx >= 0) {
        const media_status_t q_st = AMediaCodec_queueInputBuffer(
            codec_, static_cast<std::size_t>(idx), 0, 0, 0, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
        if (q_st != AMEDIA_OK) {
          return fail_runtime_codec(q_st);
        }
        eos_queued = true;
        break;
      }
      if (idx != AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
        return fail_runtime_codec(static_cast<media_status_t>(idx));
      }
    }

    if (eos_queued) {
      for (int poll = 0; poll < kMaxFlushDrainPolls && !output_eos_seen_; ++poll) {
        const core::Status dst = drain_outputs(kFlushDrainTimeoutUs, /*probing=*/false);
        if (!dst.ok()) {
          return dst;
        }
      }
    }
    output_eos_seen_ = true;
    return {};
  }

  std::chrono::nanoseconds latency() const noexcept {
    if (!configured_ || config_.fps_numerator == 0U) {
      return std::chrono::nanoseconds::zero();
    }
    const std::int64_t frame_ns =
        kNanosecondsPerSecond * static_cast<std::int64_t>(config_.fps_denominator) /
        static_cast<std::int64_t>(config_.fps_numerator);
    return std::chrono::nanoseconds{frame_ns * 2LL};
  }

  hal::VideoStreamParams stream_params() const {
    hal::VideoStreamParams params;
    if (!configured_) {
      return params;
    }
    params.codec = config_.codec;
    params.profile = config_.profile;
    params.width = config_.width;
    params.height = config_.height;
    params.frame_duration = std::chrono::nanoseconds{
        kNanosecondsPerSecond * static_cast<std::int64_t>(time_base_.fps_den) /
        static_cast<std::int64_t>(time_base_.fps_num)};
    params.fps_numerator = time_base_.fps_num;
    params.fps_denominator = time_base_.fps_den;
    params.time_base_num = 1U;
    params.time_base_den = time_base_.timescale;
    params.color = effective_color_;
    params.hdr_metadata = config_.hdr_metadata;
    params.has_alpha = false;

    std::lock_guard<std::mutex> lock(mutex_);
    params.parameter_sets.reserve(parameter_sets_.size());
    for (const auto& set : parameter_sets_) {
      params.parameter_sets.emplace_back(set.data(), set.size());
    }
    return params;
  }

  std::string_view backend_name() const noexcept { return backend_name_; }
  bool session_invalidated() const noexcept {
    return session_invalidated_.load(std::memory_order_acquire);
  }

 private:
  core::Status fail_runtime_codec(media_status_t /*st*/) noexcept {
    session_invalidated_.store(true, std::memory_order_release);
    teardown_broken_session();
    return core::ErrorCode::session_invalidated;
  }

  core::Status create_and_start_codec() {
    const char* mime = mime_type_of(config_.codec);
    if (mime == nullptr) {
      return core::ErrorCode::unsupported_format;
    }

    const std::uint64_t bitrate =
        config_.bitrate > 0U ? config_.bitrate : hal::estimate_auto_video_bitrate(config_);
    const std::int32_t clamped_bitrate = static_cast<std::int32_t>(
        std::min<std::uint64_t>(bitrate, static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max())));
    const double fps_f =
        static_cast<double>(config_.fps_numerator) / static_cast<double>(config_.fps_denominator);
    const std::int32_t fps_i = std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(fps_f)));
    const std::int32_t i_frame_sec =
        config_.keyframe_interval.count() <= 0
            ? 0
            : std::max<std::int32_t>(1, static_cast<std::int32_t>(
                                            (config_.keyframe_interval.count() + 500LL) / 1000LL));

    // 依次协商显式 NV12 -> I420 -> Flexible，确保兼容各厂商硬件编码器且写入布局明确。
    const std::array<std::int32_t, 3> kColorCandidates = {
        kColorFormatYuv420SemiPlanar,
        kColorFormatYuv420Planar,
        kColorFormatYuv420Flexible,
    };

    for (const std::int32_t color_fmt : kColorCandidates) {
      AMediaCodec* codec = AMediaCodec_createEncoderByType(mime);
      if (codec == nullptr) {
        return core::ErrorCode::unsupported_format;
      }
      AMediaFormat* fmt = AMediaFormat_new();
      if (fmt == nullptr) {
        static_cast<void>(AMediaCodec_delete(codec));
        return core::ErrorCode::backend_creation_failed;
      }

      AMediaFormat_setString(fmt, "mime", mime);
      AMediaFormat_setInt32(fmt, "width", static_cast<std::int32_t>(config_.width));
      AMediaFormat_setInt32(fmt, "height", static_cast<std::int32_t>(config_.height));
      AMediaFormat_setInt32(fmt, "color-format", color_fmt);
      AMediaFormat_setInt32(fmt, "bitrate", clamped_bitrate);
      AMediaFormat_setInt32(fmt, "frame-rate", fps_i);
      AMediaFormat_setInt32(fmt, "i-frame-interval", i_frame_sec);
      AMediaFormat_setInt32(fmt, "stride", static_cast<std::int32_t>(config_.width));
      AMediaFormat_setInt32(fmt, "slice-height", static_cast<std::int32_t>(config_.height));

      if (config_.rate_control == hal::VideoRateControlMode::cbr) {
        AMediaFormat_setInt32(fmt, "bitrate-mode", kBitrateModeCbr);
      } else if (config_.rate_control == hal::VideoRateControlMode::constant_quality) {
        AMediaFormat_setInt32(fmt, "bitrate-mode", kBitrateModeCq);
      } else {
        AMediaFormat_setInt32(fmt, "bitrate-mode", kBitrateModeVbr);
      }

      AMediaFormat_setInt32(fmt, "color-standard",
                            to_android_color_standard(effective_color_.primaries));
      AMediaFormat_setInt32(fmt, "color-transfer",
                            to_android_color_transfer(effective_color_.transfer));
      AMediaFormat_setInt32(fmt, "color-range", to_android_color_range(effective_color_.range));

      const media_status_t cfg_st =
          AMediaCodec_configure(codec, fmt, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
      static_cast<void>(AMediaFormat_delete(fmt));
      if (cfg_st != AMEDIA_OK) {
        static_cast<void>(AMediaCodec_delete(codec));
        continue;
      }

      const media_status_t start_st = AMediaCodec_start(codec);
      if (start_st != AMEDIA_OK) {
        static_cast<void>(AMediaCodec_delete(codec));
        continue;
      }

      codec_ = codec;
      started_ = true;
      input_color_format_ = (color_fmt == kColorFormatYuv420Planar) ? kColorFormatYuv420Planar
                                                                    : kColorFormatYuv420SemiPlanar;
      output_eos_seen_ = false;
      return {};
    }

    return core::ErrorCode::unsupported_format;
  }

  bool probe_parameter_sets() {
    if (codec_ == nullptr) {
      return false;
    }
    const std::size_t y_bytes =
        static_cast<std::size_t>(config_.width) * static_cast<std::size_t>(config_.height);
    const std::size_t uv_bytes =
        static_cast<std::size_t>((config_.width + 1U) / 2U) *
        static_cast<std::size_t>((config_.height + 1U) / 2U) * 2U;
    const std::size_t frame_bytes = y_bytes + uv_bytes;

    // 1. 先单独送入 1 帧中性黑 YUV 帧（flags = 0），避免部分 OMX/Codec2 编码器在同包携带 EOS 时丢弃负载。
    const ssize_t idx = AMediaCodec_dequeueInputBuffer(codec_, 50'000LL);
    if (idx < 0) {
      return false;
    }
    std::size_t buf_size = 0U;
    std::uint8_t* dst =
        AMediaCodec_getInputBuffer(codec_, static_cast<std::size_t>(idx), &buf_size);
    if (dst == nullptr || buf_size < frame_bytes) {
      return false;
    }
    std::memset(dst, 0x10, y_bytes);
    std::memset(dst + y_bytes, 0x80, uv_bytes);
    if (AMediaCodec_queueInputBuffer(codec_, static_cast<std::size_t>(idx), 0, frame_bytes, 0,
                                     0U) != AMEDIA_OK) {
      return false;
    }

    // 2. 先短暂收割已就绪的 CODEC_CONFIG / OUTPUT_FORMAT_CHANGED；若尚未产出则再送独立 0 字节 EOS 冲出。
    auto has_param_sets = [this]() {
      std::lock_guard<std::mutex> lock(mutex_);
      return !parameter_sets_.empty();
    };
    for (int poll = 0; poll < 10; ++poll) {
      if (!drain_outputs(10'000LL, /*probing=*/true).ok()) {
        return false;
      }
      if (has_param_sets()) {
        return true;
      }
    }

    for (int attempt = 0; attempt < 10; ++attempt) {
      if (!drain_outputs(/*timeout_us=*/0, /*probing=*/true).ok()) {
        return false;
      }
      if (has_param_sets()) {
        return true;
      }
      const ssize_t eos_idx = AMediaCodec_dequeueInputBuffer(codec_, 20'000LL);
      if (eos_idx >= 0) {
        if (AMediaCodec_queueInputBuffer(codec_, static_cast<std::size_t>(eos_idx), 0, 0, 0,
                                         AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != AMEDIA_OK) {
          return false;
        }
        break;
      }
      if (eos_idx != AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
        return false;
      }
    }

    for (int poll = 0; poll < 60; ++poll) {
      if (!drain_outputs(10'000LL, /*probing=*/true).ok()) {
        return false;
      }
      if (has_param_sets()) {
        return true;
      }
      if (output_eos_seen_) {
        break;
      }
    }

    return has_param_sets();
  }

  core::Status submit_frame_internal(const core::FrameRef& frame, std::int64_t pts_ticks) {
    if (!configured_ || codec_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    if (flushed_ || !frame.valid()) {
      return core::ErrorCode::invalid_argument;
    }
    const auto* texture = frame.as<hal::GpuTexture>();
    if (texture == nullptr || texture->native_texture == nullptr ||
        texture->width != config_.width || texture->height != config_.height) {
      return core::ErrorCode::invalid_argument;
    }
    if (texture->kind != hal::TextureKind::cpu_buffer) {
      return core::ErrorCode::unsupported_format;
    }
    if (texture->format != hal::PixelFormat::bgra8 && texture->format != hal::PixelFormat::rgba8 &&
        texture->format != hal::PixelFormat::nv12 && texture->format != hal::PixelFormat::yuv420p) {
      return core::ErrorCode::unsupported_format;
    }

    ssize_t idx = -1;
    for (int attempt = 0; attempt < kMaxInputRetries; ++attempt) {
      const core::Status dst = drain_outputs(/*timeout_us=*/0, /*probing=*/false);
      if (!dst.ok()) {
        return dst;
      }
      idx = AMediaCodec_dequeueInputBuffer(codec_, kInputTimeoutUs);
      if (idx >= 0) {
        break;
      }
      if (idx != AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
        return fail_runtime_codec(static_cast<media_status_t>(idx));
      }
    }
    if (idx < 0) {
      return core::ErrorCode::no_slot;
    }

    const std::uint32_t w = config_.width;
    const std::uint32_t h = config_.height;
    const std::size_t y_bytes = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    const std::size_t cw = static_cast<std::size_t>((w + 1U) / 2U);
    const std::size_t ch = static_cast<std::size_t>((h + 1U) / 2U);
    const std::size_t frame_bytes = y_bytes + cw * ch * 2U;

    std::size_t buf_size = 0U;
    std::uint8_t* dst =
        AMediaCodec_getInputBuffer(codec_, static_cast<std::size_t>(idx), &buf_size);
    if (dst == nullptr || buf_size < frame_bytes) {
      return fail_runtime_codec(AMEDIA_ERROR_UNKNOWN);
    }

    const auto* src_bytes = static_cast<const std::uint8_t*>(texture->native_texture);
    if (input_color_format_ == kColorFormatYuv420SemiPlanar) {
      std::uint8_t* dst_uv = dst + y_bytes;
      if (texture->format == hal::PixelFormat::nv12) {
        std::memcpy(dst, src_bytes, frame_bytes);
      } else if (texture->format == hal::PixelFormat::yuv420p) {
        pack_i420_to_nv12(src_bytes, w, h, dst, dst_uv);
      } else {
        core::convert_rgb32_to_nv12(src_bytes, w, h, texture->format == hal::PixelFormat::rgba8,
                                    effective_color_, dst, w, dst_uv, cw * 2U);
      }
    } else {
      std::uint8_t* dst_u = dst + y_bytes;
      std::uint8_t* dst_v = dst_u + cw * ch;
      if (texture->format == hal::PixelFormat::yuv420p) {
        std::memcpy(dst, src_bytes, frame_bytes);
      } else if (texture->format == hal::PixelFormat::nv12) {
        pack_nv12_to_i420(src_bytes, w, h, dst, dst_u, dst_v);
      } else {
        core::convert_rgb32_to_yuv420p(src_bytes, w, h, texture->format == hal::PixelFormat::rgba8,
                                       effective_color_, dst, w, dst_u, cw, dst_v, cw);
      }
    }

    const std::int64_t pts_us = std::max<std::int64_t>(0LL, ticks_to_us(pts_ticks, time_base_.timescale));
    submitted_pts_ticks_.push_back(pts_ticks);

    const media_status_t q_st = AMediaCodec_queueInputBuffer(
        codec_, static_cast<std::size_t>(idx), 0, frame_bytes, static_cast<std::uint64_t>(pts_us),
        0U);
    if (q_st != AMEDIA_OK) {
      if (!submitted_pts_ticks_.empty()) {
        submitted_pts_ticks_.pop_back();
      }
      return fail_runtime_codec(q_st);
    }

    return drain_outputs(/*timeout_us=*/0, /*probing=*/false);
  }

  void try_extract_csd_from_output_format() {
    if (codec_ == nullptr) {
      return;
    }
    AMediaFormat* fmt = AMediaCodec_getOutputFormat(codec_);
    if (fmt == nullptr) {
      return;
    }
    std::vector<std::vector<std::uint8_t>> sets;
    void* data = nullptr;
    std::size_t size = 0U;
    if (AMediaFormat_getBuffer(fmt, "csd-0", &data, &size) && data != nullptr && size > 0U) {
      extract_annexb_parameter_sets(
          std::span<const std::uint8_t>(static_cast<const std::uint8_t*>(data), size),
          config_.codec, sets);
    }
    data = nullptr;
    size = 0U;
    if (AMediaFormat_getBuffer(fmt, "csd-1", &data, &size) && data != nullptr && size > 0U) {
      extract_annexb_parameter_sets(
          std::span<const std::uint8_t>(static_cast<const std::uint8_t*>(data), size),
          config_.codec, sets);
    }
    static_cast<void>(AMediaFormat_delete(fmt));
    if (!sets.empty()) {
      std::lock_guard<std::mutex> lock(mutex_);
      parameter_sets_ = std::move(sets);
    }
  }

  core::Status drain_outputs(std::int64_t timeout_us, bool probing) {
    if (codec_ == nullptr) {
      return {};
    }
    for (;;) {
      AMediaCodecBufferInfo info{};
      const ssize_t out_idx = AMediaCodec_dequeueOutputBuffer(codec_, &info, timeout_us);
      timeout_us = 0;
      if (out_idx == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
        return {};
      }
      if (out_idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
        try_extract_csd_from_output_format();
        continue;
      }
      if (out_idx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
        continue;
      }
      if (out_idx < 0) {
        if (probing) {
          return core::ErrorCode::unsupported_format;
        }
        return fail_runtime_codec(static_cast<media_status_t>(out_idx));
      }

      const bool is_config = (info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) != 0U;
      const bool is_eos = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0U;
      const bool is_key = (info.flags & AMEDIACODEC_BUFFER_FLAG_KEY_FRAME) != 0U;

      std::size_t buf_size = 0U;
      const std::uint8_t* raw =
          AMediaCodec_getOutputBuffer(codec_, static_cast<std::size_t>(out_idx), &buf_size);

      if (raw != nullptr && info.size > 0 && info.offset >= 0 &&
          static_cast<std::size_t>(info.offset) + static_cast<std::size_t>(info.size) <= buf_size) {
        const std::span<const std::uint8_t> bytes(raw + info.offset,
                                                  static_cast<std::size_t>(info.size));
        if (is_config) {
          std::vector<std::vector<std::uint8_t>> parsed;
          if (extract_annexb_parameter_sets(bytes, config_.codec, parsed)) {
            std::lock_guard<std::mutex> lock(mutex_);
            parameter_sets_ = std::move(parsed);
          }
        } else if (!probing) {
          emit_encoded_packet(bytes, info.presentationTimeUs, is_key);
        } else if (is_key) {
          std::vector<std::vector<std::uint8_t>> parsed;
          if (extract_annexb_parameter_sets(bytes, config_.codec, parsed)) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (parameter_sets_.empty()) {
              parameter_sets_ = std::move(parsed);
            }
          }
        }
      }

      const media_status_t rel_st =
          AMediaCodec_releaseOutputBuffer(codec_, static_cast<std::size_t>(out_idx), false);
      if (rel_st != AMEDIA_OK) {
        if (probing) {
          return core::ErrorCode::unsupported_format;
        }
        return fail_runtime_codec(rel_st);
      }

      if (is_eos) {
        output_eos_seen_ = true;
        return {};
      }
    }
  }

  void emit_encoded_packet(std::span<const std::uint8_t> bytes, std::int64_t pts_us, bool is_key) {
    auto out_buf = std::make_shared<std::vector<std::uint8_t>>();
    out_buf->reserve(bytes.size() + 128U);
    if (is_key && !has_leading_parameter_set(bytes, config_.codec)) {
      std::lock_guard<std::mutex> lock(mutex_);
      for (const auto& ps : parameter_sets_) {
        append_annexb_nalu(*out_buf, ps);
      }
    }
    out_buf->insert(out_buf->end(), bytes.begin(), bytes.end());

    std::int64_t pts_ticks = 0;
    if (!submitted_pts_ticks_.empty()) {
      pts_ticks = submitted_pts_ticks_.front();
      submitted_pts_ticks_.pop_front();
    } else {
      pts_ticks = static_cast<std::int64_t>(
          std::llround(static_cast<double>(pts_us) * static_cast<double>(time_base_.timescale) /
                       static_cast<double>(kMicrosecondsPerSecond)));
    }
    std::int64_t dts_ticks = pts_ticks;
    if (has_last_dts_ && dts_ticks <= last_dts_ticks_) {
      dts_ticks = last_dts_ticks_ + 1;
    }
    has_last_dts_ = true;
    last_dts_ticks_ = dts_ticks;

    hal::EncodedPacket pkt;
    pkt.data = std::span<const std::uint8_t>(out_buf->data(), out_buf->size());
    pkt.owner = std::move(out_buf);
    pkt.raw_pts = pts_ticks;
    pkt.raw_dts = dts_ticks;
    pkt.raw_duration = time_base_.ticks_per_frame;
    pkt.time_base_num = 1U;
    pkt.time_base_den = time_base_.timescale;
    pkt.pts = std::chrono::nanoseconds{ticks_to_ns(pts_ticks, time_base_.timescale)};
    pkt.dts = std::chrono::nanoseconds{ticks_to_ns(dts_ticks, time_base_.timescale)};
    pkt.kind = hal::StreamKind::video;
    pkt.stream_index = 0U;
    pkt.is_key_frame = is_key;
    pkt.contains_parameter_sets = is_key;
    pkt.bitstream_format = hal::BitstreamFormat::annexb;
    packets_.push_back(std::move(pkt));
  }

  void destroy_codec() noexcept {
    if (codec_ != nullptr) {
      if (started_) {
        static_cast<void>(AMediaCodec_stop(codec_));
      }
      static_cast<void>(AMediaCodec_delete(codec_));
      codec_ = nullptr;
    }
    started_ = false;
    output_eos_seen_ = false;
  }

  void teardown_broken_session() noexcept {
    destroy_codec();
    packets_.clear();
    submitted_pts_ticks_.clear();
  }

  void close() noexcept {
    destroy_codec();
    packets_.clear();
    submitted_pts_ticks_.clear();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      parameter_sets_.clear();
    }
    backend_name_.clear();
    session_invalidated_.store(false, std::memory_order_release);
    has_last_dts_ = false;
    last_dts_ticks_ = 0;
    flushed_ = false;
    configured_ = false;
  }

  MediaCodecEncoderOptions options_;
  AMediaCodec* codec_ = nullptr;
  bool started_ = false;
  bool configured_ = false;
  bool flushed_ = false;
  bool output_eos_seen_ = false;
  std::int32_t input_color_format_ = kColorFormatYuv420SemiPlanar;
  std::atomic<bool> session_invalidated_{false};

  hal::VideoEncoderConfig config_{};
  hal::ExportVideoTimeBase time_base_{};
  hal::ColorInfo effective_color_{};
  std::string backend_name_;

  mutable std::mutex mutex_;
  std::vector<std::vector<std::uint8_t>> parameter_sets_;
  std::deque<hal::EncodedPacket> packets_;
  std::deque<std::int64_t> submitted_pts_ticks_;
  bool has_last_dts_ = false;
  std::int64_t last_dts_ticks_ = 0;
};

MediaCodecVideoEncoder::MediaCodecVideoEncoder(MediaCodecEncoderOptions options)
    : impl_(std::make_unique<Impl>(options)) {}

MediaCodecVideoEncoder::~MediaCodecVideoEncoder() = default;

hal::VideoEncoderCapabilities MediaCodecVideoEncoder::query_capabilities() const noexcept {
  return impl_->query_capabilities();
}

core::Status MediaCodecVideoEncoder::configure(const hal::VideoEncoderConfig& config) {
  return impl_->configure(config);
}

core::Status MediaCodecVideoEncoder::submit_frame(const core::FrameRef& frame,
                                                  std::chrono::nanoseconds pts) {
  return impl_->submit_frame(frame, pts);
}

core::Status MediaCodecVideoEncoder::submit_frame_ticks(const core::FrameRef& frame,
                                                        std::int64_t pts_ticks,
                                                        std::uint32_t time_base_num,
                                                        std::uint32_t time_base_den) {
  return impl_->submit_frame_ticks(frame, pts_ticks, time_base_num, time_base_den);
}

core::Task<core::Expected<hal::EncodedPacket>> MediaCodecVideoEncoder::retrieve_packet() {
  co_return impl_->retrieve_packet_sync();
}

core::Status MediaCodecVideoEncoder::flush() { return impl_->flush(); }

std::chrono::nanoseconds MediaCodecVideoEncoder::latency() const noexcept {
  return impl_->latency();
}

hal::VideoStreamParams MediaCodecVideoEncoder::stream_params() const {
  return impl_->stream_params();
}

std::string_view MediaCodecVideoEncoder::backend_name() const noexcept {
  return impl_->backend_name();
}

bool MediaCodecVideoEncoder::session_invalidated() const noexcept {
  return impl_->session_invalidated();
}

}  // namespace yacut::platform::android
