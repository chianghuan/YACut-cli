// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/windows/mf_audio_decoder.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mftransform.h>
#include <mmreg.h>
#include <objbase.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "yacut/core/audio_layout.hpp"
#include "yacut/core/runtime/buffer_pool.hpp"

namespace yacut::platform::windows {
namespace {

using core::ChannelLayout;
using core::ErrorCode;

// 轻量 COM 智能指针，避免在 MinGW 与 MSVC 之间引入 WRL/ATL 依赖差异。
template <typename T>
struct ComPtr {
  T* ptr = nullptr;

  ComPtr() noexcept = default;
  ~ComPtr() { reset(); }
  ComPtr(const ComPtr&) = delete;
  ComPtr& operator=(const ComPtr&) = delete;

  ComPtr(ComPtr&& other) noexcept : ptr(other.ptr) { other.ptr = nullptr; }
  ComPtr& operator=(ComPtr&& other) noexcept {
    if (this != &other) {
      reset();
      ptr = other.ptr;
      other.ptr = nullptr;
    }
    return *this;
  }

  void reset(T* next = nullptr) noexcept {
    if (ptr != nullptr) {
      ptr->Release();
    }
    ptr = next;
  }

  T** put() noexcept {
    reset();
    return &ptr;
  }

  T* get() const noexcept { return ptr; }
  T* operator->() const noexcept { return ptr; }
  explicit operator bool() const noexcept { return ptr != nullptr; }
};

// 线程级 COM 作用域：复用已初始化 STA/MTA，仅在当前作用域成功初始化时成对 CoUninitialize。
struct ComScope {
  bool should_uninit = false;
  HRESULT hr = E_FAIL;

  ComScope() noexcept {
    hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (hr == S_OK || hr == S_FALSE) {
      should_uninit = true;
    } else if (hr == RPC_E_CHANGED_MODE) {
      hr = S_OK;
    }
  }

  ~ComScope() {
    if (should_uninit) {
      CoUninitialize();
    }
  }

  ComScope(const ComScope&) = delete;
  ComScope& operator=(const ComScope&) = delete;

  bool ok() const noexcept { return SUCCEEDED(hr); }
};

// 进程级 Media Foundation 引用计数作用域：跨线程、多实例安全管理 MFStartup / MFShutdown。
class MfRuntimeScope {
 public:
  MfRuntimeScope() noexcept = default;
  ~MfRuntimeScope() { release(); }

  MfRuntimeScope(const MfRuntimeScope&) = delete;
  MfRuntimeScope& operator=(const MfRuntimeScope&) = delete;

  bool acquire() noexcept {
    if (active_) {
      return true;
    }
    std::lock_guard<std::mutex> lock(state_mutex());
    if (ref_count() == 0) {
      const HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
      if (FAILED(hr)) {
        return false;
      }
    }
    ++ref_count();
    active_ = true;
    return true;
  }

  void release() noexcept {
    if (!active_) {
      return;
    }
    std::lock_guard<std::mutex> lock(state_mutex());
    if (ref_count() > 0) {
      --ref_count();
      if (ref_count() == 0) {
        (void)MFShutdown();
      }
    }
    active_ = false;
  }

 private:
  static std::mutex& state_mutex() noexcept {
    static std::mutex m;
    return m;
  }

  static std::size_t& ref_count() noexcept {
    static std::size_t count = 0;
    return count;
  }

  bool active_ = false;
};

enum class PcmCodec : std::uint8_t {
  none = 0,
  u8,
  s16le,
  s24le,
  s32le,
  f32le,
};

PcmCodec parse_pcm_codec(std::string_view codec) noexcept {
  if (codec == "pcm_u8") return PcmCodec::u8;
  if (codec == "pcm_s16le") return PcmCodec::s16le;
  if (codec == "pcm_s24le") return PcmCodec::s24le;
  if (codec == "pcm_s32le") return PcmCodec::s32le;
  if (codec == "pcm_f32le") return PcmCodec::f32le;
  return PcmCodec::none;
}

std::size_t pcm_bytes_per_sample(PcmCodec codec) noexcept {
  switch (codec) {
    case PcmCodec::u8:
      return 1;
    case PcmCodec::s16le:
      return 2;
    case PcmCodec::s24le:
      return 3;
    case PcmCodec::s32le:
    case PcmCodec::f32le:
      return 4;
    case PcmCodec::none:
      return 0;
  }
  return 0;
}

std::optional<GUID> mf_subtype_from_codec(std::string_view codec) noexcept {
  if (codec == "aac") return MFAudioFormat_AAC;
  if (codec == "mp3" || codec == "mp3float") return MFAudioFormat_MP3;
  if (codec == "flac") return MFAudioFormat_FLAC;
  if (codec == "alac") return MFAudioFormat_ALAC;
  if (codec == "opus") return MFAudioFormat_Opus;
  if (codec == "ac3") return MFAudioFormat_Dolby_AC3;
  if (codec == "eac3") return MFAudioFormat_Dolby_DDPlus;
  if (codec == "wmav1" || codec == "wmav2") return MFAudioFormat_WMAudioV8;
  if (codec == "wmapro") return MFAudioFormat_WMAudioV9;
  if (codec == "wmalossless") return MFAudioFormat_WMAudio_Lossless;
  return std::nullopt;
}

std::uint32_t read_le_u32(const std::uint8_t* p) noexcept {
  return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8U) |
         (static_cast<std::uint32_t>(p[2]) << 16U) | (static_cast<std::uint32_t>(p[3]) << 24U);
}

std::int16_t read_le_i16(const std::uint8_t* p) noexcept {
  const std::uint16_t u =
      static_cast<std::uint16_t>(p[0]) | static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[1]) << 8U);
  return static_cast<std::int16_t>(u);
}

std::int32_t read_le_i24(const std::uint8_t* p) noexcept {
  std::uint32_t u = static_cast<std::uint32_t>(p[0]) |
                    (static_cast<std::uint32_t>(p[1]) << 8U) |
                    (static_cast<std::uint32_t>(p[2]) << 16U);
  if ((u & 0x00800000U) != 0U) {
    u |= 0xFF000000U;
  }
  return static_cast<std::int32_t>(u);
}

std::int32_t read_le_i32(const std::uint8_t* p) noexcept {
  return static_cast<std::int32_t>(read_le_u32(p));
}

float read_le_f32(const std::uint8_t* p) noexcept {
  float value = 0.0F;
  std::memcpy(&value, p, sizeof(float));
  return value;
}

std::int64_t samples_to_ns(std::int64_t samples, std::uint32_t sample_rate) noexcept {
  if (sample_rate == 0 || samples == 0) {
    return 0;
  }
  const long double ns = static_cast<long double>(samples) * 1'000'000'000.0L /
                         static_cast<long double>(sample_rate);
  return static_cast<std::int64_t>(std::llround(ns));
}

std::vector<std::uint8_t> concat_parameter_sets(
    const std::vector<std::span<const std::uint8_t>>& sets) {
  std::size_t total = 0;
  for (const auto& set : sets) {
    total += set.size();
  }
  std::vector<std::uint8_t> out;
  out.reserve(total);
  for (const auto& set : sets) {
    if (!set.empty()) {
      out.insert(out.end(), set.begin(), set.end());
    }
  }
  return out;
}

// 从裸 AudioSpecificConfig 解析采样率与声道数（供调用方仅提供 parameter_sets 时补齐配置）。
void parse_aac_asc(std::span<const std::uint8_t> asc, std::uint32_t& sample_rate,
                   std::uint32_t& channels) noexcept {
  if (asc.size() < 2) {
    return;
  }
  static constexpr std::array<std::uint32_t, 13> kAacSampleRates = {
      96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};
  const auto read_bits = [asc](std::size_t& bit_pos, std::size_t nbits) -> std::optional<std::uint32_t> {
    if (bit_pos + nbits > asc.size() * 8U) {
      return std::nullopt;
    }
    std::uint32_t val = 0;
    for (std::size_t i = 0; i < nbits; ++i) {
      const std::size_t byte_idx = (bit_pos + i) / 8U;
      const std::size_t bit_idx = 7U - ((bit_pos + i) % 8U);
      val = (val << 1U) | static_cast<std::uint32_t>((asc[byte_idx] >> bit_idx) & 1U);
    }
    bit_pos += nbits;
    return val;
  };

  std::size_t pos = 0;
  auto obj_type = read_bits(pos, 5);
  if (!obj_type) return;
  if (*obj_type == 31U) {
    if (!read_bits(pos, 6)) return;
  }
  auto freq_idx = read_bits(pos, 4);
  if (!freq_idx) return;
  std::uint32_t parsed_sr = 0;
  if (*freq_idx == 15U) {
    auto explicit_sr = read_bits(pos, 24);
    if (!explicit_sr) return;
    parsed_sr = *explicit_sr;
  } else if (*freq_idx < kAacSampleRates.size()) {
    parsed_sr = kAacSampleRates[*freq_idx];
  }
  auto ch_cfg = read_bits(pos, 4);
  if (!ch_cfg) return;
  std::uint32_t parsed_ch = 0;
  if (*ch_cfg >= 1U && *ch_cfg <= 6U) {
    parsed_ch = *ch_cfg;
  } else if (*ch_cfg == 7U) {
    parsed_ch = 8U;
  }

  if (sample_rate == 0 && parsed_sr > 0) {
    sample_rate = parsed_sr;
  }
  if (channels == 0 && parsed_ch > 0) {
    channels = parsed_ch;
  }
}

// 若调用方未提供 AAC ASC，按 AAC-LC (objectType=2) 合成最小 2 字节 ASC。
std::vector<std::uint8_t> synthesize_aac_lc_asc(std::uint32_t sample_rate,
                                                std::uint32_t channels) {
  static constexpr std::array<std::uint32_t, 13> kAacSampleRates = {
      96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};
  std::uint32_t freq_idx = 3;  // 默认 48000
  for (std::uint32_t i = 0; i < kAacSampleRates.size(); ++i) {
    if (kAacSampleRates[i] == sample_rate) {
      freq_idx = i;
      break;
    }
  }
  std::uint32_t ch_cfg = channels;
  if (channels == 8U) {
    ch_cfg = 7U;
  } else if (channels > 6U) {
    ch_cfg = 0U;
  }
  constexpr std::uint32_t kAacLcObjectType = 2U;
  const std::uint8_t b0 =
      static_cast<std::uint8_t>((kAacLcObjectType << 3U) | ((freq_idx >> 1U) & 0x07U));
  const std::uint8_t b1 =
      static_cast<std::uint8_t>(((freq_idx & 0x01U) << 7U) | ((ch_cfg & 0x0FU) << 3U));
  return {b0, b1};
}

// 构造 MF AAC 解码器所需的 MF_MT_USER_DATA：12 字节 HEAACWAVEINFO 尾字段 + AudioSpecificConfig。
std::vector<std::uint8_t> build_mf_aac_user_data(std::span<const std::uint8_t> asc) {
  std::vector<std::uint8_t> user_data(12U + asc.size(), 0U);
  // wPayloadType = 0 (raw AAC frames)
  user_data[0] = 0x00;
  user_data[1] = 0x00;
  // wAudioProfileLevelIndication = 0xFE (unspecified)
  user_data[2] = 0xFE;
  user_data[3] = 0x00;
  // wStructType = 0, wReserved1 = 0, dwReserved2 = 0 (bytes 4..11 already 0)
  if (!asc.empty()) {
    std::memcpy(user_data.data() + 12U, asc.data(), asc.size());
  }
  return user_data;
}

// 将裸 34 字节 FLAC STREAMINFO 包装为标准 "fLaC" + 最后元数据块头 + STREAMINFO（42 字节）。
std::vector<std::uint8_t> wrap_flac_streaminfo_if_raw(std::span<const std::uint8_t> extra) {
  if (extra.size() == 34U && !(extra[0] == 'f' && extra[1] == 'L' && extra[2] == 'a' && extra[3] == 'C')) {
    std::vector<std::uint8_t> out;
    out.reserve(42U);
    out.push_back('f');
    out.push_back('L');
    out.push_back('a');
    out.push_back('C');
    // is_last = 1 (0x80), type = STREAMINFO (0), length = 34 (0x000022)
    out.push_back(0x80U);
    out.push_back(0x00U);
    out.push_back(0x00U);
    out.push_back(0x22U);
    out.insert(out.end(), extra.begin(), extra.end());
    return out;
  }
  return std::vector<std::uint8_t>(extra.begin(), extra.end());
}

// 将交错样本转换为平面 float32。
bool convert_interleaved_to_planar(const std::uint8_t* src, std::size_t src_bytes,
                                   bool is_float, std::uint32_t bits_per_sample,
                                   std::uint32_t channels, float* dst_planar,
                                   std::size_t& out_frames) noexcept {
  if (channels == 0 || bits_per_sample == 0 || (bits_per_sample % 8U) != 0) {
    return false;
  }
  const std::size_t bps = bits_per_sample / 8U;
  const std::size_t frame_bytes = bps * static_cast<std::size_t>(channels);
  if (frame_bytes == 0) {
    return false;
  }
  const std::size_t frames = src_bytes / frame_bytes;
  out_frames = frames;
  if (frames == 0) {
    return true;
  }

  if (is_float && bits_per_sample == 32U) {
    for (std::size_t f = 0; f < frames; ++f) {
      const std::uint8_t* frame_ptr = src + f * frame_bytes;
      for (std::uint32_t ch = 0; ch < channels; ++ch) {
        dst_planar[static_cast<std::size_t>(ch) * frames + f] =
            read_le_f32(frame_ptr + static_cast<std::size_t>(ch) * 4U);
      }
    }
    return true;
  }

  if (!is_float && bits_per_sample == 8U) {
    constexpr float kInv128 = 1.0F / 128.0F;
    for (std::size_t f = 0; f < frames; ++f) {
      const std::uint8_t* frame_ptr = src + f * frame_bytes;
      for (std::uint32_t ch = 0; ch < channels; ++ch) {
        dst_planar[static_cast<std::size_t>(ch) * frames + f] =
            (static_cast<float>(frame_ptr[ch]) - 128.0F) * kInv128;
      }
    }
    return true;
  }

  if (!is_float && bits_per_sample == 16U) {
    constexpr float kInv32768 = 1.0F / 32768.0F;
    for (std::size_t f = 0; f < frames; ++f) {
      const std::uint8_t* frame_ptr = src + f * frame_bytes;
      for (std::uint32_t ch = 0; ch < channels; ++ch) {
        dst_planar[static_cast<std::size_t>(ch) * frames + f] =
            static_cast<float>(read_le_i16(frame_ptr + static_cast<std::size_t>(ch) * 2U)) *
            kInv32768;
      }
    }
    return true;
  }

  if (!is_float && bits_per_sample == 24U) {
    constexpr float kInv8388608 = 1.0F / 8388608.0F;
    for (std::size_t f = 0; f < frames; ++f) {
      const std::uint8_t* frame_ptr = src + f * frame_bytes;
      for (std::uint32_t ch = 0; ch < channels; ++ch) {
        dst_planar[static_cast<std::size_t>(ch) * frames + f] =
            static_cast<float>(read_le_i24(frame_ptr + static_cast<std::size_t>(ch) * 3U)) *
            kInv8388608;
      }
    }
    return true;
  }

  if (!is_float && bits_per_sample == 32U) {
    constexpr double kInv2147483648 = 1.0 / 2147483648.0;
    for (std::size_t f = 0; f < frames; ++f) {
      const std::uint8_t* frame_ptr = src + f * frame_bytes;
      for (std::uint32_t ch = 0; ch < channels; ++ch) {
        dst_planar[static_cast<std::size_t>(ch) * frames + f] = static_cast<float>(
            static_cast<double>(read_le_i32(frame_ptr + static_cast<std::size_t>(ch) * 4U)) *
            kInv2147483648);
      }
    }
    return true;
  }

  return false;
}

}  // namespace

class MfAudioDecoder::Impl {
 public:
  Impl() = default;
  ~Impl() { reset_session(); }

  core::Status configure(const hal::AudioDecoderConfig& config) {
    if (config.codec.empty()) {
      return ErrorCode::invalid_argument;
    }

    reset_session();

    // 1. 轻量直通 PCM 路径：无需 MF MFT，直接零开销转换并保留完整声道布局。
    const PcmCodec pcm = parse_pcm_codec(config.codec);
    if (pcm != PcmCodec::none) {
      if (config.sample_rate == 0 || config.channel_count == 0 || config.channel_count > 32U) {
        return ErrorCode::invalid_argument;
      }
      pcm_codec_ = pcm;
      out_sample_rate_ = config.sample_rate;
      out_channels_ = config.channel_count;
      out_channel_layout_ = resolve_configured_layout(config.channel_count, config.channel_layout);
      initial_padding_remaining_ =
          config.initial_padding > 0 ? static_cast<std::uint32_t>(config.initial_padding) : 0U;
      configured_ = true;
      return {};
    }

    // 2. Windows Media Foundation 音频解码 MFT 路径。
    const std::optional<GUID> subtype_opt = mf_subtype_from_codec(config.codec);
    if (!subtype_opt.has_value()) {
      return ErrorCode::unsupported_format;
    }

    ComScope com;
    if (!com.ok()) {
      return ErrorCode::decode_failed;
    }
    if (!mf_scope_.acquire()) {
      return ErrorCode::decode_failed;
    }

    std::vector<std::uint8_t> extradata = concat_parameter_sets(config.parameter_sets);
    std::uint32_t sample_rate = config.sample_rate;
    std::uint32_t channel_count = config.channel_count;

    const bool is_aac = (config.codec == "aac");
    const bool is_flac = (config.codec == "flac");
    const bool is_mp3 = (config.codec == "mp3" || config.codec == "mp3float");

    if (is_aac) {
      if (!extradata.empty()) {
        parse_aac_asc(extradata, sample_rate, channel_count);
      } else if (sample_rate > 0 && channel_count > 0) {
        extradata = synthesize_aac_lc_asc(sample_rate, channel_count);
      }
    }

    if (channel_count == 0 && config.channel_layout.valid()) {
      channel_count = config.channel_layout.channels;
    }

    configured_layout_ = resolve_configured_layout(channel_count, config.channel_layout);

    MFT_REGISTER_TYPE_INFO in_reg_type{};
    in_reg_type.guidMajorType = MFMediaType_Audio;
    in_reg_type.guidSubtype = *subtype_opt;

    IMFActivate** activates = nullptr;
    UINT32 activate_count = 0;
    const HRESULT enum_hr = MFTEnumEx(
        MFT_CATEGORY_AUDIO_DECODER,
        MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
        &in_reg_type, nullptr, &activates, &activate_count);

    auto release_activates = [&]() noexcept {
      if (activates != nullptr) {
        for (UINT32 i = 0; i < activate_count; ++i) {
          if (activates[i] != nullptr) {
            activates[i]->Release();
          }
        }
        CoTaskMemFree(activates);
        activates = nullptr;
        activate_count = 0;
      }
    };

    if (FAILED(enum_hr) || activate_count == 0 || activates == nullptr) {
      release_activates();
      reset_session();
      return ErrorCode::unsupported_format;
    }

    // 依次尝试已注册 MFT，直到成功配置输入与输出媒体类型。
    bool activated = false;
    for (UINT32 i = 0; i < activate_count; ++i) {
      if (activates[i] == nullptr) {
        continue;
      }
      ComPtr<IMFTransform> candidate;
      if (FAILED(activates[i]->ActivateObject(IID_PPV_ARGS(candidate.put()))) || !candidate) {
        continue;
      }

      DWORD in_id = 0;
      DWORD out_id = 0;
      const HRESULT id_hr = candidate->GetStreamIDs(1, &in_id, 1, &out_id);
      if (id_hr == E_NOTIMPL) {
        in_id = 0;
        out_id = 0;
      } else if (FAILED(id_hr)) {
        continue;
      }

      // 构造输入 IMFMediaType（FLAC 若原始 STREAMINFO 失败，尝试带 "fLaC" 头的版本）。
      bool input_ok = false;
      const int max_attempts = (is_flac && !extradata.empty()) ? 2 : 1;
      for (int attempt = 0; attempt < max_attempts; ++attempt) {
        ComPtr<IMFMediaType> in_type;
        if (FAILED(MFCreateMediaType(in_type.put())) || !in_type) {
          break;
        }
        (void)in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        (void)in_type->SetGUID(MF_MT_SUBTYPE, *subtype_opt);

        const std::uint32_t eff_sr = sample_rate > 0 ? sample_rate : (is_mp3 ? 44100U : 0U);
        const std::uint32_t eff_ch = channel_count > 0 ? channel_count : (is_mp3 ? 2U : 0U);

        if (eff_sr > 0) {
          (void)in_type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, eff_sr);
        }
        if (eff_ch > 0) {
          (void)in_type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, eff_ch);
          const std::uint64_t mask =
              configured_layout_.valid()
                  ? configured_layout_.effective_mask()
                  : ChannelLayout::default_for_channels(eff_ch).effective_mask();
          if (mask != 0) {
            (void)in_type->SetUINT32(MF_MT_AUDIO_CHANNEL_MASK, static_cast<UINT32>(mask));
          }
        }
        if (config.bit_rate > 0) {
          (void)in_type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, config.bit_rate / 8U);
        } else if (is_mp3) {
          (void)in_type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 16000U);
        }
        if (config.block_align > 0) {
          (void)in_type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, config.block_align);
        } else if (is_mp3) {
          (void)in_type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 1U);
        }
        if (config.bits_per_coded_sample > 0) {
          (void)in_type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, config.bits_per_coded_sample);
        }

        if (is_aac) {
          (void)in_type->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0U);
          (void)in_type->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0xFEU);
          const std::vector<std::uint8_t> user_data = build_mf_aac_user_data(extradata);
          (void)in_type->SetBlob(MF_MT_USER_DATA, user_data.data(),
                                 static_cast<UINT32>(user_data.size()));
        } else if (is_flac && !extradata.empty()) {
          if (attempt == 0) {
            (void)in_type->SetBlob(MF_MT_USER_DATA, extradata.data(),
                                   static_cast<UINT32>(extradata.size()));
          } else {
            const std::vector<std::uint8_t> wrapped = wrap_flac_streaminfo_if_raw(extradata);
            (void)in_type->SetBlob(MF_MT_USER_DATA, wrapped.data(),
                                   static_cast<UINT32>(wrapped.size()));
          }
        } else if (!extradata.empty()) {
          (void)in_type->SetBlob(MF_MT_USER_DATA, extradata.data(),
                                 static_cast<UINT32>(extradata.size()));
        }

        if (SUCCEEDED(candidate->SetInputType(in_id, in_type.get(), 0))) {
          input_ok = true;
          break;
        }
      }

      if (!input_ok) {
        continue;
      }

      mft_ = std::move(candidate);
      in_stream_id_ = in_id;
      out_stream_id_ = out_id;
      requested_sample_rate_ = sample_rate;
      requested_channels_ = channel_count;

      if (!negotiate_output_type()) {
        mft_.reset();
        continue;
      }

      (void)mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
      (void)mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
      activated = true;
      break;
    }

    release_activates();

    if (!activated) {
      reset_session();
      return ErrorCode::unsupported_format;
    }

    initial_padding_remaining_ =
        config.initial_padding > 0 ? static_cast<std::uint32_t>(config.initial_padding) : 0U;
    configured_ = true;
    return {};
  }

  core::Status submit_packet(const hal::EncodedPacket& packet) {
    if (!configured_) {
      return ErrorCode::not_ready;
    }
    if (packet.data.empty() || packet.kind != hal::StreamKind::audio) {
      return ErrorCode::invalid_argument;
    }
    if (packet.data.size() > static_cast<std::size_t>(std::numeric_limits<DWORD>::max())) {
      return ErrorCode::invalid_argument;
    }

    PendingPacket pending;
    pending.data = packet.data;
    pending.owner = packet.owner;
    if (!pending.owner) {
      // 调用方未提供 owner 时，拷贝一份以保证异步取帧期间字节有效。
      auto owned = std::make_shared<std::vector<std::uint8_t>>(packet.data.begin(), packet.data.end());
      pending.data = std::span<const std::uint8_t>(owned->data(), owned->size());
      pending.owner = std::move(owned);
    }
    pending.pts = packet.pts;
    pending.is_discard = packet.is_discard;
    for (const hal::SideDataEntry& entry : packet.side_data) {
      if (entry.type == hal::SideDataType::skip_samples && entry.data.size() >= 10U) {
        pending.skip_samples = read_le_u32(entry.data.data());
        pending.discard_padding = read_le_u32(entry.data.data() + 4U);
        pending.has_skip_side_data = true;
        break;
      }
    }
    packet_queue_.push_back(std::move(pending));
    return {};
  }

  core::Status signal_end_of_stream() {
    if (!configured_) {
      return ErrorCode::not_ready;
    }
    eos_signaled_ = true;
    return {};
  }

  core::Expected<hal::AudioDecodedBlock> retrieve(const core::TokenContext& context) {
    if (!configured_) {
      return ErrorCode::not_ready;
    }
    if (context.cancelled()) {
      return ErrorCode::cancelled;
    }

    if (pcm_codec_ != PcmCodec::none) {
      return retrieve_pcm();
    }

    ComScope com;
    if (!com.ok()) {
      return ErrorCode::decode_failed;
    }

    for (;;) {
      if (!output_queue_.empty()) {
        hal::AudioDecodedBlock block = std::move(output_queue_.front());
        output_queue_.pop_front();
        return block;
      }

      // 先尝试排空 MFT 中已有输出。
      const core::Status drained = drain_mft_output();
      if (!drained.ok()) {
        return drained.error();
      }
      if (!output_queue_.empty()) {
        continue;
      }

      // 若还有待解码输入包，送入 MFT。
      if (!packet_queue_.empty()) {
        PendingPacket pkt = std::move(packet_queue_.front());
        packet_queue_.pop_front();
        const core::Status sent = feed_packet_to_mft(pkt);
        if (!sent.ok()) {
          return sent.error();
        }
        continue;
      }

      // 输入包全部送完后，如已收到 EOS 则触发 MFT_MESSAGE_COMMAND_DRAIN 排空尾帧。
      if (eos_signaled_) {
        if (!eos_drained_) {
          (void)mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
          (void)mft_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
          eos_drained_ = true;
          const core::Status tail = drain_mft_output();
          if (!tail.ok()) {
            return tail.error();
          }
          if (!output_queue_.empty()) {
            continue;
          }
        }
        return ErrorCode::container_eof;
      }

      return ErrorCode::not_ready;
    }
  }

  core::Status flush() {
    if (!configured_) {
      return {};
    }
    packet_queue_.clear();
    output_queue_.clear();
    in_flight_meta_.clear();
    eos_signaled_ = false;
    eos_drained_ = false;
    initial_padding_remaining_ = 0;
    pending_skip_samples_ = 0;
    has_emitted_any_ = false;
    next_fallback_pts_ns_ = 0;
    has_fallback_pts_ = false;

    if (mft_) {
      ComScope com;
      if (com.ok()) {
        (void)mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        (void)mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
      }
    }
    return {};
  }

 private:
  struct PendingPacket {
    std::span<const std::uint8_t> data;
    std::shared_ptr<const void> owner;
    std::chrono::nanoseconds pts{0};
    bool is_discard = false;
    bool has_skip_side_data = false;
    std::uint32_t skip_samples = 0;
    std::uint32_t discard_padding = 0;
  };

  struct PacketMeta {
    LONGLONG pts_hns = 0;
    std::chrono::nanoseconds pts_ns{0};
    bool is_discard = false;
    bool has_skip_side_data = false;
    std::uint32_t skip_samples = 0;
    std::uint32_t discard_padding = 0;
  };

  static ChannelLayout resolve_configured_layout(std::uint32_t channels,
                                                 ChannelLayout layout) noexcept {
    if (layout.valid()) {
      if (channels == 0 || layout.channels == channels) {
        return ChannelLayout{layout.channels, layout.effective_mask()};
      }
    }
    if (channels > 0) {
      return ChannelLayout::default_for_channels(channels);
    }
    return ChannelLayout{};
  }

  void reset_session() noexcept {
    packet_queue_.clear();
    output_queue_.clear();
    in_flight_meta_.clear();
    {
      ComScope com;
      (void)com;
      mft_.reset();
    }
    mf_scope_.release();
    pcm_codec_ = PcmCodec::none;
    in_stream_id_ = 0;
    out_stream_id_ = 0;
    out_stream_info_ = {};
    requested_sample_rate_ = 0;
    requested_channels_ = 0;
    configured_layout_ = {};
    out_is_float_ = true;
    out_bits_per_sample_ = 32;
    out_sample_rate_ = 0;
    out_channels_ = 0;
    out_channel_layout_ = {};
    pool_.reset();
    pool_capacity_bytes_ = 0;
    configured_ = false;
    eos_signaled_ = false;
    eos_drained_ = false;
    initial_padding_remaining_ = 0;
    pending_skip_samples_ = 0;
    has_emitted_any_ = false;
    next_fallback_pts_ns_ = 0;
    has_fallback_pts_ = false;
  }

  bool negotiate_output_type() {
    if (!mft_) {
      return false;
    }

    ComPtr<IMFMediaType> best_type;
    int best_score = -1;

    for (DWORD idx = 0;; ++idx) {
      ComPtr<IMFMediaType> avail;
      const HRESULT hr = mft_->GetOutputAvailableType(out_stream_id_, idx, avail.put());
      if (hr == MF_E_NO_MORE_TYPES) {
        break;
      }
      if (FAILED(hr) || !avail) {
        break;
      }

      GUID major{};
      GUID sub{};
      if (FAILED(avail->GetGUID(MF_MT_MAJOR_TYPE, &major)) || major != MFMediaType_Audio) {
        continue;
      }
      if (FAILED(avail->GetGUID(MF_MT_SUBTYPE, &sub))) {
        continue;
      }

      UINT32 bps = 0;
      (void)avail->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bps);
      UINT32 sr = 0;
      (void)avail->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
      UINT32 ch = 0;
      (void)avail->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);

      int score = -1;
      if (sub == MFAudioFormat_Float && (bps == 32U || bps == 0U)) {
        score = 1000;
      } else if (sub == MFAudioFormat_PCM && (bps == 32U || bps == 24U || bps == 16U || bps == 8U)) {
        score = 500 + static_cast<int>(bps);
      } else {
        continue;
      }

      if (requested_channels_ > 0 && ch == requested_channels_) {
        score += 100;
      }
      if (requested_sample_rate_ > 0 && sr == requested_sample_rate_) {
        score += 50;
      }

      if (score > best_score) {
        best_score = score;
        best_type = std::move(avail);
      }
    }

    if (!best_type) {
      return false;
    }

    if (FAILED(mft_->SetOutputType(out_stream_id_, best_type.get(), 0))) {
      return false;
    }

    ComPtr<IMFMediaType> current;
    if (FAILED(mft_->GetOutputCurrentType(out_stream_id_, current.put())) || !current) {
      current = std::move(best_type);
    }

    GUID sub{};
    if (FAILED(current->GetGUID(MF_MT_SUBTYPE, &sub))) {
      return false;
    }
    out_is_float_ = (sub == MFAudioFormat_Float);

    UINT32 bps = 0;
    if (FAILED(current->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bps)) || bps == 0) {
      bps = out_is_float_ ? 32U : 16U;
    }
    out_bits_per_sample_ = bps;

    UINT32 sr = 0;
    if (SUCCEEDED(current->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr)) && sr > 0) {
      out_sample_rate_ = sr;
    } else if (requested_sample_rate_ > 0) {
      out_sample_rate_ = requested_sample_rate_;
    }

    UINT32 ch = 0;
    if (SUCCEEDED(current->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch)) && ch > 0) {
      out_channels_ = ch;
    } else if (requested_channels_ > 0) {
      out_channels_ = requested_channels_;
    }

    UINT32 mask = 0;
    const bool has_mask = SUCCEEDED(current->GetUINT32(MF_MT_AUDIO_CHANNEL_MASK, &mask)) && mask != 0;
    if (has_mask && static_cast<std::uint32_t>(std::popcount(mask)) == out_channels_) {
      out_channel_layout_ = ChannelLayout{out_channels_, static_cast<std::uint64_t>(mask)};
    } else if (configured_layout_.valid() && configured_layout_.channels == out_channels_) {
      out_channel_layout_ = ChannelLayout{out_channels_, configured_layout_.effective_mask()};
    } else {
      out_channel_layout_ = ChannelLayout::default_for_channels(out_channels_);
    }

    out_stream_info_ = {};
    (void)mft_->GetOutputStreamInfo(out_stream_id_, &out_stream_info_);
    return out_sample_rate_ > 0 && out_channels_ > 0;
  }

  core::Status feed_packet_to_mft(const PendingPacket& pkt) {
    ComPtr<IMFSample> sample;
    if (FAILED(MFCreateSample(sample.put())) || !sample) {
      return ErrorCode::decode_failed;
    }

    ComPtr<IMFMediaBuffer> buffer;
    if (FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(pkt.data.size()), buffer.put())) || !buffer) {
      return ErrorCode::decode_failed;
    }

    BYTE* dst = nullptr;
    if (FAILED(buffer->Lock(&dst, nullptr, nullptr)) || dst == nullptr) {
      return ErrorCode::decode_failed;
    }
    std::memcpy(dst, pkt.data.data(), pkt.data.size());
    (void)buffer->Unlock();
    (void)buffer->SetCurrentLength(static_cast<DWORD>(pkt.data.size()));
    if (FAILED(sample->AddBuffer(buffer.get()))) {
      return ErrorCode::decode_failed;
    }

    const LONGLONG pts_hns = static_cast<LONGLONG>(pkt.pts.count() / 100LL);
    (void)sample->SetSampleTime(pts_hns);

    PacketMeta meta;
    meta.pts_hns = pts_hns;
    meta.pts_ns = pkt.pts;
    meta.is_discard = pkt.is_discard;
    meta.has_skip_side_data = pkt.has_skip_side_data;
    meta.skip_samples = pkt.skip_samples;
    meta.discard_padding = pkt.discard_padding;

    for (int retry = 0; retry < 4; ++retry) {
      const HRESULT hr = mft_->ProcessInput(in_stream_id_, sample.get(), 0);
      if (SUCCEEDED(hr)) {
        in_flight_meta_.push_back(meta);
        if (!has_fallback_pts_) {
          next_fallback_pts_ns_ = pkt.pts.count();
          has_fallback_pts_ = true;
        }
        return {};
      }
      if (hr == MF_E_NOTACCEPTING) {
        const core::Status drained = drain_mft_output();
        if (!drained.ok()) {
          return drained;
        }
        continue;
      }
      return ErrorCode::decode_failed;
    }
    return ErrorCode::decode_failed;
  }

  core::Status drain_mft_output() {
    if (!mft_) {
      return ErrorCode::not_ready;
    }

    const bool mft_provides_samples =
        (out_stream_info_.dwFlags &
         (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;

    for (;;) {
      MFT_OUTPUT_DATA_BUFFER out_buf{};
      out_buf.dwStreamID = out_stream_id_;
      ComPtr<IMFSample> caller_sample;

      if (!mft_provides_samples) {
        if (FAILED(MFCreateSample(caller_sample.put())) || !caller_sample) {
          return ErrorCode::decode_failed;
        }
        const DWORD min_bytes = std::max<DWORD>(out_stream_info_.cbSize, 65536U);
        ComPtr<IMFMediaBuffer> buf;
        HRESULT buf_hr = E_FAIL;
        if (out_stream_info_.cbAlignment > 1U) {
          buf_hr = MFCreateAlignedMemoryBuffer(min_bytes, out_stream_info_.cbAlignment - 1U, buf.put());
        } else {
          buf_hr = MFCreateMemoryBuffer(min_bytes, buf.put());
        }
        if (FAILED(buf_hr) || !buf) {
          return ErrorCode::decode_failed;
        }
        if (FAILED(caller_sample->AddBuffer(buf.get()))) {
          return ErrorCode::decode_failed;
        }
        out_buf.pSample = caller_sample.get();
      }

      DWORD status = 0;
      const HRESULT hr = mft_->ProcessOutput(0, 1, &out_buf, &status);

      // 无论成功或失败都需释放 MFT 返回的集合事件。
      if (out_buf.pEvents != nullptr) {
        out_buf.pEvents->Release();
        out_buf.pEvents = nullptr;
      }

      // 若由 MFT 分配样本，用 ComPtr 接管其引用确保异常/早退不泄漏。
      ComPtr<IMFSample> mft_owned_sample;
      if (mft_provides_samples && out_buf.pSample != nullptr) {
        mft_owned_sample.reset(out_buf.pSample);
      }

      if (hr == MF_E_TRANSFORM_STREAM_CHANGE ||
          (SUCCEEDED(hr) && (status & MFT_PROCESS_OUTPUT_STATUS_NEW_STREAMS) != 0)) {
        if (!negotiate_output_type()) {
          return ErrorCode::decode_failed;
        }
        continue;
      }

      if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
        return {};
      }

      if (FAILED(hr)) {
        return ErrorCode::decode_failed;
      }

      IMFSample* produced = mft_provides_samples ? mft_owned_sample.get() : caller_sample.get();
      if (produced == nullptr) {
        continue;
      }

      DWORD buffer_count = 0;
      if (FAILED(produced->GetBufferCount(&buffer_count)) || buffer_count == 0) {
        continue;
      }

      ComPtr<IMFMediaBuffer> contiguous;
      if (FAILED(produced->ConvertToContiguousBuffer(contiguous.put())) || !contiguous) {
        return ErrorCode::decode_failed;
      }

      BYTE* raw_ptr = nullptr;
      DWORD raw_len = 0;
      if (FAILED(contiguous->Lock(&raw_ptr, nullptr, &raw_len))) {
        return ErrorCode::decode_failed;
      }

      LONGLONG sample_hns = 0;
      const bool has_ts = SUCCEEDED(produced->GetSampleTime(&sample_hns));
      const core::Status pushed =
          push_decoded_bytes(raw_ptr, static_cast<std::size_t>(raw_len), out_is_float_,
                             out_bits_per_sample_, has_ts, sample_hns);
      (void)contiguous->Unlock();
      if (!pushed.ok()) {
        return pushed;
      }
    }
  }

  PacketMeta pop_matching_meta(bool has_ts, LONGLONG sample_hns) noexcept {
    if (in_flight_meta_.empty()) {
      PacketMeta empty{};
      empty.pts_hns = sample_hns;
      empty.pts_ns = std::chrono::nanoseconds{has_ts ? sample_hns * 100LL : next_fallback_pts_ns_};
      return empty;
    }

    if (has_ts) {
      // 优先精确匹配时间戳（允许 ±100ns 舍入容差），避免丢失早期丢弃帧对应关系。
      for (std::size_t i = 0; i < in_flight_meta_.size(); ++i) {
        const LONGLONG diff = in_flight_meta_[i].pts_hns - sample_hns;
        if (diff >= -1 && diff <= 1) {
          PacketMeta matched = in_flight_meta_[i];
          in_flight_meta_.erase(in_flight_meta_.begin(),
                                in_flight_meta_.begin() + static_cast<std::ptrdiff_t>(i + 1));
          return matched;
        }
      }
    }

    PacketMeta front = in_flight_meta_.front();
    in_flight_meta_.pop_front();
    return front;
  }

  core::Status push_decoded_bytes(const std::uint8_t* raw_ptr, std::size_t raw_len, bool is_float,
                                  std::uint32_t bits_per_sample, bool has_ts, LONGLONG sample_hns) {
    if (raw_ptr == nullptr || raw_len == 0) {
      return {};
    }
    const std::size_t frame_bytes =
        static_cast<std::size_t>(bits_per_sample / 8U) * static_cast<std::size_t>(out_channels_);
    if (frame_bytes == 0) {
      return ErrorCode::decode_failed;
    }
    const std::size_t raw_frames = raw_len / frame_bytes;
    if (raw_frames == 0) {
      return {};
    }

    const PacketMeta meta = pop_matching_meta(has_ts, sample_hns);

    // 确定该块原始 PTS。
    std::int64_t block_pts_ns = 0;
    if (has_ts) {
      block_pts_ns = static_cast<std::int64_t>(sample_hns) * 100LL;
      // 若与对应包精确匹配（仅因 /100 截断产生 <100ns 差异），保留原始 ns 精度。
      if (std::abs(meta.pts_ns.count() - block_pts_ns) < 100LL) {
        block_pts_ns = meta.pts_ns.count();
      }
    } else if (has_fallback_pts_) {
      block_pts_ns = next_fallback_pts_ns_;
    } else {
      block_pts_ns = meta.pts_ns.count();
    }
    next_fallback_pts_ns_ = block_pts_ns + samples_to_ns(static_cast<std::int64_t>(raw_frames), out_sample_rate_);
    has_fallback_pts_ = true;

    if (meta.is_discard) {
      return {};
    }

    // 处理 initial_padding 与包级 SideDataType::skip_samples（避免首包重复裁剪）。
    if (meta.has_skip_side_data && meta.skip_samples > 0) {
      if (!has_emitted_any_ && initial_padding_remaining_ > 0) {
        pending_skip_samples_ += std::max(meta.skip_samples, initial_padding_remaining_);
        initial_padding_remaining_ = 0;
      } else {
        pending_skip_samples_ += meta.skip_samples;
      }
    } else if (!has_emitted_any_ && initial_padding_remaining_ > 0) {
      pending_skip_samples_ += initial_padding_remaining_;
      initial_padding_remaining_ = 0;
    }

    const std::size_t trim_front = std::min<std::size_t>(pending_skip_samples_, raw_frames);
    pending_skip_samples_ -= static_cast<std::uint32_t>(trim_front);

    const std::size_t remaining_after_front = raw_frames - trim_front;
    const std::size_t trim_back = std::min<std::size_t>(meta.discard_padding, remaining_after_front);
    const std::size_t kept_frames = remaining_after_front - trim_back;

    if (kept_frames == 0) {
      return {};
    }

    const std::uint8_t* kept_src = raw_ptr + trim_front * frame_bytes;
    const std::size_t kept_src_bytes = kept_frames * frame_bytes;

    const std::size_t required_bytes =
        static_cast<std::size_t>(out_channels_) * kept_frames * sizeof(float);
    if (!pool_ || pool_capacity_bytes_ < required_bytes) {
      pool_capacity_bytes_ = required_bytes;
      pool_ = std::make_unique<core::FrameBufferPool>(core::byte_buffer_traits(pool_capacity_bytes_));
    }

    core::BufferHandle handle = pool_->acquire();
    if (!handle.valid()) {
      return ErrorCode::decode_failed;
    }

    std::size_t converted_frames = 0;
    if (!convert_interleaved_to_planar(kept_src, kept_src_bytes, is_float, bits_per_sample,
                                       out_channels_, handle.as<float>(), converted_frames)) {
      return ErrorCode::decode_failed;
    }

    hal::AudioDecodedBlock block;
    block.samples = core::FrameRef(std::move(handle));
    block.sample_rate = out_sample_rate_;
    block.channel_count = out_channels_;
    block.channel_layout = out_channel_layout_;
    block.frame_count = converted_frames;
    block.pts = std::chrono::nanoseconds{
        block_pts_ns + samples_to_ns(static_cast<std::int64_t>(trim_front), out_sample_rate_)};

    has_emitted_any_ = true;
    output_queue_.push_back(std::move(block));
    return {};
  }

  core::Expected<hal::AudioDecodedBlock> retrieve_pcm() {
    for (;;) {
      if (!output_queue_.empty()) {
        hal::AudioDecodedBlock block = std::move(output_queue_.front());
        output_queue_.pop_front();
        return block;
      }
      if (packet_queue_.empty()) {
        return eos_signaled_ ? ErrorCode::container_eof : ErrorCode::not_ready;
      }

      PendingPacket pkt = std::move(packet_queue_.front());
      packet_queue_.pop_front();

      PacketMeta meta;
      meta.pts_hns = static_cast<LONGLONG>(pkt.pts.count() / 100LL);
      meta.pts_ns = pkt.pts;
      meta.is_discard = pkt.is_discard;
      meta.has_skip_side_data = pkt.has_skip_side_data;
      meta.skip_samples = pkt.skip_samples;
      meta.discard_padding = pkt.discard_padding;
      in_flight_meta_.push_back(meta);

      const bool is_float = (pcm_codec_ == PcmCodec::f32le);
      const std::uint32_t bps = static_cast<std::uint32_t>(pcm_bytes_per_sample(pcm_codec_) * 8U);
      const core::Status pushed = push_decoded_bytes(pkt.data.data(), pkt.data.size(), is_float,
                                                     bps, true, meta.pts_hns);
      if (!pushed.ok()) {
        return pushed.error();
      }
    }
  }

  // mf_scope_ 声明在所有 COM 指针之前，确保 MFShutdown 晚于所有 MFT 释放。
  MfRuntimeScope mf_scope_;
  ComPtr<IMFTransform> mft_;
  PcmCodec pcm_codec_ = PcmCodec::none;
  DWORD in_stream_id_ = 0;
  DWORD out_stream_id_ = 0;
  MFT_OUTPUT_STREAM_INFO out_stream_info_{};

  std::uint32_t requested_sample_rate_ = 0;
  std::uint32_t requested_channels_ = 0;
  ChannelLayout configured_layout_{};

  bool out_is_float_ = true;
  std::uint32_t out_bits_per_sample_ = 32;
  std::uint32_t out_sample_rate_ = 0;
  std::uint32_t out_channels_ = 0;
  ChannelLayout out_channel_layout_{};

  std::deque<PendingPacket> packet_queue_;
  std::deque<PacketMeta> in_flight_meta_;
  std::deque<hal::AudioDecodedBlock> output_queue_;

  std::unique_ptr<core::FrameBufferPool> pool_;
  std::size_t pool_capacity_bytes_ = 0;

  bool configured_ = false;
  bool eos_signaled_ = false;
  bool eos_drained_ = false;
  std::uint32_t initial_padding_remaining_ = 0;
  std::uint32_t pending_skip_samples_ = 0;
  bool has_emitted_any_ = false;
  std::int64_t next_fallback_pts_ns_ = 0;
  bool has_fallback_pts_ = false;
};

MfAudioDecoder::MfAudioDecoder() : impl_(std::make_unique<Impl>()) {}
MfAudioDecoder::~MfAudioDecoder() = default;

hal::AudioDecoderCapabilities MfAudioDecoder::query_capabilities() const noexcept {
  return hal::AudioDecoderCapabilities{kWindowsMfAudioDecoderName, true};
}

core::Status MfAudioDecoder::configure(const hal::AudioDecoderConfig& config) {
  return impl_->configure(config);
}

core::Status MfAudioDecoder::submit_packet(const hal::EncodedPacket& packet) {
  return impl_->submit_packet(packet);
}

core::Task<core::Expected<hal::AudioDecodedBlock>> MfAudioDecoder::retrieve(
    const core::TokenContext& context) {
  co_return impl_->retrieve(context);
}

core::Status MfAudioDecoder::signal_end_of_stream() { return impl_->signal_end_of_stream(); }

core::Status MfAudioDecoder::flush() { return impl_->flush(); }

}  // namespace yacut::platform::windows
