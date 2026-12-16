// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/apple/audiotoolbox_audio_decoder.hpp"

#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudioTypes.h>
#include <CoreFoundation/CoreFoundation.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/platform/apple/apple_audio_layout.hpp"

namespace yacut::platform::apple {
namespace {

// 自定义非零状态码（对应 'ndat'，避免触发 -Wmultichar）：
// 告知 AudioConverterFillComplexBuffer 当前尚无更多输入包，但并非流结束（EOS）。
constexpr OSStatus kNoMoreDataErr = static_cast<OSStatus>(0x6E646174);
constexpr std::uint32_t kMaxSupportedChannels = 32;
constexpr UInt32 kDefaultDecodeFrames = 4096;
constexpr UInt32 kFlacDecodeFrames = 8192;

enum class CodecKind : std::uint8_t {
  unsupported = 0,
  aac,
  mp3,
  flac,
  alac,
  opus,
  ac3,
  eac3,
  pcm_u8,
  pcm_s16le,
  pcm_s24le,
  pcm_s32le,
  pcm_f32le,
};

CodecKind parse_codec_kind(std::string_view name) noexcept {
  if (name == "aac") return CodecKind::aac;
  if (name == "mp3" || name == "mp3float") return CodecKind::mp3;
  if (name == "flac") return CodecKind::flac;
  if (name == "alac") return CodecKind::alac;
  if (name == "opus") return CodecKind::opus;
  if (name == "ac3") return CodecKind::ac3;
  if (name == "eac3") return CodecKind::eac3;
  if (name == "pcm_u8") return CodecKind::pcm_u8;
  if (name == "pcm_s16le") return CodecKind::pcm_s16le;
  if (name == "pcm_s24le") return CodecKind::pcm_s24le;
  if (name == "pcm_s32le") return CodecKind::pcm_s32le;
  if (name == "pcm_f32le") return CodecKind::pcm_f32le;
  return CodecKind::unsupported;
}

constexpr bool is_pcm_codec(CodecKind kind) noexcept {
  return kind == CodecKind::pcm_u8 || kind == CodecKind::pcm_s16le ||
         kind == CodecKind::pcm_s24le || kind == CodecKind::pcm_s32le ||
         kind == CodecKind::pcm_f32le;
}

constexpr std::size_t pcm_bytes_per_sample(CodecKind kind) noexcept {
  switch (kind) {
    case CodecKind::pcm_u8:
      return 1;
    case CodecKind::pcm_s16le:
      return 2;
    case CodecKind::pcm_s24le:
      return 3;
    case CodecKind::pcm_s32le:
    case CodecKind::pcm_f32le:
      return 4;
    default:
      return 0;
  }
}

constexpr AudioFormatFlags lossless_bit_depth_flags(std::uint32_t bits) noexcept {
  switch (bits) {
    case 16:
      return kAppleLosslessFormatFlag_16BitSourceData;
    case 20:
      return kAppleLosslessFormatFlag_20BitSourceData;
    case 24:
      return kAppleLosslessFormatFlag_24BitSourceData;
    case 32:
      return kAppleLosslessFormatFlag_32BitSourceData;
    default:
      return 0;
  }
}

std::uint16_t read_be16(const std::uint8_t* p) noexcept {
  return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8) |
                                    static_cast<std::uint16_t>(p[1]));
}

std::uint32_t read_be32(const std::uint8_t* p) noexcept {
  return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
         (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
}

std::uint32_t read_le32(const std::uint8_t* p) noexcept {
  return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
         (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

std::chrono::nanoseconds frames_to_ns(std::size_t frames, std::uint32_t sample_rate) noexcept {
  if (frames == 0 || sample_rate == 0) {
    return std::chrono::nanoseconds{0};
  }
  const std::int64_t f = static_cast<std::int64_t>(frames);
  const std::int64_t sr = static_cast<std::int64_t>(sample_rate);
  const std::int64_t sec = f / sr;
  const std::int64_t rem = f % sr;
  return std::chrono::nanoseconds{sec * 1'000'000'000LL + (rem * 1'000'000'000LL) / sr};
}

std::vector<std::uint8_t> concat_parameter_sets(
    const std::vector<std::span<const std::uint8_t>>& sets) {
  std::size_t total = 0;
  for (const auto& s : sets) {
    total += s.size();
  }
  std::vector<std::uint8_t> out;
  out.reserve(total);
  for (const auto& s : sets) {
    if (!s.empty()) {
      out.insert(out.end(), s.begin(), s.end());
    }
  }
  return out;
}

// 从 FLAC STREAMINFO（34 字节原始块，或带 "fLaC" / "dfLa" 8 字节头的块）提取元数据。
struct FlacStreamInfo {
  std::uint32_t sample_rate = 0;
  std::uint32_t channel_count = 0;
  std::uint32_t bits_per_sample = 0;
  std::uint32_t fixed_block_size = 0;
  bool valid = false;
};

FlacStreamInfo parse_flac_stream_info(std::span<const std::uint8_t> cookie) noexcept {
  FlacStreamInfo info{};
  std::span<const std::uint8_t> si;
  if (cookie.size() == 34) {
    si = cookie;
  } else if (cookie.size() >= 50 && cookie[4] == 'd' && cookie[5] == 'f' && cookie[6] == 'L' &&
             cookie[7] == 'a') {
    // ISO BMFF / AudioToolbox dfLa FullBox: 8B box header + 4B version/flags + 4B block header + 34B STREAMINFO.
    si = cookie.subspan(16, 34);
  } else if (cookie.size() >= 42 &&
             ((cookie[0] == 'f' && cookie[1] == 'L' && cookie[2] == 'a' && cookie[3] == 'C') ||
              (cookie[0] == 0 && cookie[1] == 0 && cookie[2] == 0 && cookie[3] == 0))) {
    si = cookie.subspan(8, 34);
  } else {
    return info;
  }
  const std::uint16_t min_block = read_be16(si.data());
  const std::uint16_t max_block = read_be16(si.data() + 2);
  if (min_block > 0 && min_block == max_block) {
    info.fixed_block_size = min_block;
  }
  info.sample_rate = (static_cast<std::uint32_t>(si[10]) << 12) |
                     (static_cast<std::uint32_t>(si[11]) << 4) |
                     static_cast<std::uint32_t>(si[12] >> 4);
  info.channel_count = static_cast<std::uint32_t>((si[12] >> 1) & 0x07U) + 1U;
  info.bits_per_sample =
      (static_cast<std::uint32_t>(si[12] & 0x01U) << 4) | static_cast<std::uint32_t>(si[13] >> 4);
  info.bits_per_sample += 1U;
  info.valid = (info.sample_rate > 0 && info.channel_count > 0);
  return info;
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

bool query_converter_channel_layout(AudioConverterRef converter, AudioConverterPropertyID prop_id,
                                    std::uint32_t fallback_channels,
                                    core::ChannelLayout& out_layout) {
  UInt32 prop_size = 0;
  if (AudioConverterGetPropertyInfo(converter, prop_id, &prop_size, nullptr) != noErr ||
      prop_size < sizeof(AudioChannelLayout)) {
    return false;
  }
  const std::size_t aligned_units =
      (static_cast<std::size_t>(prop_size) + sizeof(std::max_align_t) - 1) /
      sizeof(std::max_align_t);
  std::vector<std::max_align_t> storage(aligned_units);
  UInt32 actual_size = prop_size;
  if (AudioConverterGetProperty(converter, prop_id, &actual_size, storage.data()) != noErr ||
      actual_size < sizeof(AudioChannelLayout)) {
    return false;
  }
  const auto* acl = reinterpret_cast<const AudioChannelLayout*>(storage.data());
  out_layout = from_apple_channel_layout(acl, fallback_channels);
  return out_layout.valid();
}

}  // namespace

class AudioToolboxAudioDecoder::Impl {
 public:
  explicit Impl(AudioToolboxAudioDecoderOptions options) : options_(std::move(options)) {}
  ~Impl() { reset_session(); }

  hal::AudioDecoderCapabilities query_capabilities() const noexcept {
    return hal::AudioDecoderCapabilities{kAudioToolboxAudioDecoderName, true};
  }

  core::Status configure(const hal::AudioDecoderConfig& config) {
    if (config.codec.empty()) {
      return core::ErrorCode::invalid_argument;
    }
    const CodecKind kind = parse_codec_kind(config.codec);
    if (kind == CodecKind::unsupported) {
      return core::ErrorCode::unsupported_format;
    }

    reset_session();

    std::vector<std::uint8_t> raw_cookie = concat_parameter_sets(config.parameter_sets);
    std::uint32_t sample_rate = config.sample_rate;
    std::uint32_t channel_count = config.channel_count;
    std::uint32_t bits_per_sample = config.bits_per_coded_sample;
    core::ChannelLayout hinted_layout = config.channel_layout;
    UInt32 alac_frame_length = 4096;
    UInt32 flac_frame_length = 0;

    // 针对 AAC / ALAC / FLAC / Opus 在调用方省略采样率或声道数时从 magic cookie 补齐。
    if (kind == CodecKind::aac && !raw_cookie.empty()) {
      const std::vector<std::uint8_t> asc = extract_asc_from_esds(raw_cookie);
      const AacAscInfo asc_info = parse_aac_asc(asc);
      if (asc_info.valid) {
        if (sample_rate == 0) {
          sample_rate = asc_info.sample_rate;
        }
        if (channel_count == 0 && asc_info.channel_count > 0) {
          channel_count = asc_info.channel_count;
        }
        if (hinted_layout.unspecified() && asc_info.channel_layout.valid()) {
          hinted_layout = asc_info.channel_layout;
        }
      }
    } else if (kind == CodecKind::alac && raw_cookie.size() >= 24) {
      if (raw_cookie.size() >= 36 && raw_cookie[4] == 'a' && raw_cookie[5] == 'l' &&
          raw_cookie[6] == 'a' && raw_cookie[7] == 'c') {
        raw_cookie.erase(raw_cookie.begin(), raw_cookie.begin() + 12);
      }
      if (raw_cookie.size() >= 24) {
        const std::uint32_t fl = read_be32(raw_cookie.data());
        if (fl > 0 && fl <= 65536U) {
          alac_frame_length = static_cast<UInt32>(fl);
        }
        if (bits_per_sample == 0 && raw_cookie[5] != 0) {
          bits_per_sample = raw_cookie[5];
        }
        if (channel_count == 0 && raw_cookie[9] != 0) {
          channel_count = raw_cookie[9];
        }
        if (sample_rate == 0) {
          sample_rate = read_be32(raw_cookie.data() + 20);
        }
      }
    } else if (kind == CodecKind::flac && !raw_cookie.empty()) {
      const FlacStreamInfo si = parse_flac_stream_info(raw_cookie);
      if (si.valid) {
        if (sample_rate == 0) {
          sample_rate = si.sample_rate;
        }
        if (channel_count == 0) {
          channel_count = si.channel_count;
        }
        if (bits_per_sample == 0) {
          bits_per_sample = si.bits_per_sample;
        }
        flac_frame_length = static_cast<UInt32>(si.fixed_block_size);
      }
    } else if (kind == CodecKind::opus) {
      if (sample_rate == 0) {
        sample_rate = 48000;
      }
      if (channel_count == 0 && raw_cookie.size() >= 10 &&
          std::memcmp(raw_cookie.data(), "OpusHead", 8) == 0) {
        channel_count = raw_cookie[9];
      }
    }

    if (sample_rate == 0 || channel_count == 0 || channel_count > kMaxSupportedChannels) {
      return core::ErrorCode::invalid_argument;
    }
    if (!hinted_layout.unspecified() &&
        (!hinted_layout.valid() || hinted_layout.channels != channel_count)) {
      return core::ErrorCode::invalid_argument;
    }

    codec_kind_ = kind;
    initial_padding_ = config.initial_padding > 0 ? config.initial_padding : 0;
    remaining_skip_samples_ = static_cast<std::uint32_t>(initial_padding_);

    if (is_pcm_codec(kind)) {
      sample_rate_ = sample_rate;
      channel_count_ = channel_count;
      channel_layout_ = hinted_layout.valid()
                            ? hinted_layout
                            : core::ChannelLayout::default_for_channels(channel_count_);
      max_decode_frames_ = kDefaultDecodeFrames;
      configured_ = true;
      return {};
    }

    AudioStreamBasicDescription in_asbd{};
    in_asbd.mSampleRate = static_cast<Float64>(sample_rate);
    in_asbd.mChannelsPerFrame = static_cast<UInt32>(channel_count);
    switch (kind) {
      case CodecKind::aac:
        in_asbd.mFormatID = kAudioFormatMPEG4AAC;
        in_asbd.mFramesPerPacket = 1024;
        break;
      case CodecKind::mp3:
        in_asbd.mFormatID = kAudioFormatMPEGLayer3;
        in_asbd.mFramesPerPacket = sample_rate <= 24000 ? 576 : 1152;
        break;
      case CodecKind::flac:
        in_asbd.mFormatID = kAudioFormatFLAC;
        in_asbd.mFormatFlags = lossless_bit_depth_flags(bits_per_sample);
        in_asbd.mFramesPerPacket = flac_frame_length;
        break;
      case CodecKind::alac:
        in_asbd.mFormatID = kAudioFormatAppleLossless;
        in_asbd.mFormatFlags = lossless_bit_depth_flags(bits_per_sample);
        in_asbd.mFramesPerPacket = alac_frame_length;
        break;
      case CodecKind::opus:
        in_asbd.mFormatID = kAudioFormatOpus;
        in_asbd.mFramesPerPacket = 0;
        break;
      case CodecKind::ac3:
        in_asbd.mFormatID = kAudioFormatAC3;
        in_asbd.mFramesPerPacket = 1536;
        break;
      case CodecKind::eac3:
        in_asbd.mFormatID = kAudioFormatEnhancedAC3;
        in_asbd.mFramesPerPacket = 0;
        break;
      default:
        return core::ErrorCode::unsupported_format;
    }

    AudioStreamBasicDescription out_asbd{};
    out_asbd.mSampleRate = static_cast<Float64>(sample_rate);
    out_asbd.mFormatID = kAudioFormatLinearPCM;
    out_asbd.mFormatFlags =
        kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked | kAudioFormatFlagIsNonInterleaved;
    out_asbd.mBitsPerChannel = 32;
    out_asbd.mChannelsPerFrame = static_cast<UInt32>(channel_count);
    out_asbd.mBytesPerFrame = static_cast<UInt32>(sizeof(float));
    out_asbd.mFramesPerPacket = 1;
    out_asbd.mBytesPerPacket = static_cast<UInt32>(sizeof(float));

    AudioConverterRef raw_converter = nullptr;
    OSStatus status = AudioConverterNew(&in_asbd, &out_asbd, &raw_converter);
    if ((status != noErr || raw_converter == nullptr) && kind == CodecKind::opus &&
        in_asbd.mFramesPerPacket == 0) {
      in_asbd.mFramesPerPacket = 960;
      status = AudioConverterNew(&in_asbd, &out_asbd, &raw_converter);
    }
    if (status != noErr || raw_converter == nullptr) {
      log_os_error("AudioConverterNew", status);
      return status == kAudioConverterErr_FormatNotSupported ? core::ErrorCode::unsupported_format
                                                             : core::ErrorCode::decode_failed;
    }
    AudioConverterHandle converter(raw_converter);

    // 设置解压 magic cookie（AAC 封装为 ES_Descriptor；ALAC / FLAC 透传并兼容原始 STREAMINFO）。
    if (!raw_cookie.empty()) {
      if (kind == CodecKind::aac) {
        std::vector<std::uint8_t> esds_cookie;
        if (raw_cookie[0] == 0x03U) {
          esds_cookie = raw_cookie;
        } else {
          esds_cookie = build_esds_from_asc(raw_cookie, config.bit_rate, config.bit_rate);
        }
        if (!esds_cookie.empty()) {
          const OSStatus cookie_status = AudioConverterSetProperty(
              converter.get(), kAudioConverterDecompressionMagicCookie,
              static_cast<UInt32>(esds_cookie.size()), esds_cookie.data());
          if (cookie_status != noErr) {
            log_os_error("AudioConverterSetProperty(DecompressionMagicCookie/AAC)", cookie_status);
            return core::ErrorCode::decode_failed;
          }
        }
      } else if (kind == CodecKind::alac) {
        const OSStatus cookie_status = AudioConverterSetProperty(
            converter.get(), kAudioConverterDecompressionMagicCookie,
            static_cast<UInt32>(raw_cookie.size()), raw_cookie.data());
        if (cookie_status != noErr) {
          log_os_error("AudioConverterSetProperty(DecompressionMagicCookie/ALAC)", cookie_status);
          return core::ErrorCode::decode_failed;
        }
      } else if (kind == CodecKind::flac) {
        OSStatus cookie_status = AudioConverterSetProperty(
            converter.get(), kAudioConverterDecompressionMagicCookie,
            static_cast<UInt32>(raw_cookie.size()), raw_cookie.data());
        if (cookie_status != noErr && raw_cookie.size() == 34) {
          std::vector<std::uint8_t> dfla;
          dfla.reserve(42);
          dfla.insert(dfla.end(), {0x00U, 0x00U, 0x00U, 0x00U, 0x80U, 0x00U, 0x00U, 0x22U});
          dfla.insert(dfla.end(), raw_cookie.begin(), raw_cookie.end());
          cookie_status = AudioConverterSetProperty(
              converter.get(), kAudioConverterDecompressionMagicCookie,
              static_cast<UInt32>(dfla.size()), dfla.data());
        } else if (cookie_status != noErr && raw_cookie.size() >= 42 && raw_cookie[0] == 'f' &&
                   raw_cookie[1] == 'L' && raw_cookie[2] == 'a' && raw_cookie[3] == 'C') {
          std::vector<std::uint8_t> dfla = raw_cookie;
          dfla[0] = 0x00U;
          dfla[1] = 0x00U;
          dfla[2] = 0x00U;
          dfla[3] = 0x00U;
          cookie_status = AudioConverterSetProperty(
              converter.get(), kAudioConverterDecompressionMagicCookie,
              static_cast<UInt32>(dfla.size()), dfla.data());
        }
        if (cookie_status != noErr) {
          log_os_error("AudioConverterSetProperty(DecompressionMagicCookie/FLAC)", cookie_status);
        }
      } else if (kind == CodecKind::opus) {
        (void)AudioConverterSetProperty(converter.get(), kAudioConverterDecompressionMagicCookie,
                                        static_cast<UInt32>(raw_cookie.size()), raw_cookie.data());
      }
    }

    // 查询建立会话后的实际输出 ASBD 与声道布局，保证 sample_rate / channel_count / channel_layout 精确。
    AudioStreamBasicDescription current_in = in_asbd;
    UInt32 desc_size = static_cast<UInt32>(sizeof(current_in));
    (void)AudioConverterGetProperty(converter.get(), kAudioConverterCurrentInputStreamDescription,
                                    &desc_size, &current_in);

    AudioStreamBasicDescription current_out = out_asbd;
    desc_size = static_cast<UInt32>(sizeof(current_out));
    (void)AudioConverterGetProperty(converter.get(), kAudioConverterCurrentOutputStreamDescription,
                                    &desc_size, &current_out);

    const std::uint32_t resolved_rate =
        current_out.mSampleRate > 0.0 ? static_cast<std::uint32_t>(current_out.mSampleRate)
                                      : sample_rate;
    const std::uint32_t resolved_channels =
        current_out.mChannelsPerFrame > 0 ? static_cast<std::uint32_t>(current_out.mChannelsPerFrame)
                                          : channel_count;
    if (resolved_rate == 0 || resolved_channels == 0 || resolved_channels > kMaxSupportedChannels) {
      return core::ErrorCode::decode_failed;
    }

    core::ChannelLayout queried_layout{};
    const bool has_queried_layout = query_converter_channel_layout(
        converter.get(), kAudioConverterOutputChannelLayout, resolved_channels, queried_layout);

    core::ChannelLayout target_layout{};
    if (has_queried_layout && queried_layout.mask != 0 &&
        queried_layout.channels == resolved_channels) {
      target_layout = queried_layout;
    } else if (hinted_layout.valid() && hinted_layout.channels == resolved_channels &&
               hinted_layout.mask != 0) {
      target_layout = hinted_layout;
    } else {
      target_layout = core::ChannelLayout::default_for_channels(resolved_channels);
    }

    // 多声道时显式要求 AudioConverter 按 UseChannelBitmap（SMPTE/WAVE 位顺序）输出，
    // 自动完成 AAC (C L R Ls Rs LFE) -> SMPTE (L R C LFE Ls Rs) 的声道重排。
    if (resolved_channels > 2 || target_layout.mask != 0) {
      const AudioChannelLayout want_out_acl = to_apple_channel_layout(target_layout);
      (void)AudioConverterSetProperty(converter.get(), kAudioConverterOutputChannelLayout,
                                      static_cast<UInt32>(sizeof(want_out_acl)), &want_out_acl);
    }

    core::ChannelLayout final_layout = target_layout;
    core::ChannelLayout requery_layout{};
    if (query_converter_channel_layout(converter.get(), kAudioConverterOutputChannelLayout,
                                       resolved_channels, requery_layout) &&
        requery_layout.channels == resolved_channels && requery_layout.mask != 0) {
      final_layout = requery_layout;
    }

    converter_ = std::move(converter);
    in_asbd_ = current_in;
    out_asbd_ = current_out;
    sample_rate_ = resolved_rate;
    channel_count_ = resolved_channels;
    channel_layout_ = final_layout;
    max_decode_frames_ =
        std::max<UInt32>(kind == CodecKind::flac ? kFlacDecodeFrames : kDefaultDecodeFrames,
                         current_in.mFramesPerPacket);
    prepare_output_abl(channel_count_);
    configured_ = true;
    return {};
  }

  core::Status submit_packet(const hal::EncodedPacket& packet) {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    if (packet.data.empty() || packet.kind != hal::StreamKind::audio) {
      return core::ErrorCode::invalid_argument;
    }
    if (packet.data.size() > static_cast<std::size_t>(std::numeric_limits<UInt32>::max())) {
      return core::ErrorCode::invalid_argument;
    }

    PendingPacket pending;
    pending.pts = packet.pts;
    pending.dts = packet.dts;
    pending.is_discard = packet.is_discard;
    if (packet.owner != nullptr) {
      pending.data = packet.data;
      pending.owner = packet.owner;
    } else {
      pending.owned_bytes.assign(packet.data.begin(), packet.data.end());
      pending.data = pending.owned_bytes;
    }
    for (const hal::SideDataEntry& entry : packet.side_data) {
      if (entry.type == hal::SideDataType::skip_samples && entry.data.size() >= 10U) {
        pending.has_skip_samples = true;
        pending.skip_samples = read_le32(entry.data.data());
        pending.discard_padding = read_le32(entry.data.data() + 4);
        break;
      }
    }
    queue_.push_back(std::move(pending));
    return {};
  }

  core::Expected<hal::AudioDecodedBlock> retrieve_sync(const core::TokenContext& context) {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    if (context.cancelled()) {
      return core::ErrorCode::cancelled;
    }
    if (is_pcm_codec(codec_kind_)) {
      return retrieve_pcm();
    }
    return retrieve_compressed();
  }

  core::Status signal_end_of_stream() {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    eos_ = true;
    return {};
  }

  core::Status flush() {
    if (!configured_) {
      return {};
    }
    queue_.clear();
    eos_ = false;
    drain_converter_ = false;
    remaining_skip_samples_ = static_cast<std::uint32_t>(initial_padding_);
    current_discard_ = false;
    current_discard_padding_ = 0;
    current_pts_ = std::chrono::nanoseconds{0};
    if (converter_) {
      const OSStatus status = AudioConverterReset(converter_.get());
      if (status != noErr) {
        log_os_error("AudioConverterReset", status);
        return core::ErrorCode::decode_failed;
      }
    }
    return {};
  }

 private:
  struct PendingPacket {
    std::span<const std::uint8_t> data;
    std::shared_ptr<const void> owner;
    std::vector<std::uint8_t> owned_bytes;
    std::chrono::nanoseconds pts{0};
    std::chrono::nanoseconds dts{0};
    bool is_discard = false;
    bool has_skip_samples = false;
    std::uint32_t skip_samples = 0;
    std::uint32_t discard_padding = 0;

    std::span<const std::uint8_t> bytes() const noexcept {
      return owner != nullptr ? data : std::span<const std::uint8_t>(owned_bytes);
    }
  };

  struct InputCallbackContext {
    std::span<const std::uint8_t> packet_data;
    AudioStreamPacketDescription packet_desc{};
    UInt32 in_channels = 0;
    bool has_packet = false;
    bool eos_when_empty = false;
  };

  static OSStatus input_data_proc(AudioConverterRef /*converter*/, UInt32* io_number_data_packets,
                                  AudioBufferList* io_data,
                                  AudioStreamPacketDescription** out_packet_description,
                                  void* user_data) noexcept {
    auto* ctx = static_cast<InputCallbackContext*>(user_data);
    if (ctx == nullptr || io_number_data_packets == nullptr || io_data == nullptr) {
      return kAudio_ParamError;
    }

    if (!ctx->has_packet) {
      *io_number_data_packets = 0;
      io_data->mBuffers[0].mData = nullptr;
      io_data->mBuffers[0].mDataByteSize = 0;
      return ctx->eos_when_empty ? noErr : kNoMoreDataErr;
    }

    *io_number_data_packets = 1;
    io_data->mNumberBuffers = 1;
    io_data->mBuffers[0].mNumberChannels = ctx->in_channels;
    io_data->mBuffers[0].mData = const_cast<std::uint8_t*>(ctx->packet_data.data());
    io_data->mBuffers[0].mDataByteSize = static_cast<UInt32>(ctx->packet_data.size());

    if (out_packet_description != nullptr) {
      ctx->packet_desc.mStartOffset = 0;
      ctx->packet_desc.mVariableFramesInPacket = 0;
      ctx->packet_desc.mDataByteSize = static_cast<UInt32>(ctx->packet_data.size());
      *out_packet_description = &ctx->packet_desc;
    }

    ctx->has_packet = false;
    return noErr;
  }

  void prepare_output_abl(std::uint32_t channels) {
    const std::size_t abl_bytes =
        offsetof(AudioBufferList, mBuffers) + sizeof(AudioBuffer) * static_cast<std::size_t>(channels);
    const std::size_t aligned_units =
        (abl_bytes + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t);
    abl_storage_.assign(aligned_units, std::max_align_t{});
  }

  core::BufferHandle acquire_planar_buffer(std::size_t required_bytes) {
    if (!pool_ || pool_capacity_bytes_ < required_bytes) {
      pool_capacity_bytes_ = required_bytes;
      pool_ = std::make_unique<core::FrameBufferPool>(core::byte_buffer_traits(pool_capacity_bytes_));
    }
    return pool_->acquire();
  }

  core::Expected<hal::AudioDecodedBlock> retrieve_pcm() {
    const std::size_t sample_bytes = pcm_bytes_per_sample(codec_kind_);
    const std::size_t frame_bytes = sample_bytes * static_cast<std::size_t>(channel_count_);
    if (frame_bytes == 0) {
      return core::ErrorCode::decode_failed;
    }

    for (;;) {
      if (queue_.empty()) {
        return eos_ ? core::ErrorCode::container_eof : core::ErrorCode::not_ready;
      }
      PendingPacket pending = std::move(queue_.front());
      queue_.pop_front();

      if (pending.has_skip_samples) {
        remaining_skip_samples_ = pending.skip_samples;
      }

      const std::span<const std::uint8_t> raw = pending.bytes();
      const std::size_t total_frames = raw.size() / frame_bytes;
      if (total_frames == 0) {
        continue;
      }

      std::size_t trim_front = 0;
      if (remaining_skip_samples_ > 0) {
        trim_front = std::min<std::size_t>(total_frames, remaining_skip_samples_);
        remaining_skip_samples_ -= static_cast<std::uint32_t>(trim_front);
      }
      const std::size_t after_front = total_frames - trim_front;
      const std::size_t trim_back = std::min<std::size_t>(after_front, pending.discard_padding);
      const std::size_t out_frames = after_front - trim_back;

      if (pending.is_discard || out_frames == 0) {
        continue;
      }

      const std::size_t required_bytes =
          static_cast<std::size_t>(channel_count_) * out_frames * sizeof(float);
      core::BufferHandle handle = acquire_planar_buffer(required_bytes);
      if (!handle.valid()) {
        return core::ErrorCode::decode_failed;
      }
      auto* dst = static_cast<float*>(handle.data());
      const std::uint8_t* src_base = raw.data() + trim_front * frame_bytes;

      for (std::size_t f = 0; f < out_frames; ++f) {
        const std::uint8_t* frame_ptr = src_base + f * frame_bytes;
        for (std::uint32_t c = 0; c < channel_count_; ++c) {
          const std::uint8_t* s = frame_ptr + static_cast<std::size_t>(c) * sample_bytes;
          float sample = 0.0F;
          switch (codec_kind_) {
            case CodecKind::pcm_u8:
              sample = (static_cast<float>(s[0]) - 128.0F) / 128.0F;
              break;
            case CodecKind::pcm_s16le: {
              const std::uint16_t u16 = static_cast<std::uint16_t>(
                  static_cast<std::uint16_t>(s[0]) | (static_cast<std::uint16_t>(s[1]) << 8));
              const auto s16 = static_cast<std::int16_t>(u16);
              sample = static_cast<float>(s16) / 32768.0F;
              break;
            }
            case CodecKind::pcm_s24le: {
              std::uint32_t u24 = static_cast<std::uint32_t>(s[0]) |
                                  (static_cast<std::uint32_t>(s[1]) << 8) |
                                  (static_cast<std::uint32_t>(s[2]) << 16);
              if ((u24 & 0x00800000U) != 0) {
                u24 |= 0xFF000000U;
              }
              const auto s24 = static_cast<std::int32_t>(u24);
              sample = static_cast<float>(s24) / 8388608.0F;
              break;
            }
            case CodecKind::pcm_s32le: {
              const auto s32 = static_cast<std::int32_t>(read_le32(s));
              sample = static_cast<float>(static_cast<double>(s32) / 2147483648.0);
              break;
            }
            case CodecKind::pcm_f32le:
              std::memcpy(&sample, s, sizeof(float));
              break;
            default:
              break;
          }
          dst[static_cast<std::size_t>(c) * out_frames + f] = sample;
        }
      }

      hal::AudioDecodedBlock block;
      block.samples = core::FrameRef(std::move(handle));
      block.sample_rate = sample_rate_;
      block.channel_count = channel_count_;
      block.channel_layout = channel_layout_;
      block.frame_count = out_frames;
      block.pts = pending.pts + frames_to_ns(trim_front, sample_rate_);
      return block;
    }
  }

  core::Expected<hal::AudioDecodedBlock> retrieve_compressed() {
    for (;;) {
      if (!drain_converter_ && queue_.empty() && !eos_) {
        return core::ErrorCode::not_ready;
      }

      PendingPacket active_packet;
      InputCallbackContext cb_ctx{};
      cb_ctx.in_channels = in_asbd_.mChannelsPerFrame;

      if (drain_converter_) {
        cb_ctx.has_packet = false;
        cb_ctx.eos_when_empty = (eos_ && queue_.empty());
      } else if (!queue_.empty()) {
        active_packet = std::move(queue_.front());
        queue_.pop_front();
        current_pts_ = active_packet.pts;
        current_discard_ = active_packet.is_discard;
        current_discard_padding_ = active_packet.discard_padding;
        if (active_packet.has_skip_samples) {
          remaining_skip_samples_ = active_packet.skip_samples;
        }
        cb_ctx.packet_data = active_packet.bytes();
        cb_ctx.has_packet = true;
        cb_ctx.eos_when_empty = false;
      } else {
        current_discard_ = false;
        current_discard_padding_ = 0;
        cb_ctx.has_packet = false;
        cb_ctx.eos_when_empty = true;
      }

      const std::size_t max_frames = static_cast<std::size_t>(max_decode_frames_);
      const std::size_t required_bytes =
          static_cast<std::size_t>(channel_count_) * max_frames * sizeof(float);
      core::BufferHandle handle = acquire_planar_buffer(required_bytes);
      if (!handle.valid()) {
        return core::ErrorCode::decode_failed;
      }
      auto* dest = static_cast<float*>(handle.data());

      auto* abl = reinterpret_cast<AudioBufferList*>(abl_storage_.data());
      abl->mNumberBuffers = static_cast<UInt32>(channel_count_);
      for (std::uint32_t c = 0; c < channel_count_; ++c) {
        abl->mBuffers[c].mNumberChannels = 1;
        abl->mBuffers[c].mData = dest + static_cast<std::size_t>(c) * max_frames;
        abl->mBuffers[c].mDataByteSize = static_cast<UInt32>(max_frames * sizeof(float));
      }

      UInt32 io_frames = max_decode_frames_;
      const OSStatus status = AudioConverterFillComplexBuffer(
          converter_.get(), &Impl::input_data_proc, &cb_ctx, &io_frames, abl, nullptr);

      if (status != noErr && status != kNoMoreDataErr) {
        log_os_error("AudioConverterFillComplexBuffer(decode)", status);
        return core::ErrorCode::decode_failed;
      }

      if (io_frames == 0) {
        if (drain_converter_) {
          drain_converter_ = false;
          continue;
        }
        if (cb_ctx.eos_when_empty && status == noErr) {
          return core::ErrorCode::container_eof;
        }
        if (!queue_.empty()) {
          continue;
        }
        return eos_ ? core::ErrorCode::container_eof : core::ErrorCode::not_ready;
      }

      const std::chrono::nanoseconds block_base_pts = current_pts_;
      current_pts_ += frames_to_ns(static_cast<std::size_t>(io_frames), sample_rate_);
      drain_converter_ = (io_frames == max_decode_frames_);

      std::size_t trim_front = 0;
      if (remaining_skip_samples_ > 0) {
        trim_front = std::min<std::size_t>(static_cast<std::size_t>(io_frames),
                                           remaining_skip_samples_);
        remaining_skip_samples_ -= static_cast<std::uint32_t>(trim_front);
      }
      const std::size_t after_front = static_cast<std::size_t>(io_frames) - trim_front;
      std::size_t trim_back = 0;
      if (!drain_converter_ && current_discard_padding_ > 0) {
        trim_back = std::min<std::size_t>(after_front, current_discard_padding_);
        current_discard_padding_ = 0;
      }
      const std::size_t out_frames = after_front - trim_back;

      if (current_discard_ || out_frames == 0) {
        continue;
      }

      if (out_frames != max_frames || trim_front != 0) {
        for (std::uint32_t c = 0; c < channel_count_; ++c) {
          float* dst_plane = dest + static_cast<std::size_t>(c) * out_frames;
          const float* src_plane = dest + static_cast<std::size_t>(c) * max_frames + trim_front;
          if (dst_plane != src_plane) {
            std::memmove(dst_plane, src_plane, out_frames * sizeof(float));
          }
        }
      }

      hal::AudioDecodedBlock block;
      block.samples = core::FrameRef(std::move(handle));
      block.sample_rate = sample_rate_;
      block.channel_count = channel_count_;
      block.channel_layout = channel_layout_;
      block.frame_count = out_frames;
      block.pts = block_base_pts + frames_to_ns(trim_front, sample_rate_);
      return block;
    }
  }

  void reset_session() noexcept {
    queue_.clear();
    converter_.reset();
    abl_storage_.clear();
    pool_.reset();
    pool_capacity_bytes_ = 0;
    codec_kind_ = CodecKind::unsupported;
    in_asbd_ = AudioStreamBasicDescription{};
    out_asbd_ = AudioStreamBasicDescription{};
    sample_rate_ = 0;
    channel_count_ = 0;
    channel_layout_ = core::ChannelLayout{};
    max_decode_frames_ = kDefaultDecodeFrames;
    initial_padding_ = 0;
    remaining_skip_samples_ = 0;
    current_discard_ = false;
    current_discard_padding_ = 0;
    current_pts_ = std::chrono::nanoseconds{0};
    drain_converter_ = false;
    eos_ = false;
    configured_ = false;
  }

  void log_os_error(const char* operation, OSStatus status) const {
    options_.tracer.logf(core::LogLevel::error, core::TraceContext{},
                         "audiotoolbox audio decode: %s failed (OSStatus=%d)", operation,
                         static_cast<int>(status));
  }

  AudioToolboxAudioDecoderOptions options_;
  AudioConverterHandle converter_;
  AudioStreamBasicDescription in_asbd_{};
  AudioStreamBasicDescription out_asbd_{};
  CodecKind codec_kind_ = CodecKind::unsupported;
  std::uint32_t sample_rate_ = 0;
  std::uint32_t channel_count_ = 0;
  core::ChannelLayout channel_layout_{};
  UInt32 max_decode_frames_ = kDefaultDecodeFrames;
  std::int32_t initial_padding_ = 0;
  std::uint32_t remaining_skip_samples_ = 0;
  bool current_discard_ = false;
  std::uint32_t current_discard_padding_ = 0;
  std::chrono::nanoseconds current_pts_{0};
  bool drain_converter_ = false;
  bool eos_ = false;
  bool configured_ = false;
  std::deque<PendingPacket> queue_;
  std::vector<std::max_align_t> abl_storage_;
  std::unique_ptr<core::FrameBufferPool> pool_;
  std::size_t pool_capacity_bytes_ = 0;
};

AudioToolboxAudioDecoder::AudioToolboxAudioDecoder(AudioToolboxAudioDecoderOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

AudioToolboxAudioDecoder::~AudioToolboxAudioDecoder() = default;

hal::AudioDecoderCapabilities AudioToolboxAudioDecoder::query_capabilities() const noexcept {
  return impl_->query_capabilities();
}

core::Status AudioToolboxAudioDecoder::configure(const hal::AudioDecoderConfig& config) {
  return impl_->configure(config);
}

core::Status AudioToolboxAudioDecoder::submit_packet(const hal::EncodedPacket& packet) {
  return impl_->submit_packet(packet);
}

core::Task<core::Expected<hal::AudioDecodedBlock>> AudioToolboxAudioDecoder::retrieve(
    const core::TokenContext& context) {
  co_return impl_->retrieve_sync(context);
}

core::Status AudioToolboxAudioDecoder::signal_end_of_stream() {
  return impl_->signal_end_of_stream();
}

core::Status AudioToolboxAudioDecoder::flush() { return impl_->flush(); }

}  // namespace yacut::platform::apple
