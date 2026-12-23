// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/ohos/ohos_video_decoder.hpp"

#include <multimedia/player_framework/native_avbuffer.h>
#include <multimedia/player_framework/native_avcapability.h>
#include <multimedia/player_framework/native_avcodec_base.h>
#include <multimedia/player_framework/native_avcodec_videodecoder.h>
#include <multimedia/player_framework/native_averrors.h>
#include <multimedia/player_framework/native_avformat.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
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

namespace yacut::platform::ohos {
namespace {

constexpr std::uint32_t kMaxDimension = 8192U;
constexpr std::size_t kFramePoolRetained = 24U;
// 非负微秒偏置（约 1000s），避免负 PTS 预滚帧下溢并严格保持时间顺序。
constexpr std::int64_t kPtsBiasUs = 1'000'000'000LL;
constexpr auto kInputWaitTimeout = std::chrono::milliseconds(40);
constexpr auto kEosDrainWaitTimeout = std::chrono::milliseconds(10);
constexpr int kMaxEosDrainPolls = 100;

enum class CodecKind : std::uint8_t {
  unknown = 0,
  h264,
  hevc,
};

CodecKind parse_codec(std::string_view name) noexcept {
  if (name == "h264" || name == "avc" || name == "avc1") {
    return CodecKind::h264;
  }
  if (name == "hevc" || name == "h265" || name == "hvc1" || name == "hev1") {
    return CodecKind::hevc;
  }
  return CodecKind::unknown;
}

const char* mime_type_of(CodecKind kind) noexcept {
  switch (kind) {
    case CodecKind::h264:
      return OH_AVCODEC_MIMETYPE_VIDEO_AVC;
    case CodecKind::hevc:
      return OH_AVCODEC_MIMETYPE_VIDEO_HEVC;
    case CodecKind::unknown:
      return nullptr;
  }
  return nullptr;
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
    ++pos;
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

std::size_t yuv420_compact_bytes(std::uint32_t width, std::uint32_t height,
                                 std::size_t bytes_per_sample) noexcept {
  const std::size_t y_samples = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
  const std::size_t cw = static_cast<std::size_t>((width + 1U) / 2U);
  const std::size_t ch = static_cast<std::size_t>((height + 1U) / 2U);
  return (y_samples + cw * ch * 2U) * bytes_per_sample;
}

hal::ColorInfo parse_output_color(OH_AVFormat* fmt, const hal::ColorInfo& fallback,
                                  bool is_10bit) noexcept {
  hal::ColorInfo color = fallback;
  if (fmt != nullptr) {
    std::int32_t val = 0;
    if (color.primaries == hal::ColorPrimaries::unspecified &&
        OH_AVFormat_GetIntValue(fmt, OH_MD_KEY_COLOR_PRIMARIES, &val)) {
      if (val == COLOR_PRIMARY_BT709) {
        color.primaries = hal::ColorPrimaries::bt709;
      } else if (val == COLOR_PRIMARY_BT601_625 || val == COLOR_PRIMARY_BT601_525) {
        color.primaries = hal::ColorPrimaries::bt601;
      } else if (val == COLOR_PRIMARY_BT2020) {
        color.primaries = hal::ColorPrimaries::bt2020;
      } else if (val == COLOR_PRIMARY_P3D65) {
        color.primaries = hal::ColorPrimaries::display_p3;
      }
    }
    if (color.transfer == hal::TransferFunction::unspecified &&
        OH_AVFormat_GetIntValue(fmt, OH_MD_KEY_TRANSFER_CHARACTERISTICS, &val)) {
      if (val == TRANSFER_CHARACTERISTIC_LINEAR) {
        color.transfer = hal::TransferFunction::linear;
      } else if (val == TRANSFER_CHARACTERISTIC_PQ) {
        color.transfer = hal::TransferFunction::pq;
      } else if (val == TRANSFER_CHARACTERISTIC_HLG) {
        color.transfer = hal::TransferFunction::hlg;
      } else if (val == TRANSFER_CHARACTERISTIC_BT709 || val == TRANSFER_CHARACTERISTIC_SRGB) {
        color.transfer = hal::TransferFunction::sdr;
      }
    }
    if (color.matrix == hal::MatrixCoefficients::unspecified &&
        OH_AVFormat_GetIntValue(fmt, OH_MD_KEY_MATRIX_COEFFICIENTS, &val)) {
      if (val == MATRIX_COEFFICIENT_BT709) {
        color.matrix = hal::MatrixCoefficients::bt709;
      } else if (val == MATRIX_COEFFICIENT_BT601_625 || val == MATRIX_COEFFICIENT_BT601_525) {
        color.matrix = hal::MatrixCoefficients::bt601;
      } else if (val == MATRIX_COEFFICIENT_BT2020_NCL) {
        color.matrix = hal::MatrixCoefficients::bt2020_ncl;
      }
    }
    if (color.range == hal::ColorRange::unspecified &&
        OH_AVFormat_GetIntValue(fmt, OH_MD_KEY_RANGE_FLAG, &val)) {
      color.range = (val != 0) ? hal::ColorRange::full : hal::ColorRange::limited;
    }
  }
  if (color.bit_depth == hal::BitDepth::unknown) {
    color.bit_depth = is_10bit ? hal::BitDepth::bit10 : hal::BitDepth::bit8;
  }
  return color;
}

}  // namespace

class OhosVideoDecoder::Impl {
 public:
  explicit Impl(OhosVideoDecoderOptions options) : options_(options) {}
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
    OH_AVCapability* cap = OH_AVCodec_GetCapabilityByCategory(mime, /*isEncoder=*/false, HARDWARE);
    if (cap == nullptr) {
      cap = OH_AVCodec_GetCapability(mime, /*isEncoder=*/false);
    }
    return cap != nullptr;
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
    // H.264 10-bit 或 12-bit 回落纯 LGPL FFmpeg 软解；HEVC 支持 8-bit 及 10-bit。
    if (config.output_color.bit_depth == hal::BitDepth::bit12 ||
        (kind == CodecKind::h264 && config.output_color.bit_depth == hal::BitDepth::bit10)) {
      return core::ErrorCode::unsupported_format;
    }

    reset_session();

    codec_kind_ = kind;
    configured_width_ = config.width;
    configured_height_ = config.height;
    output_color_ = config.output_color;
    is_10bit_ = (kind == CodecKind::hevc && config.output_color.bit_depth == hal::BitDepth::bit10);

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

    if (preserved_parameter_sets_.empty()) {
      if (options_.strict_parameter_sets) {
        reset_session();
        return core::ErrorCode::missing_parameter_sets;
      }
      // 允许延迟至首关键帧带内提取参数集后创建 OH_AVCodec。
      configured_ = true;
      return {};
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

    if (need_send_csd_ && !preserved_parameter_sets_.empty()) {
      const core::Status csd_st = push_codec_config_buffer();
      if (!csd_st.ok()) {
        return csd_st;
      }
      need_send_csd_ = false;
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

    if (slot.buffer == nullptr) {
      return fail_runtime_codec();
    }
    std::uint8_t* dst = OH_AVBuffer_GetAddr(slot.buffer);
    const std::int32_t cap = OH_AVBuffer_GetCapacity(slot.buffer);
    if (dst == nullptr || cap <= 0 || static_cast<std::size_t>(cap) < payload.size()) {
      return fail_runtime_codec();
    }
    std::memcpy(dst, payload.data(), payload.size());

    const std::int64_t codec_pts_us =
        std::max<std::int64_t>(0LL, (packet.pts.count() / 1000LL) + kPtsBiasUs);

    OH_AVCodecBufferAttr attr{};
    attr.pts = codec_pts_us;
    attr.size = static_cast<std::int32_t>(payload.size());
    attr.offset = 0;
    attr.flags = packet.is_key_frame ? AVCODEC_BUFFER_FLAGS_SYNC_FRAME : AVCODEC_BUFFER_FLAGS_NONE;
    if (OH_AVBuffer_SetBufferAttr(slot.buffer, &attr) != AV_ERR_OK) {
      return fail_runtime_codec();
    }

    {
      std::lock_guard<std::mutex> lock(mutex_);
      in_flight_meta_.emplace(codec_pts_us,
                              InFlightMeta{packet.pts, packet.is_discard,
                                           std::chrono::steady_clock::now()});
    }

    if (OH_VideoDecoder_PushInputBuffer(codec_, slot.index) != AV_ERR_OK) {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (auto it = in_flight_meta_.find(codec_pts_us); it != in_flight_meta_.end()) {
          in_flight_meta_.erase(it);
        }
      }
      return fail_runtime_codec();
    }
    return {};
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
      std::lock_guard<std::mutex> lock(mutex_);
      output_eos_seen_ = true;
      return {};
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
        return {};
      }
      slot = free_inputs_.front();
      free_inputs_.pop_front();
    }

    if (slot.buffer == nullptr) {
      return fail_runtime_codec();
    }
    OH_AVCodecBufferAttr attr{};
    attr.pts = 0;
    attr.size = 0;
    attr.offset = 0;
    attr.flags = AVCODEC_BUFFER_FLAGS_EOS;
    if (OH_AVBuffer_SetBufferAttr(slot.buffer, &attr) != AV_ERR_OK ||
        OH_VideoDecoder_PushInputBuffer(codec_, slot.index) != AV_ERR_OK) {
      return fail_runtime_codec();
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

    std::unique_lock<std::mutex> lock(mutex_);
    if (eos_signaled_ && ready_frames_.empty() && !output_eos_seen_) {
      for (int poll = 0; poll < kMaxEosDrainPolls && ready_frames_.empty() && !output_eos_seen_;
           ++poll) {
        if (token.cancelled()) {
          return core::ErrorCode::cancelled;
        }
        cv_.wait_for(lock, kEosDrainWaitTimeout, [this] {
          return !ready_frames_.empty() || output_eos_seen_ ||
                 session_invalidated_.load(std::memory_order_acquire);
        });
        if (session_invalidated_.load(std::memory_order_acquire)) {
          lock.unlock();
          teardown_broken_session();
          return core::ErrorCode::session_invalidated;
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
      if (OH_VideoDecoder_Flush(codec_) != AV_ERR_OK) {
        return fail_runtime_codec();
      }
      {
        std::lock_guard<std::mutex> lock(mutex_);
        free_inputs_.clear();
        in_flight_meta_.clear();
        ready_frames_.clear();
        output_eos_seen_ = false;
      }
      if (OH_VideoDecoder_Start(codec_) != AV_ERR_OK) {
        return fail_runtime_codec();
      }
      need_send_csd_ = !preserved_parameter_sets_.empty();
    } else {
      std::lock_guard<std::mutex> lock(mutex_);
      in_flight_meta_.clear();
      ready_frames_.clear();
      output_eos_seen_ = false;
    }
    eos_signaled_ = false;
    return {};
  }

  void set_discard_before_pts(std::optional<std::chrono::nanoseconds> min_pts) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    discard_before_pts_ = min_pts;
  }

  std::chrono::nanoseconds latency() const noexcept {
    return std::chrono::nanoseconds{latency_ns_.load(std::memory_order_acquire)};
  }

  bool session_invalidated() const noexcept {
    return session_invalidated_.load(std::memory_order_acquire);
  }

 private:
  struct InputSlot {
    std::uint32_t index = 0;
    OH_AVBuffer* buffer = nullptr;
  };

  struct InFlightMeta {
    std::chrono::nanoseconds pts{0};
    bool is_discard = false;
    std::chrono::steady_clock::time_point submitted_at;
  };

  core::Status fail_runtime_codec() noexcept {
    if (started_) {
      session_invalidated_.store(true, std::memory_order_release);
      teardown_broken_session();
      return core::ErrorCode::session_invalidated;
    }
    return core::ErrorCode::decode_failed;
  }

  core::Status push_codec_config_buffer() {
    std::vector<std::uint8_t> csd;
    for (const auto& ps : preserved_parameter_sets_) {
      append_annexb_nalu(csd, ps);
    }
    if (csd.empty()) {
      return {};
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

    if (slot.buffer == nullptr) {
      return fail_runtime_codec();
    }
    std::uint8_t* dst = OH_AVBuffer_GetAddr(slot.buffer);
    const std::int32_t cap = OH_AVBuffer_GetCapacity(slot.buffer);
    if (dst == nullptr || cap <= 0 || static_cast<std::size_t>(cap) < csd.size()) {
      return fail_runtime_codec();
    }
    std::memcpy(dst, csd.data(), csd.size());

    OH_AVCodecBufferAttr attr{};
    attr.pts = 0;
    attr.size = static_cast<std::int32_t>(csd.size());
    attr.offset = 0;
    attr.flags = AVCODEC_BUFFER_FLAGS_CODEC_DATA;
    if (OH_AVBuffer_SetBufferAttr(slot.buffer, &attr) != AV_ERR_OK ||
        OH_VideoDecoder_PushInputBuffer(codec_, slot.index) != AV_ERR_OK) {
      return fail_runtime_codec();
    }
    return {};
  }

  core::Status create_and_start_codec() {
    const char* mime = mime_type_of(codec_kind_);
    if (mime == nullptr) {
      return core::ErrorCode::unsupported_format;
    }

    OH_AVCodec* codec = OH_VideoDecoder_CreateByMime(mime);
    if (codec == nullptr) {
      return core::ErrorCode::unsupported_format;
    }

    OH_AVCodecCallback cb{};
    cb.onError = &Impl::on_error_cb;
    cb.onStreamChanged = &Impl::on_stream_changed_cb;
    cb.onNeedInputBuffer = &Impl::on_need_input_cb;
    cb.onNewOutputBuffer = &Impl::on_new_output_cb;
    if (OH_VideoDecoder_RegisterCallback(codec, cb, this) != AV_ERR_OK) {
      static_cast<void>(OH_VideoDecoder_Destroy(codec));
      return core::ErrorCode::backend_creation_failed;
    }

    OH_AVFormat* fmt = OH_AVFormat_Create();
    if (fmt == nullptr) {
      static_cast<void>(OH_VideoDecoder_Destroy(codec));
      return core::ErrorCode::backend_creation_failed;
    }

    OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_WIDTH, static_cast<std::int32_t>(configured_width_));
    OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_HEIGHT, static_cast<std::int32_t>(configured_height_));
    OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_PIXEL_FORMAT,
                            static_cast<std::int32_t>(AV_PIXEL_FORMAT_NV12));

    const OH_AVErrCode cfg_st = OH_VideoDecoder_Configure(codec, fmt);
    OH_AVFormat_Destroy(fmt);
    if (cfg_st != AV_ERR_OK) {
      static_cast<void>(OH_VideoDecoder_Destroy(codec));
      return core::ErrorCode::unsupported_format;
    }

    if (OH_VideoDecoder_Prepare(codec) != AV_ERR_OK || OH_VideoDecoder_Start(codec) != AV_ERR_OK) {
      static_cast<void>(OH_VideoDecoder_Destroy(codec));
      return core::ErrorCode::unsupported_format;
    }

    codec_ = codec;
    started_ = true;
    need_send_csd_ = !preserved_parameter_sets_.empty();

    OH_AVFormat* out_fmt = OH_VideoDecoder_GetOutputDescription(codec_);
    if (out_fmt != nullptr) {
      update_output_format_from_avformat(out_fmt);
      OH_AVFormat_Destroy(out_fmt);
    } else {
      std::lock_guard<std::mutex> lock(mutex_);
      out_buf_width_ = configured_width_;
      out_buf_height_ = configured_height_;
      out_stride_ = configured_width_;
      out_slice_height_ = configured_height_;
      out_visible_width_ = configured_width_;
      out_visible_height_ = configured_height_;
      out_pixel_format_ = AV_PIXEL_FORMAT_NV12;
      effective_color_ = parse_output_color(nullptr, output_color_, is_10bit_);
    }
    return {};
  }

  void update_output_format_from_avformat(OH_AVFormat* fmt) noexcept {
    if (fmt == nullptr) {
      return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    std::int32_t w = static_cast<std::int32_t>(configured_width_);
    std::int32_t h = static_cast<std::int32_t>(configured_height_);
    static_cast<void>(OH_AVFormat_GetIntValue(fmt, OH_MD_KEY_WIDTH, &w));
    static_cast<void>(OH_AVFormat_GetIntValue(fmt, OH_MD_KEY_HEIGHT, &h));
    out_buf_width_ = w > 0 ? static_cast<std::uint32_t>(w) : configured_width_;
    out_buf_height_ = h > 0 ? static_cast<std::uint32_t>(h) : configured_height_;

    std::int32_t stride = static_cast<std::int32_t>(out_buf_width_);
    std::int32_t slice_h = static_cast<std::int32_t>(out_buf_height_);
    static_cast<void>(OH_AVFormat_GetIntValue(fmt, OH_MD_KEY_VIDEO_STRIDE, &stride));
    static_cast<void>(OH_AVFormat_GetIntValue(fmt, OH_MD_KEY_VIDEO_SLICE_HEIGHT, &slice_h));
    out_stride_ = stride > 0 ? std::max<std::uint32_t>(static_cast<std::uint32_t>(stride),
                                                       out_buf_width_)
                             : out_buf_width_;
    out_slice_height_ =
        slice_h > 0 ? std::max<std::uint32_t>(static_cast<std::uint32_t>(slice_h), out_buf_height_)
                    : out_buf_height_;

    std::int32_t pic_w = static_cast<std::int32_t>(out_buf_width_);
    std::int32_t pic_h = static_cast<std::int32_t>(out_buf_height_);
    static_cast<void>(OH_AVFormat_GetIntValue(fmt, OH_MD_KEY_VIDEO_PIC_WIDTH, &pic_w));
    static_cast<void>(OH_AVFormat_GetIntValue(fmt, OH_MD_KEY_VIDEO_PIC_HEIGHT, &pic_h));
    out_visible_width_ = pic_w > 0 ? static_cast<std::uint32_t>(pic_w) : out_buf_width_;
    out_visible_height_ = pic_h > 0 ? static_cast<std::uint32_t>(pic_h) : out_buf_height_;

    std::int32_t pix_fmt = static_cast<std::int32_t>(AV_PIXEL_FORMAT_NV12);
    if (OH_AVFormat_GetIntValue(fmt, OH_MD_KEY_PIXEL_FORMAT, &pix_fmt)) {
      out_pixel_format_ = pix_fmt;
    }

    effective_color_ = parse_output_color(fmt, output_color_, is_10bit_);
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
      static_cast<void>(OH_VideoDecoder_FreeOutputBuffer(codec, index));
      return;
    }

    OH_AVCodecBufferAttr attr{};
    if (OH_AVBuffer_GetBufferAttr(buffer, &attr) != AV_ERR_OK) {
      static_cast<void>(OH_VideoDecoder_FreeOutputBuffer(codec, index));
      return;
    }

    const bool eos_flag = (attr.flags & AVCODEC_BUFFER_FLAGS_EOS) != 0U;
    const std::uint8_t* raw = OH_AVBuffer_GetAddr(buffer);
    const std::int32_t cap = OH_AVBuffer_GetCapacity(buffer);

    if (raw != nullptr && attr.size > 0 && attr.offset >= 0 &&
        attr.offset + attr.size <= cap) {
      consume_output_buffer(raw + attr.offset, static_cast<std::size_t>(attr.size), attr.pts);
    }

    static_cast<void>(OH_VideoDecoder_FreeOutputBuffer(codec, index));

    if (eos_flag) {
      std::lock_guard<std::mutex> lock(mutex_);
      output_eos_seen_ = true;
    }
    cv_.notify_all();
  }

  void consume_output_buffer(const std::uint8_t* src, std::size_t src_bytes,
                             std::int64_t codec_pts_us) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::chrono::nanoseconds pts{(codec_pts_us - kPtsBiasUs) * 1000LL};
    bool is_discard = false;
    std::chrono::nanoseconds decode_latency{0};
    if (auto it = in_flight_meta_.find(codec_pts_us); it != in_flight_meta_.end()) {
      pts = it->second.pts;
      is_discard = it->second.is_discard;
      decode_latency = std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now() - it->second.submitted_at);
      in_flight_meta_.erase(it);
    }

    if (is_discard) {
      return;
    }
    if (discard_before_pts_.has_value() && pts < *discard_before_pts_) {
      return;
    }

    const std::uint32_t vis_w = out_visible_width_;
    const std::uint32_t vis_h = out_visible_height_;
    if (vis_w == 0U || vis_h == 0U) {
      return;
    }

    const bool is_nv12 = (out_pixel_format_ == static_cast<std::int32_t>(AV_PIXEL_FORMAT_NV12));
    const bool is_i420 = (out_pixel_format_ == static_cast<std::int32_t>(AV_PIXEL_FORMAT_YUVI420));
    if (!is_nv12 && !is_i420) {
      return;
    }

    const std::size_t stride = static_cast<std::size_t>(out_stride_);
    const std::size_t slice_h = static_cast<std::size_t>(out_slice_height_);
    const std::size_t cw = static_cast<std::size_t>((vis_w + 1U) / 2U);
    const std::size_t ch = static_cast<std::size_t>((vis_h + 1U) / 2U);

    // 若 10-bit 硬件输出双字节半平面（P010：stride >= vis_w * 2 且 src_bytes >= stride * slice_h * 3 / 2），
    // 直接按 P010 紧凑打包；否则按 8-bit NV12 / I420 打包。
    const bool is_p010 =
        is_10bit_ && is_nv12 && stride >= static_cast<std::size_t>(vis_w) * 2U &&
        src_bytes >= stride * slice_h + stride * ((slice_h + 1U) / 2U);
    const std::size_t bps = is_p010 ? 2U : 1U;
    const std::size_t compact_bytes = yuv420_compact_bytes(vis_w, vis_h, bps);

    if (!pool_ || pool_width_ != vis_w || pool_height_ != vis_h || pool_bytes_ != compact_bytes) {
      pool_width_ = vis_w;
      pool_height_ = vis_h;
      pool_bytes_ = compact_bytes;
      pool_ = std::make_unique<core::FrameBufferPool>(core::byte_buffer_traits(compact_bytes),
                                                      kFramePoolRetained);
    }
    core::BufferHandle handle = pool_->acquire();
    if (!handle.valid()) {
      return;
    }

    auto* dst = static_cast<std::uint8_t*>(handle.data());
    const std::size_t y_row_bytes = static_cast<std::size_t>(vis_w) * bps;
    if (vis_h > slice_h || y_row_bytes > stride || stride * slice_h > src_bytes) {
      return;
    }

    for (std::uint32_t y = 0; y < vis_h; ++y) {
      std::memcpy(dst + static_cast<std::size_t>(y) * y_row_bytes, src + y * stride, y_row_bytes);
    }

    if (is_nv12) {
      const std::size_t uv_offset = stride * slice_h;
      const std::size_t uv_row_bytes = cw * 2U * bps;
      if (ch > 0U && uv_offset + (ch - 1U) * stride + uv_row_bytes > src_bytes) {
        return;
      }
      std::uint8_t* dst_uv = dst + static_cast<std::size_t>(vis_h) * y_row_bytes;
      const std::uint8_t* src_uv = src + uv_offset;
      for (std::size_t cy = 0; cy < ch; ++cy) {
        std::memcpy(dst_uv + cy * uv_row_bytes, src_uv + cy * stride, uv_row_bytes);
      }
    } else {
      const std::size_t c_stride = (stride + 1U) / 2U;
      const std::size_t c_slice_h = (slice_h + 1U) / 2U;
      const std::size_t u_offset = stride * slice_h;
      const std::size_t v_offset = u_offset + c_stride * c_slice_h;
      if (ch > 0U && v_offset + (ch - 1U) * c_stride + cw > src_bytes) {
        return;
      }
      std::uint8_t* dst_u = dst + static_cast<std::size_t>(vis_h) * y_row_bytes;
      std::uint8_t* dst_v = dst_u + cw * ch;
      const std::uint8_t* src_u = src + u_offset;
      const std::uint8_t* src_v = src + v_offset;
      for (std::size_t cy = 0; cy < ch; ++cy) {
        std::memcpy(dst_u + cy * cw, src_u + cy * c_stride, cw);
        std::memcpy(dst_v + cy * cw, src_v + cy * c_stride, cw);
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
    if (is_p010) {
      decoded.pixel_format = hal::PixelFormat::p010;
    } else {
      decoded.pixel_format = is_nv12 ? hal::PixelFormat::nv12 : hal::PixelFormat::yuv420p;
    }
    decoded.texture_kind = hal::TextureKind::cpu_buffer;
    ready_frames_.push_back(std::move(decoded));
  }

  void teardown_broken_session() noexcept {
    if (codec_ != nullptr) {
      if (started_) {
        static_cast<void>(OH_VideoDecoder_Stop(codec_));
      }
      static_cast<void>(OH_VideoDecoder_Destroy(codec_));
      codec_ = nullptr;
    }
    started_ = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      free_inputs_.clear();
      in_flight_meta_.clear();
      ready_frames_.clear();
      output_eos_seen_ = false;
    }
    eos_signaled_ = false;
    need_send_csd_ = false;
  }

  void reset_session() noexcept {
    teardown_broken_session();
    session_invalidated_.store(false, std::memory_order_release);
    configured_ = false;
    codec_kind_ = CodecKind::unknown;
    configured_width_ = 0U;
    configured_height_ = 0U;
    is_10bit_ = false;
    out_buf_width_ = 0U;
    out_buf_height_ = 0U;
    out_stride_ = 0U;
    out_slice_height_ = 0U;
    out_visible_width_ = 0U;
    out_visible_height_ = 0U;
    out_pixel_format_ = static_cast<std::int32_t>(AV_PIXEL_FORMAT_NV12);
    preserved_parameter_sets_.clear();
    preserved_extradata_.clear();
    scratch_annexb_.clear();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      pool_.reset();
      pool_width_ = 0U;
      pool_height_ = 0U;
      pool_bytes_ = 0U;
      discard_before_pts_.reset();
    }
    latency_ns_.store(0, std::memory_order_release);
  }

  static void on_error_cb(OH_AVCodec* /*codec*/, std::int32_t error_code,
                          void* user_data) noexcept {
    if (auto* self = static_cast<Impl*>(user_data); self != nullptr) {
      self->on_error(error_code);
    }
  }

  static void on_stream_changed_cb(OH_AVCodec* /*codec*/, OH_AVFormat* format,
                                   void* user_data) noexcept {
    if (auto* self = static_cast<Impl*>(user_data); self != nullptr) {
      self->update_output_format_from_avformat(format);
    }
  }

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

  OhosVideoDecoderOptions options_;
  OH_AVCodec* codec_ = nullptr;
  bool configured_ = false;
  bool started_ = false;
  bool eos_signaled_ = false;
  bool need_send_csd_ = false;
  bool is_10bit_ = false;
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
  std::uint32_t out_visible_width_ = 0U;
  std::uint32_t out_visible_height_ = 0U;
  std::int32_t out_pixel_format_ = static_cast<std::int32_t>(AV_PIXEL_FORMAT_NV12);

  std::vector<std::vector<std::uint8_t>> preserved_parameter_sets_;
  std::vector<std::uint8_t> preserved_extradata_;
  std::vector<std::uint8_t> scratch_annexb_;

  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<InputSlot> free_inputs_;
  std::multimap<std::int64_t, InFlightMeta> in_flight_meta_;
  std::deque<hal::DecodedFrame> ready_frames_;
  bool output_eos_seen_ = false;
  std::optional<std::chrono::nanoseconds> discard_before_pts_;

  std::unique_ptr<core::FrameBufferPool> pool_;
  std::uint32_t pool_width_ = 0U;
  std::uint32_t pool_height_ = 0U;
  std::size_t pool_bytes_ = 0U;
  std::atomic<std::int64_t> latency_ns_{0};
};

OhosVideoDecoder::OhosVideoDecoder(OhosVideoDecoderOptions options)
    : impl_(std::make_unique<Impl>(options)) {}

OhosVideoDecoder::~OhosVideoDecoder() = default;

hal::DecoderCapabilities OhosVideoDecoder::query_capabilities() const noexcept {
  return impl_->capabilities();
}

bool OhosVideoDecoder::supports_codec(std::string_view codec) const noexcept {
  return impl_->supports_codec(codec);
}

core::Status OhosVideoDecoder::configure(const hal::DecoderConfig& config) {
  return impl_->configure(config);
}

core::Status OhosVideoDecoder::submit_packet(const hal::EncodedPacket& packet) {
  return impl_->submit(packet);
}

core::Task<core::Expected<hal::DecodedFrame>> OhosVideoDecoder::retrieve(
    const core::VideoToken& token) {
  co_return impl_->retrieve_sync(token);
}

core::Status OhosVideoDecoder::signal_end_of_stream() { return impl_->signal_end_of_stream(); }

core::Status OhosVideoDecoder::flush() { return impl_->flush(); }

void OhosVideoDecoder::set_discard_before_pts(
    std::optional<std::chrono::nanoseconds> min_pts) noexcept {
  impl_->set_discard_before_pts(min_pts);
}

std::chrono::nanoseconds OhosVideoDecoder::latency() const noexcept { return impl_->latency(); }

bool OhosVideoDecoder::session_invalidated() const noexcept { return impl_->session_invalidated(); }

}  // namespace yacut::platform::ohos
