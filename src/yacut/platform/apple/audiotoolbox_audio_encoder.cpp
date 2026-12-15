// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/apple/audiotoolbox_audio_encoder.hpp"

#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudioTypes.h>
#include <CoreFoundation/CoreFoundation.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include "yacut/platform/apple/apple_audio_layout.hpp"

namespace yacut::platform::apple {
namespace {

// 自定义非零状态码（对应 'ndat'，避免触发 -Wmultichar）：
// 告知 AudioConverterFillComplexBuffer 当前无更多输入样本，但未到 flush 结尾。
constexpr OSStatus kNoMoreDataErr = static_cast<OSStatus>(0x6E646174);
constexpr std::uint32_t kMaxSupportedChannels = 32;
constexpr std::size_t kMaxFlushIterations = 64;

std::chrono::nanoseconds ticks_to_ns(std::int64_t ticks, std::uint32_t sample_rate) noexcept {
  if (ticks == 0 || sample_rate == 0) {
    return std::chrono::nanoseconds{0};
  }
  const std::int64_t sr = static_cast<std::int64_t>(sample_rate);
  const std::int64_t sec = ticks / sr;
  const std::int64_t rem = ticks % sr;
  return std::chrono::nanoseconds{sec * 1'000'000'000LL + (rem * 1'000'000'000LL) / sr};
}

std::size_t default_frame_samples_for_codec(hal::AudioCodec codec) noexcept {
  switch (codec) {
    case hal::AudioCodec::aac:
      return 1024;
    case hal::AudioCodec::flac:
    case hal::AudioCodec::alac:
      return 4096;
    case hal::AudioCodec::opus:
      return 960;
    default:
      return 1024;
  }
}

// 为 AAC 编码器提供最后一层 MPEG/AAC 原生声道标签回落，兼容较老 macOS/iOS 版本的 5.1/7.1 校验。
bool make_aac_native_channel_layout(std::uint32_t channels, AudioChannelLayout& out_acl) noexcept {
  out_acl = AudioChannelLayout{};
  switch (channels) {
    case 1:
      out_acl.mChannelLayoutTag = kAudioChannelLayoutTag_Mono;
      return true;
    case 2:
      out_acl.mChannelLayoutTag = kAudioChannelLayoutTag_Stereo;
      return true;
    case 3:
      out_acl.mChannelLayoutTag = kAudioChannelLayoutTag_MPEG_3_0_B;
      return true;
    case 4:
      out_acl.mChannelLayoutTag = kAudioChannelLayoutTag_MPEG_4_0_B;
      return true;
    case 5:
      out_acl.mChannelLayoutTag = kAudioChannelLayoutTag_MPEG_5_0_D;
      return true;
    case 6:
      out_acl.mChannelLayoutTag = kAudioChannelLayoutTag_MPEG_5_1_D;
      return true;
    case 8:
      out_acl.mChannelLayoutTag = kAudioChannelLayoutTag_MPEG_7_1_C;
      return true;
    default:
      return false;
  }
}

UInt32 select_applicable_bitrate(AudioConverterRef converter, std::uint32_t requested) {
  UInt32 prop_size = 0;
  if (AudioConverterGetPropertyInfo(converter, kAudioConverterApplicableEncodeBitRates, &prop_size,
                                    nullptr) != noErr ||
      prop_size < sizeof(AudioValueRange)) {
    return static_cast<UInt32>(requested);
  }
  const std::size_t count = static_cast<std::size_t>(prop_size) / sizeof(AudioValueRange);
  std::vector<AudioValueRange> ranges(count);
  UInt32 actual_size = static_cast<UInt32>(count * sizeof(AudioValueRange));
  if (AudioConverterGetProperty(converter, kAudioConverterApplicableEncodeBitRates, &actual_size,
                                ranges.data()) != noErr) {
    return static_cast<UInt32>(requested);
  }
  const std::size_t valid_count = static_cast<std::size_t>(actual_size) / sizeof(AudioValueRange);
  const double target = static_cast<double>(requested);
  double best = target;
  double best_dist = std::numeric_limits<double>::max();
  bool found = false;
  for (std::size_t i = 0; i < valid_count; ++i) {
    const double lo = ranges[i].mMinimum;
    const double hi = ranges[i].mMaximum;
    if (hi <= 0.0) {
      continue;
    }
    found = true;
    if (target >= lo && target <= hi) {
      return static_cast<UInt32>(requested);
    }
    const double clamped = target < lo ? lo : hi;
    const double dist = std::fabs(clamped - target);
    if (dist < best_dist) {
      best_dist = dist;
      best = clamped;
    }
  }
  return found ? static_cast<UInt32>(best) : static_cast<UInt32>(requested);
}

class AudioConverterHandle {
 public:
  AudioConverterHandle() noexcept = default;
  explicit AudioConverterHandle(AudioConverterRef ref) noexcept : ref_(ref) {}
  ~AudioConverterHandle() noexcept { reset(); }

  AudioConverterHandle(const AudioConverterHandle&) = delete;
  AudioConverterHandle& operator=(const AudioConverterHandle&) = delete;

  AudioConverterHandle(AudioConverterHandle&& other) noexcept : ref_(other.ref_) {
    other.ref_ = nullptr;
  }
  AudioConverterHandle& operator=(AudioConverterHandle&& other) noexcept {
    if (this != &other) {
      reset();
      ref_ = other.ref_;
      other.ref_ = nullptr;
    }
    return *this;
  }

  void reset(AudioConverterRef ref = nullptr) noexcept {
    if (ref_ != nullptr) {
      (void)AudioConverterDispose(ref_);
    }
    ref_ = ref;
  }

  AudioConverterRef get() const noexcept { return ref_; }
  explicit operator bool() const noexcept { return ref_ != nullptr; }

 private:
  AudioConverterRef ref_ = nullptr;
};

}  // namespace

class AudioToolboxAudioEncoder::Impl {
 public:
  explicit Impl(AudioToolboxAudioEncoderOptions options) : options_(std::move(options)) {}
  ~Impl() { close(); }

  core::Status configure(const hal::AudioEncoderConfig& config,
                         const core::TokenContext& context) {
    close();

    if (config.sample_rate == 0 || config.channel_count == 0 ||
        config.channel_count > kMaxSupportedChannels) {
      return core::ErrorCode::invalid_argument;
    }
    if (!config.channel_layout.unspecified() &&
        (!config.channel_layout.valid() || config.channel_layout.channels != config.channel_count)) {
      return core::ErrorCode::invalid_argument;
    }

    const bool lossy =
        (config.codec == hal::AudioCodec::aac || config.codec == hal::AudioCodec::opus);
    if (lossy && config.bitrate == 0) {
      return core::ErrorCode::invalid_argument;
    }

    const core::ChannelLayout effective_layout =
        config.channel_layout.valid()
            ? config.channel_layout
            : core::ChannelLayout::default_for_channels(config.channel_count);

    AudioStreamBasicDescription in_asbd{};
    in_asbd.mSampleRate = static_cast<Float64>(config.sample_rate);
    in_asbd.mFormatID = kAudioFormatLinearPCM;
    in_asbd.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    in_asbd.mFramesPerPacket = 1;
    in_asbd.mChannelsPerFrame = static_cast<UInt32>(config.channel_count);
    in_asbd.mBitsPerChannel = 32;
    in_asbd.mBytesPerFrame = static_cast<UInt32>(config.channel_count * sizeof(float));
    in_asbd.mBytesPerPacket = in_asbd.mBytesPerFrame;

    AudioStreamBasicDescription out_asbd{};
    out_asbd.mSampleRate = static_cast<Float64>(config.sample_rate);
    out_asbd.mChannelsPerFrame = static_cast<UInt32>(config.channel_count);

    switch (config.codec) {
      case hal::AudioCodec::aac:
        out_asbd.mFormatID = kAudioFormatMPEG4AAC;
        out_asbd.mFramesPerPacket = 1024;
        break;
      case hal::AudioCodec::flac:
        out_asbd.mFormatID = kAudioFormatFLAC;
        out_asbd.mFormatFlags = kAppleLosslessFormatFlag_24BitSourceData;
        out_asbd.mFramesPerPacket = 0;
        break;
      case hal::AudioCodec::alac:
        out_asbd.mFormatID = kAudioFormatAppleLossless;
        out_asbd.mFormatFlags = kAppleLosslessFormatFlag_24BitSourceData;
        out_asbd.mFramesPerPacket = 4096;
        break;
      case hal::AudioCodec::opus:
        out_asbd.mFormatID = kAudioFormatOpus;
        out_asbd.mFramesPerPacket = 960;
        break;
      case hal::AudioCodec::mp3:
      case hal::AudioCodec::pcm_s16le:
      case hal::AudioCodec::pcm_f32le:
        return core::ErrorCode::audio_encode_config_unsupported;
    }

    AudioConverterRef raw_converter = nullptr;
    OSStatus status = AudioConverterNew(&in_asbd, &out_asbd, &raw_converter);
    if ((status != noErr || raw_converter == nullptr) &&
        (config.codec == hal::AudioCodec::flac || config.codec == hal::AudioCodec::alac)) {
      out_asbd.mFormatFlags = kAppleLosslessFormatFlag_16BitSourceData;
      status = AudioConverterNew(&in_asbd, &out_asbd, &raw_converter);
      if (status != noErr || raw_converter == nullptr) {
        out_asbd.mFormatFlags = 0;
        status = AudioConverterNew(&in_asbd, &out_asbd, &raw_converter);
      }
    } else if ((status != noErr || raw_converter == nullptr) &&
               config.codec == hal::AudioCodec::opus) {
      out_asbd.mFramesPerPacket = 0;
      status = AudioConverterNew(&in_asbd, &out_asbd, &raw_converter);
    }

    if (status != noErr || raw_converter == nullptr) {
      log_os_error("AudioConverterNew(encode)", status, context);
      return core::ErrorCode::audio_encode_config_unsupported;
    }
    AudioConverterHandle converter(raw_converter);

    // 显式应用输入与输出声道布局（输入为 SMPTE/WAVE 位掩码顺序，AudioConverter 自动重排至编码器布局）。
    {
      const AudioChannelLayout in_acl = to_apple_channel_layout(effective_layout);
      OSStatus in_st = AudioConverterSetProperty(converter.get(), kAudioConverterInputChannelLayout,
                                                 static_cast<UInt32>(sizeof(in_acl)), &in_acl);
      if (in_st != noErr) {
        const AudioChannelLayout std_in_acl = to_apple_standard_channel_layout(effective_layout);
        (void)AudioConverterSetProperty(converter.get(), kAudioConverterInputChannelLayout,
                                        static_cast<UInt32>(sizeof(std_in_acl)), &std_in_acl);
      }

      const AudioChannelLayout out_acl = to_apple_channel_layout(effective_layout);
      OSStatus out_st =
          AudioConverterSetProperty(converter.get(), kAudioConverterOutputChannelLayout,
                                    static_cast<UInt32>(sizeof(out_acl)), &out_acl);
      if (out_st != noErr) {
        const AudioChannelLayout std_out_acl = to_apple_standard_channel_layout(effective_layout);
        out_st = AudioConverterSetProperty(converter.get(), kAudioConverterOutputChannelLayout,
                                           static_cast<UInt32>(sizeof(std_out_acl)), &std_out_acl);
      }
      if (out_st != noErr && config.codec == hal::AudioCodec::aac) {
        AudioChannelLayout aac_acl{};
        if (make_aac_native_channel_layout(config.channel_count, aac_acl)) {
          (void)AudioConverterSetProperty(converter.get(), kAudioConverterOutputChannelLayout,
                                          static_cast<UInt32>(sizeof(aac_acl)), &aac_acl);
        }
      }
    }

    // 为有损编码（AAC / Opus）设置编码质量与码率（按系统支持范围就近夹紧，避免 5.1 默认码率过低报错）。
    if (lossy) {
      const UInt32 quality = kAudioConverterQuality_High;
      (void)AudioConverterSetProperty(converter.get(), kAudioConverterCodecQuality,
                                      static_cast<UInt32>(sizeof(quality)), &quality);

      const UInt32 bitrate = select_applicable_bitrate(converter.get(), config.bitrate);
      const OSStatus br_status =
          AudioConverterSetProperty(converter.get(), kAudioConverterEncodeBitRate,
                                    static_cast<UInt32>(sizeof(bitrate)), &bitrate);
      if (br_status != noErr) {
        log_os_error("AudioConverterSetProperty(EncodeBitRate)", br_status, context);
        return core::ErrorCode::audio_encode_config_unsupported;
      }
    }

    // 查询实际输出 ASBD 与最大单包字节数。
    AudioStreamBasicDescription current_out = out_asbd;
    UInt32 desc_size = static_cast<UInt32>(sizeof(current_out));
    (void)AudioConverterGetProperty(converter.get(), kAudioConverterCurrentOutputStreamDescription,
                                    &desc_size, &current_out);

    UInt32 max_pkt_size = 0;
    UInt32 max_pkt_prop_size = static_cast<UInt32>(sizeof(max_pkt_size));
    if (AudioConverterGetProperty(converter.get(), kAudioConverterPropertyMaximumOutputPacketSize,
                                  &max_pkt_prop_size, &max_pkt_size) != noErr ||
        max_pkt_size == 0) {
      max_pkt_size =
          std::max<UInt32>(8192U, static_cast<UInt32>(config.channel_count) * 4096U * 4U);
    }

    // 提取压缩 magic cookie（AAC 经 esds 解析器提取原始 AudioSpecificConfig 存入 extradata）。
    std::vector<std::uint8_t> extradata;
    UInt32 cookie_size = 0;
    if (AudioConverterGetPropertyInfo(converter.get(), kAudioConverterCompressionMagicCookie,
                                      &cookie_size, nullptr) == noErr &&
        cookie_size > 0) {
      std::vector<std::uint8_t> raw_cookie(static_cast<std::size_t>(cookie_size));
      UInt32 actual_cookie_size = cookie_size;
      if (AudioConverterGetProperty(converter.get(), kAudioConverterCompressionMagicCookie,
                                    &actual_cookie_size, raw_cookie.data()) == noErr &&
          actual_cookie_size > 0) {
        raw_cookie.resize(static_cast<std::size_t>(actual_cookie_size));
        if (config.codec == hal::AudioCodec::aac) {
          extradata = extract_asc_from_esds(raw_cookie);
        } else {
          extradata = std::move(raw_cookie);
        }
      }
    }

    converter_ = std::move(converter);
    config_ = config;
    effective_layout_ = effective_layout;
    in_asbd_ = in_asbd;
    out_asbd_ = current_out;
    frame_samples_ = current_out.mFramesPerPacket > 0
                         ? static_cast<std::size_t>(current_out.mFramesPerPacket)
                         : default_frame_samples_for_codec(config.codec);
    max_output_packet_size_ = static_cast<std::size_t>(max_pkt_size);
    extradata_ = std::move(extradata);
    output_scratch_.resize(max_output_packet_size_);
    next_output_pts_ticks_ = 0;
    submitted_frames_ = 0;
    flushed_ = false;
    configured_ = true;
    return {};
  }

  core::Expected<hal::AudioStreamParams> stream_params() const {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    hal::AudioStreamParams params;
    params.codec = config_.codec;
    params.sample_rate = config_.sample_rate;
    params.channel_count = config_.channel_count;
    params.extradata = extradata_;
    params.frame_duration =
        ticks_to_ns(static_cast<std::int64_t>(frame_samples_), config_.sample_rate);
    params.channel_layout = effective_layout_;
    return params;
  }

  core::Status submit(std::span<const float> interleaved_samples, std::size_t frames,
                      const core::TokenContext& context) {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    if (flushed_ || frames == 0 ||
        frames > std::numeric_limits<std::size_t>::max() / config_.channel_count) {
      return core::ErrorCode::invalid_argument;
    }
    const std::size_t required_samples = frames * static_cast<std::size_t>(config_.channel_count);
    if (interleaved_samples.size() < required_samples) {
      return core::ErrorCode::invalid_argument;
    }

    pcm_buffer_.insert(pcm_buffer_.end(), interleaved_samples.begin(),
                       interleaved_samples.begin() + static_cast<std::ptrdiff_t>(required_samples));
    submitted_frames_ += frames;

    const core::Status st = encode_available(false, context);
    compact_pcm_buffer();
    return st;
  }

  core::Expected<hal::EncodedPacket> next_packet(const core::TokenContext& /*context*/) {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    if (!packets_.empty()) {
      hal::EncodedPacket packet = std::move(packets_.front());
      packets_.pop_front();
      return packet;
    }
    return flushed_ ? core::ErrorCode::container_eof : core::ErrorCode::not_ready;
  }

  core::Status flush(const core::TokenContext& context) {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    if (flushed_) {
      return {};
    }
    flushed_ = true;
    if (submitted_frames_ == 0) {
      return {};
    }
    const core::Status st = encode_available(true, context);
    compact_pcm_buffer();
    return st;
  }

  core::Status reset(const core::TokenContext& context) noexcept {
    if (!configured_ || !converter_) {
      return core::ErrorCode::not_ready;
    }
    const OSStatus status = AudioConverterReset(converter_.get());
    if (status != noErr) {
      log_os_error("AudioConverterReset(encode)", status, context);
      return core::ErrorCode::audio_encode_failed;
    }
    pcm_buffer_.clear();
    pcm_read_offset_ = 0;
    packets_.clear();
    next_output_pts_ticks_ = 0;
    submitted_frames_ = 0;
    flushed_ = false;
    return {};
  }

  void close() noexcept {
    packets_.clear();
    pcm_buffer_.clear();
    pcm_read_offset_ = 0;
    extradata_.clear();
    output_scratch_.clear();
    converter_.reset();
    config_ = hal::AudioEncoderConfig{};
    effective_layout_ = core::ChannelLayout{};
    in_asbd_ = AudioStreamBasicDescription{};
    out_asbd_ = AudioStreamBasicDescription{};
    frame_samples_ = 1024;
    max_output_packet_size_ = 0;
    next_output_pts_ticks_ = 0;
    submitted_frames_ = 0;
    flushed_ = false;
    configured_ = false;
  }

 private:
  struct EncodeInputContext {
    float* base_ptr = nullptr;
    std::size_t total_frames = 0;
    std::size_t read_offset = 0;
    UInt32 channels = 0;
    UInt32 bytes_per_frame = 0;
    bool draining = false;
  };

  static OSStatus encode_input_proc(AudioConverterRef /*converter*/,
                                    UInt32* io_number_data_packets, AudioBufferList* io_data,
                                    AudioStreamPacketDescription** out_packet_description,
                                    void* user_data) noexcept {
    auto* ctx = static_cast<EncodeInputContext*>(user_data);
    if (ctx == nullptr || io_number_data_packets == nullptr || io_data == nullptr) {
      return kAudio_ParamError;
    }
    if (out_packet_description != nullptr) {
      *out_packet_description = nullptr;
    }

    const std::size_t avail =
        ctx->read_offset < ctx->total_frames ? (ctx->total_frames - ctx->read_offset) : 0;
    if (avail == 0) {
      *io_number_data_packets = 0;
      io_data->mBuffers[0].mData = nullptr;
      io_data->mBuffers[0].mDataByteSize = 0;
      return ctx->draining ? noErr : kNoMoreDataErr;
    }

    const UInt32 requested = *io_number_data_packets;
    const UInt32 to_provide = static_cast<UInt32>(std::min<std::size_t>(avail, requested));
    *io_number_data_packets = to_provide;
    io_data->mNumberBuffers = 1;
    io_data->mBuffers[0].mNumberChannels = ctx->channels;
    io_data->mBuffers[0].mData =
        ctx->base_ptr + ctx->read_offset * static_cast<std::size_t>(ctx->channels);
    io_data->mBuffers[0].mDataByteSize = to_provide * ctx->bytes_per_frame;
    ctx->read_offset += static_cast<std::size_t>(to_provide);
    return noErr;
  }

  std::size_t total_pcm_frames() const noexcept {
    return config_.channel_count > 0 ? (pcm_buffer_.size() / config_.channel_count) : 0;
  }

  std::size_t available_pcm_frames() const noexcept {
    const std::size_t total = total_pcm_frames();
    return pcm_read_offset_ < total ? (total - pcm_read_offset_) : 0;
  }

  void compact_pcm_buffer() {
    const std::size_t total = total_pcm_frames();
    if (pcm_read_offset_ >= total) {
      pcm_buffer_.clear();
      pcm_read_offset_ = 0;
    } else if (pcm_read_offset_ >= frame_samples_ * 4) {
      pcm_buffer_.erase(
          pcm_buffer_.begin(),
          pcm_buffer_.begin() +
              static_cast<std::ptrdiff_t>(pcm_read_offset_ * config_.channel_count));
      pcm_read_offset_ = 0;
    }
  }

  core::Status encode_available(bool draining, const core::TokenContext& context) {
    std::size_t drain_empty_loops = 0;
    for (;;) {
      const std::size_t avail = available_pcm_frames();
      if (!draining && avail < frame_samples_) {
        break;
      }

      EncodeInputContext cb_ctx{};
      cb_ctx.base_ptr = pcm_buffer_.empty() ? nullptr : pcm_buffer_.data();
      cb_ctx.total_frames = total_pcm_frames();
      cb_ctx.read_offset = pcm_read_offset_;
      cb_ctx.channels = static_cast<UInt32>(config_.channel_count);
      cb_ctx.bytes_per_frame = in_asbd_.mBytesPerFrame;
      cb_ctx.draining = draining;

      AudioBufferList out_abl{};
      out_abl.mNumberBuffers = 1;
      out_abl.mBuffers[0].mNumberChannels = static_cast<UInt32>(config_.channel_count);
      out_abl.mBuffers[0].mData = output_scratch_.data();
      out_abl.mBuffers[0].mDataByteSize = static_cast<UInt32>(output_scratch_.size());

      AudioStreamPacketDescription out_desc{};
      UInt32 io_packets = 1;
      const OSStatus status = AudioConverterFillComplexBuffer(
          converter_.get(), &Impl::encode_input_proc, &cb_ctx, &io_packets, &out_abl, &out_desc);
      pcm_read_offset_ = cb_ctx.read_offset;

      if (status != noErr && status != kNoMoreDataErr) {
        log_os_error("AudioConverterFillComplexBuffer(encode)", status, context);
        return core::ErrorCode::audio_encode_failed;
      }

      if (io_packets > 0) {
        const std::size_t pkt_offset =
            out_desc.mStartOffset > 0 ? static_cast<std::size_t>(out_desc.mStartOffset) : 0;
        const std::size_t pkt_size =
            out_desc.mDataByteSize > 0 ? static_cast<std::size_t>(out_desc.mDataByteSize)
                                       : static_cast<std::size_t>(out_abl.mBuffers[0].mDataByteSize);
        if (pkt_size == 0 || pkt_offset > output_scratch_.size() ||
            pkt_size > output_scratch_.size() - pkt_offset) {
          log_os_error("AudioConverterFillComplexBuffer(invalid packet size)", status, context);
          return core::ErrorCode::audio_encode_failed;
        }

        auto payload = std::make_shared<std::vector<std::uint8_t>>(
            output_scratch_.begin() + static_cast<std::ptrdiff_t>(pkt_offset),
            output_scratch_.begin() + static_cast<std::ptrdiff_t>(pkt_offset + pkt_size));
        const std::int64_t duration_ticks =
            out_desc.mVariableFramesInPacket > 0
                ? static_cast<std::int64_t>(out_desc.mVariableFramesInPacket)
                : static_cast<std::int64_t>(frame_samples_);

        hal::EncodedPacket packet;
        packet.data = std::span<const std::uint8_t>(payload->data(), payload->size());
        packet.owner = std::move(payload);
        packet.kind = hal::StreamKind::audio;
        packet.is_key_frame = true;
        packet.time_base_num = 1;
        packet.time_base_den = config_.sample_rate;
        packet.raw_pts = next_output_pts_ticks_;
        packet.raw_dts = next_output_pts_ticks_;
        packet.raw_duration = duration_ticks;
        packet.pts = ticks_to_ns(packet.raw_pts, config_.sample_rate);
        packet.dts = packet.pts;
        next_output_pts_ticks_ += duration_ticks;
        packets_.push_back(std::move(packet));

        if (!draining && status == kNoMoreDataErr) {
          break;
        }
        if (draining && available_pcm_frames() == 0) {
          ++drain_empty_loops;
          if (drain_empty_loops >= kMaxFlushIterations) {
            break;
          }
        }
        continue;
      }

      // io_packets == 0：当前已无更多输出包。
      break;
    }
    return {};
  }

  void log_os_error(const char* operation, OSStatus status,
                    const core::TokenContext& context) const {
    options_.tracer.logf(core::LogLevel::error, core::TraceContext::from_context(context),
                         "audiotoolbox audio encode: %s failed (OSStatus=%d)", operation,
                         static_cast<int>(status));
  }

  AudioToolboxAudioEncoderOptions options_;
  AudioConverterHandle converter_;
  hal::AudioEncoderConfig config_{};
  core::ChannelLayout effective_layout_{};
  AudioStreamBasicDescription in_asbd_{};
  AudioStreamBasicDescription out_asbd_{};
  std::size_t frame_samples_ = 1024;
  std::size_t max_output_packet_size_ = 0;
  std::vector<std::uint8_t> extradata_;
  std::vector<std::uint8_t> output_scratch_;
  std::vector<float> pcm_buffer_;
  std::size_t pcm_read_offset_ = 0;
  std::deque<hal::EncodedPacket> packets_;
  std::int64_t next_output_pts_ticks_ = 0;
  std::size_t submitted_frames_ = 0;
  bool flushed_ = false;
  bool configured_ = false;
};

AudioToolboxAudioEncoder::AudioToolboxAudioEncoder(AudioToolboxAudioEncoderOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

AudioToolboxAudioEncoder::~AudioToolboxAudioEncoder() = default;

core::Status AudioToolboxAudioEncoder::configure(const hal::AudioEncoderConfig& config,
                                                 const core::TokenContext& context) {
  return impl_->configure(config, context);
}

core::Expected<hal::AudioStreamParams> AudioToolboxAudioEncoder::stream_params() const {
  return impl_->stream_params();
}

core::Status AudioToolboxAudioEncoder::submit(std::span<const float> interleaved_samples,
                                              std::size_t frames,
                                              const core::TokenContext& context) {
  return impl_->submit(interleaved_samples, frames, context);
}

core::Expected<hal::EncodedPacket> AudioToolboxAudioEncoder::next_packet(
    const core::TokenContext& context) {
  return impl_->next_packet(context);
}

core::Status AudioToolboxAudioEncoder::flush(const core::TokenContext& context) {
  return impl_->flush(context);
}

core::Status AudioToolboxAudioEncoder::reset(const core::TokenContext& context) noexcept {
  return impl_->reset(context);
}

void AudioToolboxAudioEncoder::close() noexcept { impl_->close(); }

}  // namespace yacut::platform::apple
