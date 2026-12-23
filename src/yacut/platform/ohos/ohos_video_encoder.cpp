// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/ohos/ohos_video_encoder.hpp"

#include <multimedia/player_framework/native_avbuffer.h>
#include <multimedia/player_framework/native_avcapability.h>
#include <multimedia/player_framework/native_avcodec_base.h>
#include <multimedia/player_framework/native_avcodec_videoencoder.h>
#include <multimedia/player_framework/native_averrors.h>
#include <multimedia/player_framework/native_avformat.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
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

namespace yacut::platform::ohos {
namespace {

constexpr std::int64_t kNanosecondsPerSecond = 1'000'000'000LL;
constexpr std::int64_t kMicrosecondsPerSecond = 1'000'000LL;
constexpr std::uint32_t kMaxEncodeWidth = 4096U;
constexpr std::uint32_t kMaxEncodeHeight = 4096U;
constexpr std::uint32_t kMaxEncodeSessions = 4U;

constexpr auto kInputWaitTimeout = std::chrono::milliseconds(50);
constexpr auto kFlushDrainTimeout = std::chrono::milliseconds(2000);
constexpr auto kProbeWaitTimeout = std::chrono::milliseconds(500);

const char* mime_type_of(hal::VideoCodec codec) noexcept {
  switch (codec) {
    case hal::VideoCodec::h264:
      return OH_AVCODEC_MIMETYPE_VIDEO_AVC;
    case hal::VideoCodec::hevc:
      return OH_AVCODEC_MIMETYPE_VIDEO_HEVC;
    case hal::VideoCodec::av1:
    case hal::VideoCodec::vp9:
    case hal::VideoCodec::prores:
      return nullptr;
  }
  return nullptr;
}

std::int32_t to_ohos_color_primaries(hal::ColorPrimaries primaries) noexcept {
  switch (primaries) {
    case hal::ColorPrimaries::bt2020:
      return COLOR_PRIMARY_BT2020;
    case hal::ColorPrimaries::bt601:
      return COLOR_PRIMARY_BT601_525;
    case hal::ColorPrimaries::display_p3:
      return COLOR_PRIMARY_P3D65;
    case hal::ColorPrimaries::bt709:
    case hal::ColorPrimaries::unspecified:
    default:
      return COLOR_PRIMARY_BT709;
  }
}

std::int32_t to_ohos_transfer(hal::TransferFunction tf) noexcept {
  switch (tf) {
    case hal::TransferFunction::pq:
      return TRANSFER_CHARACTERISTIC_PQ;
    case hal::TransferFunction::hlg:
      return TRANSFER_CHARACTERISTIC_HLG;
    case hal::TransferFunction::linear:
      return TRANSFER_CHARACTERISTIC_LINEAR;
    case hal::TransferFunction::sdr:
    case hal::TransferFunction::unspecified:
    default:
      return TRANSFER_CHARACTERISTIC_BT709;
  }
}

std::int32_t to_ohos_matrix(hal::MatrixCoefficients matrix) noexcept {
  switch (matrix) {
    case hal::MatrixCoefficients::bt2020_ncl:
      return MATRIX_COEFFICIENT_BT2020_NCL;
    case hal::MatrixCoefficients::bt601:
      return MATRIX_COEFFICIENT_BT601_525;
    case hal::MatrixCoefficients::bt709:
    case hal::MatrixCoefficients::identity:
    case hal::MatrixCoefficients::unspecified:
    default:
      return MATRIX_COEFFICIENT_BT709;
  }
}

std::int32_t to_ohos_profile(hal::VideoCodec codec, hal::VideoProfile profile) noexcept {
  if (codec == hal::VideoCodec::h264) {
    switch (profile) {
      case hal::VideoProfile::h264_baseline:
        return AVC_PROFILE_BASELINE;
      case hal::VideoProfile::h264_main:
        return AVC_PROFILE_MAIN;
      case hal::VideoProfile::h264_high:
      case hal::VideoProfile::auto_select:
      default:
        return AVC_PROFILE_HIGH;
    }
  }
  if (codec == hal::VideoCodec::hevc) {
    return HEVC_PROFILE_MAIN;
  }
  return -1;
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

class OhosVideoEncoder::Impl {
 public:
  explicit Impl(OhosVideoEncoderOptions options) : options_(options) {}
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

    // 1. 探测会话：编码 1 帧空白 YUV 预提取 SPS/PPS/VPS（供封装器写头前调用 stream_params）。
    probing_.store(true, std::memory_order_release);
    if (const core::Status st = create_and_start_codec(); !st.ok()) {
      close();
      return st;
    }
    const bool probed = probe_parameter_sets();
    probing_.store(false, std::memory_order_release);
    if (!probed) {
      close();
      return core::ErrorCode::unsupported_format;
    }

    // 2. 重建干净的正式编码会话，确保第 0 帧 GOP / 时间戳 / 码控状态完全干净。
    destroy_codec();
    if (const core::Status st = create_and_start_codec(); !st.ok()) {
      close();
      return st;
    }

    backend_name_ =
        (config_.codec == hal::VideoCodec::hevc) ? "ohos-avcodec-hevc" : "ohos-avcodec-h264";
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
    std::lock_guard<std::mutex> lock(mutex_);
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

    InputSlot slot{};
    {
      std::unique_lock<std::mutex> lock(mutex_);
      const bool got = cv_.wait_for(lock, kInputWaitTimeout, [this] {
        return !free_inputs_.empty() || session_invalidated_.load(std::memory_order_acquire);
      });
      if (session_invalidated_.load(std::memory_order_acquire)) {
        lock.unlock();
        teardown_broken_session();
        return core::ErrorCode::session_invalidated;
      }
      if (got && !free_inputs_.empty()) {
        slot = free_inputs_.front();
        free_inputs_.pop_front();
      }
    }

    if (slot.buffer != nullptr) {
      OH_AVCodecBufferAttr attr{};
      attr.pts = 0;
      attr.size = 0;
      attr.offset = 0;
      attr.flags = AVCODEC_BUFFER_FLAGS_EOS;
      if (OH_AVBuffer_SetBufferAttr(slot.buffer, &attr) != AV_ERR_OK ||
          OH_VideoEncoder_PushInputBuffer(codec_, slot.index) != AV_ERR_OK) {
        return fail_runtime_codec();
      }
    } else {
      static_cast<void>(OH_VideoEncoder_NotifyEndOfStream(codec_));
    }

    {
      std::unique_lock<std::mutex> lock(mutex_);
      cv_.wait_for(lock, kFlushDrainTimeout, [this] {
        return output_eos_seen_ || session_invalidated_.load(std::memory_order_acquire);
      });
      if (session_invalidated_.load(std::memory_order_acquire)) {
        lock.unlock();
        teardown_broken_session();
        return core::ErrorCode::session_invalidated;
      }
      output_eos_seen_ = true;
    }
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
  struct InputSlot {
    std::uint32_t index = 0;
    OH_AVBuffer* buffer = nullptr;
  };

  core::Status fail_runtime_codec() noexcept {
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
    const double fps_d =
        static_cast<double>(config_.fps_numerator) / static_cast<double>(config_.fps_denominator);
    // OHOS OH_MD_KEY_I_FRAME_INTERVAL 单位为毫秒（0 表示全关键帧）。
    const std::int32_t i_frame_ms =
        config_.keyframe_interval.count() <= 0
            ? 0
            : static_cast<std::int32_t>(std::min<std::int64_t>(
                  config_.keyframe_interval.count(),
                  static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max())));

    const std::array<OH_AVPixelFormat, 2> kColorCandidates = {
        AV_PIXEL_FORMAT_NV12,
        AV_PIXEL_FORMAT_YUVI420,
    };

    for (const OH_AVPixelFormat pix_fmt : kColorCandidates) {
      OH_AVCodec* codec = OH_VideoEncoder_CreateByMime(mime);
      if (codec == nullptr) {
        return core::ErrorCode::unsupported_format;
      }

      OH_AVCodecCallback cb{};
      cb.onError = &Impl::on_error_cb;
      cb.onStreamChanged = &Impl::on_stream_changed_cb;
      cb.onNeedInputBuffer = &Impl::on_need_input_cb;
      cb.onNewOutputBuffer = &Impl::on_new_output_cb;
      if (OH_VideoEncoder_RegisterCallback(codec, cb, this) != AV_ERR_OK) {
        static_cast<void>(OH_VideoEncoder_Destroy(codec));
        return core::ErrorCode::backend_creation_failed;
      }

      OH_AVFormat* fmt = OH_AVFormat_Create();
      if (fmt == nullptr) {
        static_cast<void>(OH_VideoEncoder_Destroy(codec));
        return core::ErrorCode::backend_creation_failed;
      }

      OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_WIDTH, static_cast<std::int32_t>(config_.width));
      OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_HEIGHT, static_cast<std::int32_t>(config_.height));
      OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_PIXEL_FORMAT, static_cast<std::int32_t>(pix_fmt));
      OH_AVFormat_SetDoubleValue(fmt, OH_MD_KEY_FRAME_RATE, fps_d);
      OH_AVFormat_SetLongValue(fmt, OH_MD_KEY_BITRATE, static_cast<std::int64_t>(bitrate));
      OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_I_FRAME_INTERVAL, i_frame_ms);

      if (config_.rate_control == hal::VideoRateControlMode::cbr) {
        OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_VIDEO_ENCODE_BITRATE_MODE,
                                static_cast<std::int32_t>(CBR));
      } else if (config_.rate_control == hal::VideoRateControlMode::constant_quality) {
        OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_VIDEO_ENCODE_BITRATE_MODE,
                                static_cast<std::int32_t>(CQ));
        const std::int32_t q = std::clamp<std::int32_t>(
            static_cast<std::int32_t>(std::lround(config_.quality * 100.0F)), 0, 100);
        OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_QUALITY, q);
      } else {
        OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_VIDEO_ENCODE_BITRATE_MODE,
                                static_cast<std::int32_t>(VBR));
      }

      const std::int32_t prof = to_ohos_profile(config_.codec, config_.profile);
      if (prof >= 0) {
        OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_PROFILE, prof);
      }

      OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_COLOR_PRIMARIES,
                              to_ohos_color_primaries(effective_color_.primaries));
      OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_TRANSFER_CHARACTERISTICS,
                              to_ohos_transfer(effective_color_.transfer));
      OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_MATRIX_COEFFICIENTS,
                              to_ohos_matrix(effective_color_.matrix));
      OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_RANGE_FLAG,
                              effective_color_.range == hal::ColorRange::full ? 1 : 0);

      const OH_AVErrCode cfg_st = OH_VideoEncoder_Configure(codec, fmt);
      OH_AVFormat_Destroy(fmt);
      if (cfg_st != AV_ERR_OK) {
        static_cast<void>(OH_VideoEncoder_Destroy(codec));
        continue;
      }

      if (OH_VideoEncoder_Prepare(codec) != AV_ERR_OK ||
          OH_VideoEncoder_Start(codec) != AV_ERR_OK) {
        static_cast<void>(OH_VideoEncoder_Destroy(codec));
        continue;
      }

      codec_ = codec;
      started_ = true;
      input_pixel_format_ = pix_fmt;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        output_eos_seen_ = false;
      }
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

    // 1. 送入 1 帧中性黑 YUV 帧
    InputSlot slot{};
    {
      std::unique_lock<std::mutex> lock(mutex_);
      const bool got = cv_.wait_for(lock, kProbeWaitTimeout, [this] {
        return !free_inputs_.empty() || session_invalidated_.load(std::memory_order_acquire);
      });
      if (!got || free_inputs_.empty() || session_invalidated_.load(std::memory_order_acquire)) {
        return false;
      }
      slot = free_inputs_.front();
      free_inputs_.pop_front();
    }

    if (slot.buffer == nullptr) {
      return false;
    }
    std::uint8_t* dst = OH_AVBuffer_GetAddr(slot.buffer);
    const std::int32_t cap = OH_AVBuffer_GetCapacity(slot.buffer);
    if (dst == nullptr || cap <= 0 || static_cast<std::size_t>(cap) < frame_bytes) {
      return false;
    }
    std::memset(dst, 0x10, y_bytes);
    std::memset(dst + y_bytes, 0x80, uv_bytes);

    OH_AVCodecBufferAttr attr{};
    attr.pts = 0;
    attr.size = static_cast<std::int32_t>(frame_bytes);
    attr.offset = 0;
    attr.flags = AVCODEC_BUFFER_FLAGS_NONE;
    if (OH_AVBuffer_SetBufferAttr(slot.buffer, &attr) != AV_ERR_OK ||
        OH_VideoEncoder_PushInputBuffer(codec_, slot.index) != AV_ERR_OK) {
      return false;
    }

    // 2. 等待回调提取参数集；若未立即就绪则发 EOS 冲出。
    {
      std::unique_lock<std::mutex> lock(mutex_);
      if (cv_.wait_for(lock, std::chrono::milliseconds(150), [this] {
            return !parameter_sets_.empty() || session_invalidated_.load(std::memory_order_acquire);
          })) {
        return !parameter_sets_.empty();
      }
    }

    // 尝试再送一个 EOS 冲出参数集
    InputSlot eos_slot{};
    {
      std::unique_lock<std::mutex> lock(mutex_);
      if (cv_.wait_for(lock, std::chrono::milliseconds(100), [this] {
            return !free_inputs_.empty() || !parameter_sets_.empty() ||
                   session_invalidated_.load(std::memory_order_acquire);
          })) {
        if (!parameter_sets_.empty()) {
          return true;
        }
        if (!free_inputs_.empty()) {
          eos_slot = free_inputs_.front();
          free_inputs_.pop_front();
        }
      }
    }
    if (eos_slot.buffer != nullptr) {
      OH_AVCodecBufferAttr eos_attr{};
      eos_attr.flags = AVCODEC_BUFFER_FLAGS_EOS;
      static_cast<void>(OH_AVBuffer_SetBufferAttr(eos_slot.buffer, &eos_attr));
      static_cast<void>(OH_VideoEncoder_PushInputBuffer(codec_, eos_slot.index));
    }

    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait_for(lock, kProbeWaitTimeout, [this] {
      return !parameter_sets_.empty() || output_eos_seen_ ||
             session_invalidated_.load(std::memory_order_acquire);
    });
    return !parameter_sets_.empty();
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

    InputSlot slot{};
    {
      std::unique_lock<std::mutex> lock(mutex_);
      const bool got = cv_.wait_for(lock, kInputWaitTimeout, [this] {
        return !free_inputs_.empty() || session_invalidated_.load(std::memory_order_acquire);
      });
      if (session_invalidated_.load(std::memory_order_acquire)) {
        lock.unlock();
        teardown_broken_session();
        return core::ErrorCode::session_invalidated;
      }
      if (!got || free_inputs_.empty()) {
        return core::ErrorCode::no_slot;
      }
      slot = free_inputs_.front();
      free_inputs_.pop_front();
    }

    const std::uint32_t w = config_.width;
    const std::uint32_t h = config_.height;
    const std::size_t y_bytes = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    const std::size_t cw = static_cast<std::size_t>((w + 1U) / 2U);
    const std::size_t ch = static_cast<std::size_t>((h + 1U) / 2U);
    const std::size_t frame_bytes = y_bytes + cw * ch * 2U;

    if (slot.buffer == nullptr) {
      return fail_runtime_codec();
    }
    std::uint8_t* dst = OH_AVBuffer_GetAddr(slot.buffer);
    const std::int32_t cap = OH_AVBuffer_GetCapacity(slot.buffer);
    if (dst == nullptr || cap <= 0 || static_cast<std::size_t>(cap) < frame_bytes) {
      return fail_runtime_codec();
    }

    const auto* src_bytes = static_cast<const std::uint8_t*>(texture->native_texture);
    if (input_pixel_format_ == AV_PIXEL_FORMAT_NV12) {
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

    const std::int64_t pts_us =
        std::max<std::int64_t>(0LL, ticks_to_us(pts_ticks, time_base_.timescale));
    {
      std::lock_guard<std::mutex> lock(mutex_);
      submitted_pts_ticks_.push_back(pts_ticks);
    }

    OH_AVCodecBufferAttr attr{};
    attr.pts = pts_us;
    attr.size = static_cast<std::int32_t>(frame_bytes);
    attr.offset = 0;
    attr.flags = AVCODEC_BUFFER_FLAGS_NONE;
    if (OH_AVBuffer_SetBufferAttr(slot.buffer, &attr) != AV_ERR_OK ||
        OH_VideoEncoder_PushInputBuffer(codec_, slot.index) != AV_ERR_OK) {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!submitted_pts_ticks_.empty()) {
          submitted_pts_ticks_.pop_back();
        }
      }
      return fail_runtime_codec();
    }
    return {};
  }

  void on_error(std::int32_t /*error_code*/) noexcept {
    session_invalidated_.store(true, std::memory_order_release);
    cv_.notify_all();
  }

  void on_need_input_buffer(std::uint32_t index, OH_AVBuffer* buffer) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      free_inputs_.push_back(InputSlot{index, buffer});
    }
    cv_.notify_all();
  }

  void on_new_output_buffer(OH_AVCodec* codec, std::uint32_t index, OH_AVBuffer* buffer) {
    if (buffer == nullptr) {
      static_cast<void>(OH_VideoEncoder_FreeOutputBuffer(codec, index));
      return;
    }

    OH_AVCodecBufferAttr attr{};
    if (OH_AVBuffer_GetBufferAttr(buffer, &attr) != AV_ERR_OK) {
      static_cast<void>(OH_VideoEncoder_FreeOutputBuffer(codec, index));
      return;
    }

    const bool is_config = (attr.flags & AVCODEC_BUFFER_FLAGS_CODEC_DATA) != 0U;
    const bool is_eos = (attr.flags & AVCODEC_BUFFER_FLAGS_EOS) != 0U;
    const bool is_key = (attr.flags & AVCODEC_BUFFER_FLAGS_SYNC_FRAME) != 0U;
    const bool probing = probing_.load(std::memory_order_acquire);

    const std::uint8_t* raw = OH_AVBuffer_GetAddr(buffer);
    const std::int32_t cap = OH_AVBuffer_GetCapacity(buffer);

    if (raw != nullptr && attr.size > 0 && attr.offset >= 0 && attr.offset + attr.size <= cap) {
      const std::span<const std::uint8_t> bytes(raw + attr.offset,
                                                static_cast<std::size_t>(attr.size));
      if (is_config) {
        std::vector<std::vector<std::uint8_t>> parsed;
        if (extract_annexb_parameter_sets(bytes, config_.codec, parsed)) {
          std::lock_guard<std::mutex> lock(mutex_);
          parameter_sets_ = std::move(parsed);
        }
      } else if (!probing) {
        emit_encoded_packet(bytes, attr.pts, is_key);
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

    static_cast<void>(OH_VideoEncoder_FreeOutputBuffer(codec, index));

    if (is_eos) {
      std::lock_guard<std::mutex> lock(mutex_);
      output_eos_seen_ = true;
    }
    cv_.notify_all();
  }

  void emit_encoded_packet(std::span<const std::uint8_t> bytes, std::int64_t pts_us, bool is_key) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto out_buf = std::make_shared<std::vector<std::uint8_t>>();
    out_buf->reserve(bytes.size() + 128U);
    if (is_key && !has_leading_parameter_set(bytes, config_.codec)) {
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
        static_cast<void>(OH_VideoEncoder_Stop(codec_));
      }
      static_cast<void>(OH_VideoEncoder_Destroy(codec_));
      codec_ = nullptr;
    }
    started_ = false;
    std::lock_guard<std::mutex> lock(mutex_);
    free_inputs_.clear();
    output_eos_seen_ = false;
  }

  void teardown_broken_session() noexcept {
    destroy_codec();
    std::lock_guard<std::mutex> lock(mutex_);
    packets_.clear();
    submitted_pts_ticks_.clear();
  }

  void close() noexcept {
    probing_.store(false, std::memory_order_release);
    destroy_codec();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      packets_.clear();
      submitted_pts_ticks_.clear();
      parameter_sets_.clear();
    }
    backend_name_.clear();
    session_invalidated_.store(false, std::memory_order_release);
    has_last_dts_ = false;
    last_dts_ticks_ = 0;
    flushed_ = false;
    configured_ = false;
  }

  static void on_error_cb(OH_AVCodec* /*codec*/, std::int32_t error_code,
                          void* user_data) noexcept {
    if (auto* self = static_cast<Impl*>(user_data); self != nullptr) {
      self->on_error(error_code);
    }
  }

  static void on_stream_changed_cb(OH_AVCodec* /*codec*/, OH_AVFormat* /*format*/,
                                   void* /*user_data*/) noexcept {}

  static void on_need_input_cb(OH_AVCodec* /*codec*/, std::uint32_t index, OH_AVBuffer* buffer,
                               void* user_data) {
    if (auto* self = static_cast<Impl*>(user_data); self != nullptr) {
      self->on_need_input_buffer(index, buffer);
    }
  }

  static void on_new_output_cb(OH_AVCodec* codec, std::uint32_t index, OH_AVBuffer* buffer,
                               void* user_data) {
    if (auto* self = static_cast<Impl*>(user_data); self != nullptr) {
      self->on_new_output_buffer(codec, index, buffer);
    }
  }

  OhosVideoEncoderOptions options_;
  OH_AVCodec* codec_ = nullptr;
  bool started_ = false;
  bool configured_ = false;
  bool flushed_ = false;
  OH_AVPixelFormat input_pixel_format_ = AV_PIXEL_FORMAT_NV12;
  std::atomic<bool> probing_{false};
  std::atomic<bool> session_invalidated_{false};

  hal::VideoEncoderConfig config_{};
  hal::ExportVideoTimeBase time_base_{};
  hal::ColorInfo effective_color_{};
  std::string backend_name_;

  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<InputSlot> free_inputs_;
  std::vector<std::vector<std::uint8_t>> parameter_sets_;
  std::deque<hal::EncodedPacket> packets_;
  std::deque<std::int64_t> submitted_pts_ticks_;
  bool output_eos_seen_ = false;
  bool has_last_dts_ = false;
  std::int64_t last_dts_ticks_ = 0;
};

OhosVideoEncoder::OhosVideoEncoder(OhosVideoEncoderOptions options)
    : impl_(std::make_unique<Impl>(options)) {}

OhosVideoEncoder::~OhosVideoEncoder() = default;

hal::VideoEncoderCapabilities OhosVideoEncoder::query_capabilities() const noexcept {
  return impl_->query_capabilities();
}

core::Status OhosVideoEncoder::configure(const hal::VideoEncoderConfig& config) {
  return impl_->configure(config);
}

core::Status OhosVideoEncoder::submit_frame(const core::FrameRef& frame,
                                            std::chrono::nanoseconds pts) {
  return impl_->submit_frame(frame, pts);
}

core::Status OhosVideoEncoder::submit_frame_ticks(const core::FrameRef& frame,
                                                  std::int64_t pts_ticks,
                                                  std::uint32_t time_base_num,
                                                  std::uint32_t time_base_den) {
  return impl_->submit_frame_ticks(frame, pts_ticks, time_base_num, time_base_den);
}

core::Task<core::Expected<hal::EncodedPacket>> OhosVideoEncoder::retrieve_packet() {
  co_return impl_->retrieve_packet_sync();
}

core::Status OhosVideoEncoder::flush() { return impl_->flush(); }

std::chrono::nanoseconds OhosVideoEncoder::latency() const noexcept { return impl_->latency(); }

hal::VideoStreamParams OhosVideoEncoder::stream_params() const { return impl_->stream_params(); }

std::string_view OhosVideoEncoder::backend_name() const noexcept { return impl_->backend_name(); }

bool OhosVideoEncoder::session_invalidated() const noexcept { return impl_->session_invalidated(); }

}  // namespace yacut::platform::ohos
