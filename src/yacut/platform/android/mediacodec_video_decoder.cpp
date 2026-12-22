// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/android/mediacodec_video_decoder.hpp"

#include <media/NdkMediaCodec.h>
#include <media/NdkMediaError.h>
#include <media/NdkMediaFormat.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "yacut/core/runtime/buffer_pool.hpp"

namespace yacut::platform::android {
namespace {

constexpr std::uint32_t kMaxDimension = 8192U;
constexpr std::size_t kFramePoolRetained = 24U;
// 非负微秒偏置（约 1000s），避免负 PTS 预滚帧转 uint64_t 下溢同时严格保持时间顺序供 MediaCodec 重排。
constexpr std::int64_t kPtsBiasUs = 1'000'000'000LL;
constexpr std::int64_t kInputDequeueTimeoutUs = 5'000LL;
constexpr std::int64_t kEosDrainTimeoutUs = 10'000LL;
constexpr int kMaxInputRetries = 8;
constexpr int kMaxEosDrainPolls = 100;

// Android MediaCodecInfo.CodecCapabilities 稳定整型常量（兼容 API 26）。
constexpr std::int32_t kColorFormatYuv420Planar = 19;             // I420 (YUV420P)
constexpr std::int32_t kColorFormatYuv420SemiPlanar = 21;         // NV12
constexpr std::int32_t kColorFormatYuv420PackedSemiPlanar = 39;   // NV12 packed
constexpr std::int32_t kColorFormatYuv420Flexible = 0x7F420888;   // 2135033992
constexpr std::int32_t kColorFormatQcomSemiPlanar32m = 0x7FA30C04;

// Android MediaFormat 色彩空间稳定整型常量（API 24+）。
constexpr std::int32_t kAndroidColorStandardBt709 = 1;
constexpr std::int32_t kAndroidColorStandardBt601Pal = 2;
constexpr std::int32_t kAndroidColorStandardBt601Ntsc = 4;
constexpr std::int32_t kAndroidColorStandardBt2020 = 6;
constexpr std::int32_t kAndroidColorTransferLinear = 1;
constexpr std::int32_t kAndroidColorTransferSdrVideo = 3;
constexpr std::int32_t kAndroidColorTransferSt2084 = 6;
constexpr std::int32_t kAndroidColorTransferHlg = 7;
constexpr std::int32_t kAndroidColorRangeFull = 1;
constexpr std::int32_t kAndroidColorRangeLimited = 2;

enum class CodecKind : std::uint8_t {
  unknown = 0,
  h264,
  hevc,
  vp9,
  av1,
};

CodecKind parse_codec(std::string_view name) noexcept {
  if (name == "h264" || name == "avc" || name == "avc1") {
    return CodecKind::h264;
  }
  if (name == "hevc" || name == "h265" || name == "hvc1" || name == "hev1") {
    return CodecKind::hevc;
  }
  if (name == "vp9" || name == "vp09") {
    return CodecKind::vp9;
  }
  if (name == "av1" || name == "av01") {
    return CodecKind::av1;
  }
  return CodecKind::unknown;
}

const char* mime_type_of(CodecKind kind) noexcept {
  switch (kind) {
    case CodecKind::h264:
      return "video/avc";
    case CodecKind::hevc:
      return "video/hevc";
    case CodecKind::vp9:
      return "video/x-vnd.on2.vp9";
    case CodecKind::av1:
      return "video/av01";
    case CodecKind::unknown:
      return nullptr;
  }
  return nullptr;
}

bool is_nalu_codec(CodecKind kind) noexcept {
  return kind == CodecKind::h264 || kind == CodecKind::hevc;
}

bool is_session_invalidated_status(media_status_t st) noexcept {
  return st == AMEDIACODEC_ERROR_RECLAIMED || st == AMEDIACODEC_ERROR_INSUFFICIENT_RESOURCE ||
         st == AMEDIA_ERROR_UNKNOWN || st == AMEDIA_ERROR_INVALID_OBJECT ||
         st == AMEDIA_ERROR_INVALID_OPERATION;
}

std::span<const std::uint8_t> strip_start_code(std::span<const std::uint8_t> nalu) noexcept {
  if (nalu.size() >= 4U && nalu[0] == 0U && nalu[1] == 0U && nalu[2] == 0U && nalu[3] == 1U) {
    return nalu.subspan(4U);
  }
  if (nalu.size() >= 3U && nalu[0] == 0U && nalu[1] == 0U && nalu[2] == 1U) {
    return nalu.subspan(3U);
  }
  return nalu;
}

void append_annexb_nalu(std::vector<std::uint8_t>& out, std::span<const std::uint8_t> raw_nalu) {
  const std::span<const std::uint8_t> body = strip_start_code(raw_nalu);
  if (body.empty()) {
    return;
  }
  out.push_back(0x00U);
  out.push_back(0x00U);
  out.push_back(0x00U);
  out.push_back(0x01U);
  out.insert(out.end(), body.begin(), body.end());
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

bool is_parameter_set_nalu(CodecKind codec, std::span<const std::uint8_t> nalu) noexcept {
  if (nalu.empty()) {
    return false;
  }
  if (codec == CodecKind::h264) {
    const unsigned type = static_cast<unsigned>(nalu[0]) & 0x1FU;
    return type == 7U || type == 8U;
  }
  if (codec == CodecKind::hevc) {
    const unsigned type = (static_cast<unsigned>(nalu[0]) >> 1U) & 0x3FU;
    return type == 32U || type == 33U || type == 34U;
  }
  return false;
}

// 解析 AVCC (avcC) extradata -> SPS/PPS NALU 列表。
bool parse_avcc_extradata(std::span<const std::uint8_t> extra,
                          std::vector<std::vector<std::uint8_t>>& out_sets) {
  if (extra.size() < 7U || extra[0] != 1U) {
    return false;
  }
  std::size_t pos = 5U;
  const std::size_t num_sps = static_cast<std::size_t>(extra[pos++] & 0x1FU);
  for (std::size_t i = 0; i < num_sps; ++i) {
    if (pos + 2U > extra.size()) {
      return false;
    }
    const std::size_t len = (static_cast<std::size_t>(extra[pos]) << 8U) | extra[pos + 1U];
    pos += 2U;
    if (len == 0U || pos + len > extra.size()) {
      return false;
    }
    out_sets.emplace_back(extra.begin() + static_cast<std::ptrdiff_t>(pos),
                          extra.begin() + static_cast<std::ptrdiff_t>(pos + len));
    pos += len;
  }
  if (pos >= extra.size()) {
    return !out_sets.empty();
  }
  const std::size_t num_pps = static_cast<std::size_t>(extra[pos++]);
  for (std::size_t i = 0; i < num_pps; ++i) {
    if (pos + 2U > extra.size()) {
      return false;
    }
    const std::size_t len = (static_cast<std::size_t>(extra[pos]) << 8U) | extra[pos + 1U];
    pos += 2U;
    if (len == 0U || pos + len > extra.size()) {
      return false;
    }
    out_sets.emplace_back(extra.begin() + static_cast<std::ptrdiff_t>(pos),
                          extra.begin() + static_cast<std::ptrdiff_t>(pos + len));
    pos += len;
  }
  return !out_sets.empty();
}

// 解析 HVCC (hvcC) extradata -> VPS/SPS/PPS NALU 列表。
bool parse_hvcc_extradata(std::span<const std::uint8_t> extra,
                          std::vector<std::vector<std::uint8_t>>& out_sets) {
  if (extra.size() < 23U || extra[0] != 1U) {
    return false;
  }
  const std::size_t num_arrays = static_cast<std::size_t>(extra[22]);
  std::size_t pos = 23U;
  for (std::size_t a = 0; a < num_arrays; ++a) {
    if (pos + 3U > extra.size()) {
      return false;
    }
    ++pos;  // completeness + nal_unit_type
    const std::size_t num_nalus = (static_cast<std::size_t>(extra[pos]) << 8U) | extra[pos + 1U];
    pos += 2U;
    for (std::size_t n = 0; n < num_nalus; ++n) {
      if (pos + 2U > extra.size()) {
        return false;
      }
      const std::size_t len = (static_cast<std::size_t>(extra[pos]) << 8U) | extra[pos + 1U];
      pos += 2U;
      if (len == 0U || pos + len > extra.size()) {
        return false;
      }
      out_sets.emplace_back(extra.begin() + static_cast<std::ptrdiff_t>(pos),
                            extra.begin() + static_cast<std::ptrdiff_t>(pos + len));
      pos += len;
    }
  }
  return !out_sets.empty();
}

// 将 4 字节大端长度前缀 AVCC/HVCC 负载转为 Annex-B；同时可选提取带内参数集。
bool avcc_to_annexb(std::span<const std::uint8_t> input, CodecKind codec,
                    std::vector<std::uint8_t>& out,
                    std::vector<std::vector<std::uint8_t>>* extracted_ps) {
  out.clear();
  out.reserve(input.size() + 32U);
  std::size_t pos = 0;
  while (pos < input.size()) {
    if (input.size() - pos < 4U) {
      return false;
    }
    const std::size_t len = (static_cast<std::size_t>(input[pos]) << 24U) |
                            (static_cast<std::size_t>(input[pos + 1U]) << 16U) |
                            (static_cast<std::size_t>(input[pos + 2U]) << 8U) |
                            static_cast<std::size_t>(input[pos + 3U]);
    pos += 4U;
    if (len == 0U || len > input.size() - pos) {
      return false;
    }
    const std::span<const std::uint8_t> nalu = input.subspan(pos, len);
    if (extracted_ps != nullptr && is_parameter_set_nalu(codec, nalu)) {
      extracted_ps->emplace_back(nalu.begin(), nalu.end());
    }
    append_annexb_nalu(out, nalu);
    pos += len;
  }
  return !out.empty();
}

void extract_annexb_parameter_sets(std::span<const std::uint8_t> input, CodecKind codec,
                                   std::vector<std::vector<std::uint8_t>>& out) {
  std::size_t code_len = 0U;
  std::size_t pos = find_start_code(input, 0U, code_len);
  while (pos < input.size()) {
    const std::size_t nalu_start = pos + code_len;
    std::size_t next_code_len = 0U;
    const std::size_t next_pos = find_start_code(input, nalu_start, next_code_len);
    const std::size_t nalu_size = next_pos - nalu_start;
    if (nalu_size > 0U) {
      const std::span<const std::uint8_t> nalu = input.subspan(nalu_start, nalu_size);
      if (is_parameter_set_nalu(codec, nalu)) {
        out.emplace_back(nalu.begin(), nalu.end());
      }
    }
    pos = next_pos;
    code_len = next_code_len;
  }
}

std::size_t yuv420_compact_bytes(std::uint32_t width, std::uint32_t height) noexcept {
  const std::size_t y_bytes = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
  const std::size_t cw = static_cast<std::size_t>((width + 1U) / 2U);
  const std::size_t ch = static_cast<std::size_t>((height + 1U) / 2U);
  return y_bytes + cw * ch * 2U;
}

hal::ColorInfo parse_output_color(AMediaFormat* fmt, const hal::ColorInfo& fallback) noexcept {
  hal::ColorInfo color = fallback;
  if (fmt == nullptr) {
    if (color.bit_depth == hal::BitDepth::unknown) {
      color.bit_depth = hal::BitDepth::bit8;
    }
    return color;
  }
  std::int32_t std_val = 0;
  if (AMediaFormat_getInt32(fmt, "color-standard", &std_val)) {
    if (color.primaries == hal::ColorPrimaries::unspecified) {
      switch (std_val) {
        case kAndroidColorStandardBt709:
          color.primaries = hal::ColorPrimaries::bt709;
          break;
        case kAndroidColorStandardBt601Pal:
        case kAndroidColorStandardBt601Ntsc:
          color.primaries = hal::ColorPrimaries::bt601;
          break;
        case kAndroidColorStandardBt2020:
          color.primaries = hal::ColorPrimaries::bt2020;
          break;
        default:
          break;
      }
    }
    if (color.matrix == hal::MatrixCoefficients::unspecified) {
      switch (std_val) {
        case kAndroidColorStandardBt709:
          color.matrix = hal::MatrixCoefficients::bt709;
          break;
        case kAndroidColorStandardBt601Pal:
        case kAndroidColorStandardBt601Ntsc:
          color.matrix = hal::MatrixCoefficients::bt601;
          break;
        case kAndroidColorStandardBt2020:
          color.matrix = hal::MatrixCoefficients::bt2020_ncl;
          break;
        default:
          break;
      }
    }
  }
  std::int32_t tf_val = 0;
  if (color.transfer == hal::TransferFunction::unspecified &&
      AMediaFormat_getInt32(fmt, "color-transfer", &tf_val)) {
    switch (tf_val) {
      case kAndroidColorTransferLinear:
        color.transfer = hal::TransferFunction::linear;
        break;
      case kAndroidColorTransferSdrVideo:
        color.transfer = hal::TransferFunction::sdr;
        break;
      case kAndroidColorTransferSt2084:
        color.transfer = hal::TransferFunction::pq;
        break;
      case kAndroidColorTransferHlg:
        color.transfer = hal::TransferFunction::hlg;
        break;
      default:
        break;
    }
  }
  std::int32_t rng_val = 0;
  if (color.range == hal::ColorRange::unspecified &&
      AMediaFormat_getInt32(fmt, "color-range", &rng_val)) {
    if (rng_val == kAndroidColorRangeFull) {
      color.range = hal::ColorRange::full;
    } else if (rng_val == kAndroidColorRangeLimited) {
      color.range = hal::ColorRange::limited;
    }
  }
  if (color.bit_depth == hal::BitDepth::unknown) {
    color.bit_depth = hal::BitDepth::bit8;
  }
  return color;
}

}  // namespace

class MediaCodecVideoDecoder::Impl {
 public:
  explicit Impl(MediaCodecDecoderOptions options) : options_(options) {}
  ~Impl() { reset_session(); }

  hal::DecoderCapabilities capabilities() const noexcept {
    return hal::DecoderCapabilities{
        .codec = "*",
        .max_width = kMaxDimension,
        .max_height = kMaxDimension,
        .max_session_count = 8U,
        .supports_adaptive_resolution = false,
        .hardware_accelerated = true,
    };
  }

  bool supports_codec(std::string_view codec) const noexcept {
    const CodecKind kind = parse_codec(codec);
    const char* mime = mime_type_of(kind);
    if (mime == nullptr) {
      return false;
    }
    // 探测系统是否具备该 MIME 解码器（某些老设备无 AV1 解码器，预检直接返回 false 回落 FFmpeg 软解）。
    AMediaCodec* probe = AMediaCodec_createDecoderByType(mime);
    if (probe == nullptr) {
      return false;
    }
    static_cast<void>(AMediaCodec_delete(probe));
    return true;
  }

  core::Status configure(const hal::DecoderConfig& config) {
    const CodecKind kind = parse_codec(config.selected_capabilities.codec);
    if (kind == CodecKind::unknown) {
      return core::ErrorCode::unsupported_format;
    }
    if (config.has_alpha) {
      return core::ErrorCode::unsupported_format;
    }
    if (config.width == 0U || config.height == 0U || config.width > kMaxDimension ||
        config.height > kMaxDimension) {
      return core::ErrorCode::invalid_argument;
    }
    // 首版 MediaCodec 字节缓冲解码针对 8-bit 4:2:0；10-bit HDR 回落纯 LGPL FFmpeg 软解以保证精度。
    if (config.output_color.bit_depth == hal::BitDepth::bit10 ||
        config.output_color.bit_depth == hal::BitDepth::bit12) {
      return core::ErrorCode::unsupported_format;
    }

    reset_session();

    codec_kind_ = kind;
    configured_width_ = config.width;
    configured_height_ = config.height;
    output_color_ = config.output_color;

    if (!config.extradata.empty()) {
      preserved_extradata_.assign(config.extradata.begin(), config.extradata.end());
    }
    for (const auto& ps : config.parameter_sets) {
      const std::span<const std::uint8_t> clean = strip_start_code(ps);
      if (!clean.empty()) {
        preserved_parameter_sets_.emplace_back(clean.begin(), clean.end());
      }
    }
    if (preserved_parameter_sets_.empty() && !preserved_extradata_.empty()) {
      if (codec_kind_ == CodecKind::h264) {
        if (!parse_avcc_extradata(preserved_extradata_, preserved_parameter_sets_)) {
          extract_annexb_parameter_sets(preserved_extradata_, codec_kind_,
                                        preserved_parameter_sets_);
        }
      } else if (codec_kind_ == CodecKind::hevc) {
        if (!parse_hvcc_extradata(preserved_extradata_, preserved_parameter_sets_)) {
          extract_annexb_parameter_sets(preserved_extradata_, codec_kind_,
                                        preserved_parameter_sets_);
        }
      }
    }

    if (is_nalu_codec(codec_kind_)) {
      if (preserved_parameter_sets_.empty()) {
        if (options_.strict_parameter_sets) {
          reset_session();
          return core::ErrorCode::missing_parameter_sets;
        }
        // 允许延迟至首关键帧带内提取参数集后创建 AMediaCodec。
        configured_ = true;
        return {};
      }
    }

    const core::Status st = create_and_start_codec();
    if (!st.ok()) {
      reset_session();
      return st;
    }
    configured_ = true;
    return {};
  }

  core::Status submit(const hal::EncodedPacket& packet) {
    if (session_invalidated_.load(std::memory_order_acquire)) {
      teardown_broken_session();
      return core::ErrorCode::session_invalidated;
    }
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    if (packet.data.empty()) {
      return core::ErrorCode::invalid_argument;
    }

    std::span<const std::uint8_t> payload = packet.data;
    if (is_nalu_codec(codec_kind_)) {
      std::vector<std::vector<std::uint8_t>> inband_ps;
      if (packet.bitstream_format == hal::BitstreamFormat::avcc) {
        if (!avcc_to_annexb(packet.data, codec_kind_, scratch_annexb_,
                            codec_ == nullptr ? &inband_ps : nullptr)) {
          return core::ErrorCode::decode_failed;
        }
        payload = scratch_annexb_;
      } else if (codec_ == nullptr) {
        extract_annexb_parameter_sets(packet.data, codec_kind_, inband_ps);
      }

      if (codec_ == nullptr) {
        if (!inband_ps.empty()) {
          preserved_parameter_sets_ = std::move(inband_ps);
        }
        if (preserved_parameter_sets_.empty()) {
          return core::ErrorCode::missing_parameter_sets;
        }
        const core::Status init_st = create_and_start_codec();
        if (!init_st.ok()) {
          return init_st;
        }
      }
    } else if (codec_ == nullptr) {
      const core::Status init_st = create_and_start_codec();
      if (!init_st.ok()) {
        return init_st;
      }
    }

    const std::int64_t codec_pts_us =
        std::max<std::int64_t>(0LL, (packet.pts.count() / 1000LL) + kPtsBiasUs);

    // 尝试获取输入缓冲；每轮先非阻塞排空输出缓冲，防止硬件输出队列满导致输入永久超时。
    ssize_t input_idx = -1;
    for (int attempt = 0; attempt < kMaxInputRetries; ++attempt) {
      const core::Status drain_st = drain_outputs(/*timeout_us=*/0);
      if (!drain_st.ok()) {
        return drain_st;
      }
      input_idx = AMediaCodec_dequeueInputBuffer(codec_, kInputDequeueTimeoutUs);
      if (input_idx >= 0) {
        break;
      }
      if (input_idx != AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
        return fail_runtime_codec(static_cast<media_status_t>(input_idx));
      }
    }
    if (input_idx < 0) {
      return core::ErrorCode::no_slot;
    }

    std::size_t buf_size = 0U;
    std::uint8_t* dst =
        AMediaCodec_getInputBuffer(codec_, static_cast<std::size_t>(input_idx), &buf_size);
    if (dst == nullptr || buf_size < payload.size()) {
      return fail_runtime_codec(AMEDIA_ERROR_UNKNOWN);
    }
    std::memcpy(dst, payload.data(), payload.size());

    std::uint32_t flags = 0U;
    if (packet.is_key_frame) {
      flags |= AMEDIACODEC_BUFFER_FLAG_KEY_FRAME;
    }

    {
      std::lock_guard<std::mutex> lock(mutex_);
      in_flight_meta_.emplace(codec_pts_us,
                              InFlightMeta{packet.pts, packet.is_discard,
                                           std::chrono::steady_clock::now()});
    }

    const media_status_t q_st = AMediaCodec_queueInputBuffer(
        codec_, static_cast<std::size_t>(input_idx), 0, payload.size(),
        static_cast<std::uint64_t>(codec_pts_us), flags);
    if (q_st != AMEDIA_OK) {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (auto it = in_flight_meta_.find(codec_pts_us); it != in_flight_meta_.end()) {
          in_flight_meta_.erase(it);
        }
      }
      return fail_runtime_codec(q_st);
    }

    // 顺手非阻塞收割一轮输出，尽量缩短首帧延迟。
    return drain_outputs(/*timeout_us=*/0);
  }

  core::Status signal_end_of_stream() {
    if (session_invalidated_.load(std::memory_order_acquire)) {
      teardown_broken_session();
      return core::ErrorCode::session_invalidated;
    }
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    if (eos_signaled_) {
      return {};
    }
    eos_signaled_ = true;
    if (codec_ == nullptr) {
      output_eos_seen_ = true;
      return {};
    }
    for (int attempt = 0; attempt < kMaxInputRetries; ++attempt) {
      const core::Status drain_st = drain_outputs(/*timeout_us=*/0);
      if (!drain_st.ok()) {
        return drain_st;
      }
      const ssize_t idx = AMediaCodec_dequeueInputBuffer(codec_, kInputDequeueTimeoutUs);
      if (idx >= 0) {
        const media_status_t st = AMediaCodec_queueInputBuffer(
            codec_, static_cast<std::size_t>(idx), 0, 0, 0, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
        if (st != AMEDIA_OK) {
          return fail_runtime_codec(st);
        }
        return {};
      }
      if (idx != AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
        return fail_runtime_codec(static_cast<media_status_t>(idx));
      }
    }
    return {};
  }

  core::Expected<hal::DecodedFrame> retrieve_sync(const core::VideoToken& token) {
    if (session_invalidated_.load(std::memory_order_acquire)) {
      teardown_broken_session();
      return core::ErrorCode::session_invalidated;
    }
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    if (token.cancelled()) {
      return core::ErrorCode::cancelled;
    }

    if (codec_ != nullptr && !output_eos_seen_) {
      if (eos_signaled_) {
        for (int poll = 0; poll < kMaxEosDrainPolls && ready_frames_.empty() && !output_eos_seen_;
             ++poll) {
          if (token.cancelled()) {
            return core::ErrorCode::cancelled;
          }
          const core::Status st = drain_outputs(kEosDrainTimeoutUs);
          if (!st.ok()) {
            return st.error();
          }
        }
      } else {
        const core::Status st = drain_outputs(/*timeout_us=*/0);
        if (!st.ok()) {
          return st.error();
        }
      }
    }

    if (!ready_frames_.empty()) {
      hal::DecodedFrame frame = std::move(ready_frames_.front());
      ready_frames_.pop_front();
      latency_ns_.store(frame.decode_latency.count(), std::memory_order_release);
      return frame;
    }
    if (output_eos_seen_) {
      return core::ErrorCode::container_eof;
    }
    return core::ErrorCode::not_ready;
  }

  core::Status flush() {
    if (session_invalidated_.load(std::memory_order_acquire)) {
      teardown_broken_session();
      return core::ErrorCode::session_invalidated;
    }
    if (!configured_) {
      return {};
    }
    if (codec_ != nullptr) {
      const media_status_t st = AMediaCodec_flush(codec_);
      if (st != AMEDIA_OK) {
        return fail_runtime_codec(st);
      }
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      in_flight_meta_.clear();
    }
    ready_frames_.clear();
    eos_signaled_ = false;
    output_eos_seen_ = false;
    return {};
  }

  void set_discard_before_pts(std::optional<std::chrono::nanoseconds> min_pts) noexcept {
    discard_before_pts_ = min_pts;
  }

  std::chrono::nanoseconds latency() const noexcept {
    return std::chrono::nanoseconds{latency_ns_.load(std::memory_order_acquire)};
  }

  bool session_invalidated() const noexcept {
    return session_invalidated_.load(std::memory_order_acquire);
  }

 private:
  struct InFlightMeta {
    std::chrono::nanoseconds pts{0};
    bool is_discard = false;
    std::chrono::steady_clock::time_point submitted_at;
  };

  core::Status fail_runtime_codec(media_status_t st) noexcept {
    if (started_ && is_session_invalidated_status(st)) {
      session_invalidated_.store(true, std::memory_order_release);
      teardown_broken_session();
      return core::ErrorCode::session_invalidated;
    }
    if (started_) {
      // 启动后的硬件编解码异常统一按会话失效处理，触发 RealClipDecodeSession 1x 重建 + 软解兜底。
      session_invalidated_.store(true, std::memory_order_release);
      teardown_broken_session();
      return core::ErrorCode::session_invalidated;
    }
    return core::ErrorCode::decode_failed;
  }

  core::Status create_and_start_codec() {
    const char* mime = mime_type_of(codec_kind_);
    if (mime == nullptr) {
      return core::ErrorCode::unsupported_format;
    }
    AMediaCodec* codec = AMediaCodec_createDecoderByType(mime);
    if (codec == nullptr) {
      return core::ErrorCode::unsupported_format;
    }
    AMediaFormat* fmt = AMediaFormat_new();
    if (fmt == nullptr) {
      static_cast<void>(AMediaCodec_delete(codec));
      return core::ErrorCode::backend_creation_failed;
    }

    AMediaFormat_setString(fmt, "mime", mime);
    AMediaFormat_setInt32(fmt, "width", static_cast<std::int32_t>(configured_width_));
    AMediaFormat_setInt32(fmt, "height", static_cast<std::int32_t>(configured_height_));
    AMediaFormat_setInt32(fmt, "color-format", kColorFormatYuv420Flexible);

    if (codec_kind_ == CodecKind::h264) {
      std::vector<std::uint8_t> csd0;
      std::vector<std::uint8_t> csd1;
      for (const auto& ps : preserved_parameter_sets_) {
        if (ps.empty()) {
          continue;
        }
        const unsigned nalu_type = static_cast<unsigned>(ps[0]) & 0x1FU;
        if (nalu_type == 7U) {
          append_annexb_nalu(csd0, ps);
        } else if (nalu_type == 8U) {
          append_annexb_nalu(csd1, ps);
        }
      }
      if (!csd0.empty()) {
        AMediaFormat_setBuffer(fmt, "csd-0", csd0.data(), csd0.size());
      }
      if (!csd1.empty()) {
        AMediaFormat_setBuffer(fmt, "csd-1", csd1.data(), csd1.size());
      }
    } else if (codec_kind_ == CodecKind::hevc) {
      std::vector<std::uint8_t> csd0;
      for (const auto& ps : preserved_parameter_sets_) {
        append_annexb_nalu(csd0, ps);
      }
      if (!csd0.empty()) {
        AMediaFormat_setBuffer(fmt, "csd-0", csd0.data(), csd0.size());
      }
    } else if (!preserved_extradata_.empty()) {
      AMediaFormat_setBuffer(fmt, "csd-0", preserved_extradata_.data(),
                             preserved_extradata_.size());
    }

    const media_status_t cfg_st = AMediaCodec_configure(codec, fmt, nullptr, nullptr, 0U);
    static_cast<void>(AMediaFormat_delete(fmt));
    if (cfg_st != AMEDIA_OK) {
      static_cast<void>(AMediaCodec_delete(codec));
      return core::ErrorCode::unsupported_format;
    }

    const media_status_t start_st = AMediaCodec_start(codec);
    if (start_st != AMEDIA_OK) {
      static_cast<void>(AMediaCodec_delete(codec));
      return core::ErrorCode::unsupported_format;
    }

    codec_ = codec;
    started_ = true;
    refresh_output_format();
    return {};
  }

  void refresh_output_format() noexcept {
    if (codec_ == nullptr) {
      return;
    }
    AMediaFormat* fmt = AMediaCodec_getOutputFormat(codec_);
    if (fmt == nullptr) {
      return;
    }

    std::int32_t w = static_cast<std::int32_t>(configured_width_);
    std::int32_t h = static_cast<std::int32_t>(configured_height_);
    static_cast<void>(AMediaFormat_getInt32(fmt, "width", &w));
    static_cast<void>(AMediaFormat_getInt32(fmt, "height", &h));
    out_buf_width_ = w > 0 ? static_cast<std::uint32_t>(w) : configured_width_;
    out_buf_height_ = h > 0 ? static_cast<std::uint32_t>(h) : configured_height_;

    std::int32_t stride = static_cast<std::int32_t>(out_buf_width_);
    std::int32_t slice_h = static_cast<std::int32_t>(out_buf_height_);
    static_cast<void>(AMediaFormat_getInt32(fmt, "stride", &stride));
    static_cast<void>(AMediaFormat_getInt32(fmt, "slice-height", &slice_h));
    out_stride_ = stride > 0 ? std::max<std::uint32_t>(static_cast<std::uint32_t>(stride),
                                                       out_buf_width_)
                             : out_buf_width_;
    out_slice_height_ =
        slice_h > 0 ? std::max<std::uint32_t>(static_cast<std::uint32_t>(slice_h), out_buf_height_)
                    : out_buf_height_;

    std::int32_t crop_l = 0;
    std::int32_t crop_t = 0;
    std::int32_t crop_r = 0;
    std::int32_t crop_b = 0;
    if (AMediaFormat_getInt32(fmt, "crop-left", &crop_l) &&
        AMediaFormat_getInt32(fmt, "crop-top", &crop_t) &&
        AMediaFormat_getInt32(fmt, "crop-right", &crop_r) &&
        AMediaFormat_getInt32(fmt, "crop-bottom", &crop_b) && crop_l >= 0 && crop_t >= 0 &&
        crop_r >= crop_l && crop_b >= crop_t) {
      out_crop_x_ = static_cast<std::uint32_t>(crop_l);
      out_crop_y_ = static_cast<std::uint32_t>(crop_t);
      out_visible_width_ = static_cast<std::uint32_t>(crop_r - crop_l + 1);
      out_visible_height_ = static_cast<std::uint32_t>(crop_b - crop_t + 1);
    } else {
      out_crop_x_ = 0U;
      out_crop_y_ = 0U;
      out_visible_width_ = out_buf_width_;
      out_visible_height_ = out_buf_height_;
    }

    std::int32_t color_fmt = kColorFormatYuv420SemiPlanar;
    if (AMediaFormat_getInt32(fmt, "color-format", &color_fmt)) {
      out_color_format_ = color_fmt;
    }

    effective_color_ = parse_output_color(fmt, output_color_);
    static_cast<void>(AMediaFormat_delete(fmt));
  }

  core::Status drain_outputs(std::int64_t timeout_us) {
    if (codec_ == nullptr) {
      return {};
    }
    for (;;) {
      AMediaCodecBufferInfo info{};
      const ssize_t out_idx = AMediaCodec_dequeueOutputBuffer(codec_, &info, timeout_us);
      timeout_us = 0;  // 仅首轮等待，后续非阻塞收割全部就绪帧。
      if (out_idx == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
        return {};
      }
      if (out_idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
        refresh_output_format();
        continue;
      }
      if (out_idx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
        continue;
      }
      if (out_idx < 0) {
        return fail_runtime_codec(static_cast<media_status_t>(out_idx));
      }

      const bool eos_flag = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0U;
      std::size_t buf_size = 0U;
      const std::uint8_t* raw =
          AMediaCodec_getOutputBuffer(codec_, static_cast<std::size_t>(out_idx), &buf_size);

      core::Status copy_st{};
      if (raw != nullptr && info.size > 0 && info.offset >= 0 &&
          static_cast<std::size_t>(info.offset) + static_cast<std::size_t>(info.size) <= buf_size) {
        copy_st = consume_output_buffer(raw + info.offset, static_cast<std::size_t>(info.size),
                                        info.presentationTimeUs);
      }

      const media_status_t rel_st =
          AMediaCodec_releaseOutputBuffer(codec_, static_cast<std::size_t>(out_idx), false);
      if (rel_st != AMEDIA_OK) {
        return fail_runtime_codec(rel_st);
      }
      if (!copy_st.ok()) {
        return copy_st;
      }
      if (eos_flag) {
        output_eos_seen_ = true;
        return {};
      }
    }
  }

  core::Status consume_output_buffer(const std::uint8_t* src, std::size_t src_bytes,
                                     std::int64_t codec_pts_us) {
    std::chrono::nanoseconds pts{(codec_pts_us - kPtsBiasUs) * 1000LL};
    bool is_discard = false;
    std::chrono::nanoseconds decode_latency{0};
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (auto it = in_flight_meta_.find(codec_pts_us); it != in_flight_meta_.end()) {
        pts = it->second.pts;
        is_discard = it->second.is_discard;
        decode_latency = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - it->second.submitted_at);
        in_flight_meta_.erase(it);
      }
    }

    if (is_discard) {
      return {};
    }
    if (discard_before_pts_.has_value() && pts < *discard_before_pts_) {
      return {};
    }

    const std::uint32_t vis_w = out_visible_width_;
    const std::uint32_t vis_h = out_visible_height_;
    if (vis_w == 0U || vis_h == 0U) {
      return {};
    }

    const bool is_nv12 = (out_color_format_ == kColorFormatYuv420SemiPlanar ||
                          out_color_format_ == kColorFormatYuv420PackedSemiPlanar ||
                          out_color_format_ == kColorFormatQcomSemiPlanar32m);
    const bool is_i420 = (out_color_format_ == kColorFormatYuv420Planar);
    if (!is_nv12 && !is_i420) {
      return core::ErrorCode::unsupported_format;
    }

    const std::size_t compact_bytes = yuv420_compact_bytes(vis_w, vis_h);
    if (!pool_ || pool_width_ != vis_w || pool_height_ != vis_h) {
      pool_width_ = vis_w;
      pool_height_ = vis_h;
      pool_ = std::make_unique<core::FrameBufferPool>(core::byte_buffer_traits(compact_bytes),
                                                      kFramePoolRetained);
    }
    core::BufferHandle handle = pool_->acquire();
    if (!handle.valid()) {
      return core::ErrorCode::decode_failed;
    }

    auto* dst = static_cast<std::uint8_t*>(handle.data());
    const std::size_t stride = static_cast<std::size_t>(out_stride_);
    const std::size_t slice_h = static_cast<std::size_t>(out_slice_height_);
    const std::size_t crop_x = static_cast<std::size_t>(out_crop_x_);
    const std::size_t crop_y = static_cast<std::size_t>(out_crop_y_);
    const std::size_t cw = static_cast<std::size_t>((vis_w + 1U) / 2U);
    const std::size_t ch = static_cast<std::size_t>((vis_h + 1U) / 2U);

    // 校验 Y 平面边界
    if (crop_y + vis_h > slice_h || crop_x + vis_w > stride || stride * slice_h > src_bytes) {
      return core::ErrorCode::decode_failed;
    }

    for (std::uint32_t y = 0; y < vis_h; ++y) {
      std::memcpy(dst + static_cast<std::size_t>(y) * vis_w,
                  src + (crop_y + y) * stride + crop_x, vis_w);
    }

    if (is_nv12) {
      const std::size_t uv_offset = stride * slice_h;
      const std::size_t uv_row_bytes = cw * 2U;
      const std::size_t uv_crop_x = (crop_x / 2U) * 2U;
      const std::size_t uv_crop_y = crop_y / 2U;
      const std::size_t required_uv = uv_offset + (uv_crop_y + ch - 1U) * stride + uv_crop_x + uv_row_bytes;
      if (ch > 0U && required_uv > src_bytes) {
        return core::ErrorCode::decode_failed;
      }
      std::uint8_t* dst_uv = dst + static_cast<std::size_t>(vis_w) * vis_h;
      const std::uint8_t* src_uv = src + uv_offset;
      for (std::size_t cy = 0; cy < ch; ++cy) {
        std::memcpy(dst_uv + cy * uv_row_bytes,
                    src_uv + (uv_crop_y + cy) * stride + uv_crop_x, uv_row_bytes);
      }
    } else {
      const std::size_t c_stride = (stride + 1U) / 2U;
      const std::size_t c_slice_h = (slice_h + 1U) / 2U;
      const std::size_t u_offset = stride * slice_h;
      const std::size_t v_offset = u_offset + c_stride * c_slice_h;
      const std::size_t c_crop_x = crop_x / 2U;
      const std::size_t c_crop_y = crop_y / 2U;
      const std::size_t required_v = v_offset + (c_crop_y + ch - 1U) * c_stride + c_crop_x + cw;
      if (ch > 0U && required_v > src_bytes) {
        return core::ErrorCode::decode_failed;
      }
      std::uint8_t* dst_u = dst + static_cast<std::size_t>(vis_w) * vis_h;
      std::uint8_t* dst_v = dst_u + cw * ch;
      const std::uint8_t* src_u = src + u_offset;
      const std::uint8_t* src_v = src + v_offset;
      for (std::size_t cy = 0; cy < ch; ++cy) {
        std::memcpy(dst_u + cy * cw, src_u + (c_crop_y + cy) * c_stride + c_crop_x, cw);
        std::memcpy(dst_v + cy * cw, src_v + (c_crop_y + cy) * c_stride + c_crop_x, cw);
      }
    }

    hal::DecodedFrame decoded;
    decoded.frame = core::FrameRef(std::move(handle));
    decoded.pts = pts;
    decoded.decode_latency = decode_latency;
    decoded.completion_fence = 0U;
    decoded.color = effective_color_;
    decoded.width = vis_w;
    decoded.height = vis_h;
    decoded.pixel_format = is_nv12 ? hal::PixelFormat::nv12 : hal::PixelFormat::yuv420p;
    decoded.texture_kind = hal::TextureKind::cpu_buffer;
    ready_frames_.push_back(std::move(decoded));
    return {};
  }

  void teardown_broken_session() noexcept {
    if (codec_ != nullptr) {
      if (started_) {
        static_cast<void>(AMediaCodec_stop(codec_));
      }
      static_cast<void>(AMediaCodec_delete(codec_));
      codec_ = nullptr;
    }
    started_ = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      in_flight_meta_.clear();
    }
    ready_frames_.clear();
    eos_signaled_ = false;
    output_eos_seen_ = false;
  }

  void reset_session() noexcept {
    teardown_broken_session();
    session_invalidated_.store(false, std::memory_order_release);
    configured_ = false;
    codec_kind_ = CodecKind::unknown;
    configured_width_ = 0U;
    configured_height_ = 0U;
    out_buf_width_ = 0U;
    out_buf_height_ = 0U;
    out_stride_ = 0U;
    out_slice_height_ = 0U;
    out_crop_x_ = 0U;
    out_crop_y_ = 0U;
    out_visible_width_ = 0U;
    out_visible_height_ = 0U;
    out_color_format_ = kColorFormatYuv420SemiPlanar;
    preserved_parameter_sets_.clear();
    preserved_extradata_.clear();
    scratch_annexb_.clear();
    pool_.reset();
    pool_width_ = 0U;
    pool_height_ = 0U;
    discard_before_pts_.reset();
    latency_ns_.store(0, std::memory_order_release);
  }

  MediaCodecDecoderOptions options_;
  AMediaCodec* codec_ = nullptr;
  bool configured_ = false;
  bool started_ = false;
  bool eos_signaled_ = false;
  bool output_eos_seen_ = false;
  std::atomic<bool> session_invalidated_{false};

  CodecKind codec_kind_ = CodecKind::unknown;
  std::uint32_t configured_width_ = 0U;
  std::uint32_t configured_height_ = 0U;
  hal::ColorInfo output_color_{};
  hal::ColorInfo effective_color_{};

  std::uint32_t out_buf_width_ = 0U;
  std::uint32_t out_buf_height_ = 0U;
  std::uint32_t out_stride_ = 0U;
  std::uint32_t out_slice_height_ = 0U;
  std::uint32_t out_crop_x_ = 0U;
  std::uint32_t out_crop_y_ = 0U;
  std::uint32_t out_visible_width_ = 0U;
  std::uint32_t out_visible_height_ = 0U;
  std::int32_t out_color_format_ = kColorFormatYuv420SemiPlanar;

  std::vector<std::vector<std::uint8_t>> preserved_parameter_sets_;
  std::vector<std::uint8_t> preserved_extradata_;
  std::vector<std::uint8_t> scratch_annexb_;

  std::mutex mutex_;
  std::multimap<std::int64_t, InFlightMeta> in_flight_meta_;
  std::deque<hal::DecodedFrame> ready_frames_;
  std::optional<std::chrono::nanoseconds> discard_before_pts_;

  std::unique_ptr<core::FrameBufferPool> pool_;
  std::uint32_t pool_width_ = 0U;
  std::uint32_t pool_height_ = 0U;
  std::atomic<std::int64_t> latency_ns_{0};
};

MediaCodecVideoDecoder::MediaCodecVideoDecoder(MediaCodecDecoderOptions options)
    : impl_(std::make_unique<Impl>(options)) {}

MediaCodecVideoDecoder::~MediaCodecVideoDecoder() = default;

hal::DecoderCapabilities MediaCodecVideoDecoder::query_capabilities() const noexcept {
  return impl_->capabilities();
}

bool MediaCodecVideoDecoder::supports_codec(std::string_view codec) const noexcept {
  return impl_->supports_codec(codec);
}

core::Status MediaCodecVideoDecoder::configure(const hal::DecoderConfig& config) {
  return impl_->configure(config);
}

core::Status MediaCodecVideoDecoder::submit_packet(const hal::EncodedPacket& packet) {
  return impl_->submit(packet);
}

core::Task<core::Expected<hal::DecodedFrame>> MediaCodecVideoDecoder::retrieve(
    const core::VideoToken& token) {
  co_return impl_->retrieve_sync(token);
}

core::Status MediaCodecVideoDecoder::signal_end_of_stream() {
  return impl_->signal_end_of_stream();
}

core::Status MediaCodecVideoDecoder::flush() { return impl_->flush(); }

void MediaCodecVideoDecoder::set_discard_before_pts(
    std::optional<std::chrono::nanoseconds> min_pts) noexcept {
  impl_->set_discard_before_pts(min_pts);
}

std::chrono::nanoseconds MediaCodecVideoDecoder::latency() const noexcept {
  return impl_->latency();
}

bool MediaCodecVideoDecoder::session_invalidated() const noexcept {
  return impl_->session_invalidated();
}

}  // namespace yacut::platform::android
