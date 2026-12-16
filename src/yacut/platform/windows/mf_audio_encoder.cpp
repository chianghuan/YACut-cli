// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/windows/mf_audio_encoder.hpp"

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
#include <utility>
#include <vector>

#include "yacut/core/audio_layout.hpp"

namespace yacut::platform::windows {
namespace {

using core::ChannelLayout;
using core::ErrorCode;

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

std::int64_t samples_to_ns(std::int64_t samples, std::uint32_t sample_rate) noexcept {
  if (sample_rate == 0 || samples == 0) {
    return 0;
  }
  const long double ns = static_cast<long double>(samples) * 1'000'000'000.0L /
                         static_cast<long double>(sample_rate);
  return static_cast<std::int64_t>(std::llround(ns));
}

LONGLONG samples_to_hns(std::int64_t samples, std::uint32_t sample_rate) noexcept {
  if (sample_rate == 0 || samples == 0) {
    return 0;
  }
  const long double hns = static_cast<long double>(samples) * 10'000'000.0L /
                          static_cast<long double>(sample_rate);
  return static_cast<LONGLONG>(std::llround(hns));
}

std::int64_t hns_to_samples(LONGLONG hns, std::uint32_t sample_rate) noexcept {
  if (sample_rate == 0 || hns <= 0) {
    return 0;
  }
  const long double samples = static_cast<long double>(hns) *
                              static_cast<long double>(sample_rate) / 10'000'000.0L;
  return static_cast<std::int64_t>(std::llround(samples));
}

std::int16_t float_to_int16(float sample) noexcept {
  if (!std::isfinite(sample)) {
    return 0;
  }
  const float clamped = std::clamp(sample, -1.0F, 1.0F);
  const long scaled = std::lround(clamped * 32767.0F);
  return static_cast<std::int16_t>(std::clamp<long>(scaled, -32768L, 32767L));
}

// 为 Windows MF AAC 编码器构造候选字节率列表：优先严格匹配 bitrate/8，其次就近吸附至 MF 支持档位。
std::vector<UINT32> candidate_aac_avg_bytes_per_sec(std::uint32_t channels,
                                                    std::uint32_t bitrate) {
  std::vector<UINT32> candidates;
  const UINT32 requested = bitrate / 8U;
  if (requested > 0U) {
    candidates.push_back(requested);
  }

  std::vector<UINT32> tiers;
  if (channels == 6U) {
    tiers = {30000U, 36000U, 40000U, 48000U, 60000U, 72000U, 80000U, 96000U};
  } else {
    tiers = {12000U, 16000U, 20000U, 24000U};
  }

  std::sort(tiers.begin(), tiers.end(), [requested](UINT32 a, UINT32 b) {
    const std::uint64_t da = a > requested ? (a - requested) : (requested - a);
    const std::uint64_t db = b > requested ? (b - requested) : (requested - b);
    return da < db;
  });

  for (UINT32 tier : tiers) {
    if (std::find(candidates.begin(), candidates.end(), tier) == candidates.end()) {
      candidates.push_back(tier);
    }
  }
  return candidates;
}

}  // namespace

class MfAudioEncoder::Impl {
 public:
  Impl() = default;
  ~Impl() { close(); }

  core::Status configure(const hal::AudioEncoderConfig& config,
                         const core::TokenContext& context) {
    if (context.cancelled()) {
      return ErrorCode::cancelled;
    }

    close();

    if (config.sample_rate == 0 || config.channel_count == 0 ||
        config.channel_count > 32U ||
        (config.codec == hal::AudioCodec::aac && config.bitrate == 0)) {
      return ErrorCode::invalid_argument;
    }

    GUID out_subtype{};
    if (config.codec == hal::AudioCodec::aac) {
      // Windows MF AAC 编码器仅支持 44.1kHz / 48kHz 与 1 / 2 / 6 声道。
      if ((config.sample_rate != 44100U && config.sample_rate != 48000U) ||
          (config.channel_count != 1U && config.channel_count != 2U &&
           config.channel_count != 6U)) {
        return ErrorCode::audio_encode_config_unsupported;
      }
      out_subtype = MFAudioFormat_AAC;
    } else if (config.codec == hal::AudioCodec::flac) {
      out_subtype = MFAudioFormat_FLAC;
    } else if (config.codec == hal::AudioCodec::opus) {
      // 探测 Win10+ Web Media Extensions / 系统 Opus 编码 MFT；缺失时自动回落 FFmpeg libopus。
      if (config.sample_rate != 8000U && config.sample_rate != 12000U &&
          config.sample_rate != 16000U && config.sample_rate != 24000U &&
          config.sample_rate != 48000U) {
        return ErrorCode::audio_encode_config_unsupported;
      }
      out_subtype = MFAudioFormat_Opus;
    } else if (config.codec == hal::AudioCodec::alac) {
      // 探测 Win10+ 系统 ALAC 编码 MFT；缺失时自动回落 FFmpeg 原生 alac 编码器。
      out_subtype = MFAudioFormat_ALAC;
    } else {
      return ErrorCode::audio_encode_config_unsupported;
    }

    ComScope com;
    if (!com.ok()) {
      return ErrorCode::audio_encode_failed;
    }
    if (!mf_scope_.acquire()) {
      return ErrorCode::audio_encode_failed;
    }

    const ChannelLayout layout = resolve_layout(config.channel_count, config.channel_layout);

    MFT_REGISTER_TYPE_INFO out_reg{};
    out_reg.guidMajorType = MFMediaType_Audio;
    out_reg.guidSubtype = out_subtype;

    IMFActivate** activates = nullptr;
    UINT32 activate_count = 0;
    const HRESULT enum_hr = MFTEnumEx(
        MFT_CATEGORY_AUDIO_ENCODER,
        MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
        nullptr, &out_reg, &activates, &activate_count);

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
      close();
      return ErrorCode::audio_encode_config_unsupported;
    }

    bool configured_mft = false;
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

      if (config.codec == hal::AudioCodec::aac) {
        if (!configure_aac_mft(candidate.get(), in_id, out_id, config, layout)) {
          continue;
        }
      } else {
        const bool is_lossy = (config.codec == hal::AudioCodec::opus);
        if (!configure_generic_audio_mft(candidate.get(), in_id, out_id, config, layout,
                                         out_subtype, is_lossy)) {
          continue;
        }
      }

      mft_ = std::move(candidate);
      in_stream_id_ = in_id;
      out_stream_id_ = out_id;
      out_stream_info_ = {};
      (void)mft_->GetOutputStreamInfo(out_stream_id_, &out_stream_info_);
      (void)mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
      (void)mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
      configured_mft = true;
      break;
    }

    release_activates();

    if (!configured_mft) {
      close();
      return ErrorCode::audio_encode_config_unsupported;
    }

    config_ = config;
    effective_layout_ = layout;
    if (config.codec == hal::AudioCodec::aac) {
      frame_samples_ = 1024U;
    } else if (config.codec == hal::AudioCodec::opus) {
      frame_samples_ = std::max<std::uint32_t>(1U, config.sample_rate / 50U);  // 20ms
    } else {
      frame_samples_ = 4096U;
    }
    configured_ = true;
    flushed_ = false;
    submitted_samples_ = 0;
    emitted_samples_ = 0;
    return {};
  }

  core::Expected<hal::AudioStreamParams> stream_params() const {
    if (!configured_) {
      return ErrorCode::not_ready;
    }
    hal::AudioStreamParams params;
    params.codec = config_.codec;
    params.sample_rate = config_.sample_rate;
    params.channel_count = config_.channel_count;
    params.extradata = extradata_;
    params.frame_duration = std::chrono::nanoseconds{
        samples_to_ns(static_cast<std::int64_t>(frame_samples_), config_.sample_rate)};
    params.channel_layout = effective_layout_;
    return params;
  }

  core::Status submit(std::span<const float> interleaved_samples, std::size_t frames,
                      const core::TokenContext& context) {
    if (!configured_) {
      return ErrorCode::not_ready;
    }
    if (context.cancelled()) {
      return ErrorCode::cancelled;
    }
    if (flushed_ || frames == 0 ||
        frames > std::numeric_limits<std::size_t>::max() / config_.channel_count) {
      return ErrorCode::invalid_argument;
    }
    const std::size_t total_samples = frames * static_cast<std::size_t>(config_.channel_count);
    if (interleaved_samples.size() < total_samples) {
      return ErrorCode::invalid_argument;
    }
    if (total_samples > static_cast<std::size_t>(std::numeric_limits<DWORD>::max()) / sizeof(std::int16_t)) {
      return ErrorCode::invalid_argument;
    }

    ComScope com;
    if (!com.ok()) {
      return ErrorCode::audio_encode_failed;
    }

    // 分块送入，避免极大单次缓冲超过 MFT 内部限制。
    constexpr std::size_t kMaxChunkFrames = 4096U;
    std::size_t offset_frames = 0;
    while (offset_frames < frames) {
      const std::size_t chunk_frames = std::min(frames - offset_frames, kMaxChunkFrames);
      const std::size_t chunk_samples = chunk_frames * static_cast<std::size_t>(config_.channel_count);
      const std::span<const float> chunk_span =
          interleaved_samples.subspan(offset_frames * config_.channel_count, chunk_samples);

      const core::Status sent = send_pcm_chunk(chunk_span, chunk_frames);
      if (!sent.ok()) {
        return sent;
      }
      offset_frames += chunk_frames;
    }
    return {};
  }

  core::Expected<hal::EncodedPacket> next_packet(const core::TokenContext& context) {
    if (!configured_) {
      return ErrorCode::not_ready;
    }
    if (context.cancelled()) {
      return ErrorCode::cancelled;
    }
    if (packets_.empty()) {
      ComScope com;
      if (!com.ok()) {
        return ErrorCode::audio_encode_failed;
      }
      const core::Status drained = drain_output();
      if (!drained.ok()) {
        return drained.error();
      }
    }
    if (!packets_.empty()) {
      hal::EncodedPacket pkt = std::move(packets_.front());
      packets_.pop_front();
      return pkt;
    }
    return flushed_ ? ErrorCode::container_eof : ErrorCode::not_ready;
  }

  core::Status flush(const core::TokenContext& context) {
    if (!configured_) {
      return ErrorCode::not_ready;
    }
    if (context.cancelled()) {
      return ErrorCode::cancelled;
    }
    if (flushed_) {
      return {};
    }

    ComScope com;
    if (!com.ok()) {
      return ErrorCode::audio_encode_failed;
    }

    (void)mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
    (void)mft_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
    flushed_ = true;
    return drain_output();
  }

  core::Status reset(const core::TokenContext& context) noexcept {
    if (!configured_) {
      return ErrorCode::not_ready;
    }
    try {
      const hal::AudioEncoderConfig saved = config_;
      return configure(saved, context);
    } catch (...) {
      return ErrorCode::audio_encode_failed;
    }
  }

  void close() noexcept {
    packets_.clear();
    extradata_.clear();
    {
      ComScope com;
      (void)com;
      mft_.reset();
    }
    mf_scope_.release();
    in_stream_id_ = 0;
    out_stream_id_ = 0;
    out_stream_info_ = {};
    config_ = hal::AudioEncoderConfig{};
    effective_layout_ = ChannelLayout{};
    frame_samples_ = 1024;
    submitted_samples_ = 0;
    emitted_samples_ = 0;
    configured_ = false;
    flushed_ = false;
  }

 private:
  static ChannelLayout resolve_layout(std::uint32_t channels, ChannelLayout layout) noexcept {
    if (layout.valid() && layout.channels == channels) {
      return ChannelLayout{channels, layout.effective_mask()};
    }
    return ChannelLayout::default_for_channels(channels);
  }

  bool configure_aac_mft(IMFTransform* mft, DWORD in_id, DWORD out_id,
                         const hal::AudioEncoderConfig& config,
                         const ChannelLayout& layout) {
    // 微软 AAC 编码器要求先设置输出类型，再设置 16-bit PCM 输入类型。
    const std::vector<UINT32> bps_candidates =
        candidate_aac_avg_bytes_per_sec(config.channel_count, config.bitrate);

    bool output_set = false;
    for (UINT32 avg_bps : bps_candidates) {
      for (int with_mask = 1; with_mask >= 0; --with_mask) {
        ComPtr<IMFMediaType> out_type;
        if (FAILED(MFCreateMediaType(out_type.put())) || !out_type) {
          return false;
        }
        (void)out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        (void)out_type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        (void)out_type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16U);
        (void)out_type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, config.sample_rate);
        (void)out_type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, config.channel_count);
        (void)out_type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, avg_bps);
        (void)out_type->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0U);
        if (with_mask != 0 && layout.effective_mask() != 0) {
          (void)out_type->SetUINT32(MF_MT_AUDIO_CHANNEL_MASK,
                                    static_cast<UINT32>(layout.effective_mask()));
        }

        if (SUCCEEDED(mft->SetOutputType(out_id, out_type.get(), 0))) {
          output_set = true;
          break;
        }
      }
      if (output_set) {
        break;
      }
    }

    if (!output_set) {
      return false;
    }

    // 配置 16-bit 交错 PCM 输入类型。
    bool input_set = false;
    for (int with_mask = 1; with_mask >= 0; --with_mask) {
      ComPtr<IMFMediaType> in_type;
      if (FAILED(MFCreateMediaType(in_type.put())) || !in_type) {
        return false;
      }
      const UINT32 block_align = config.channel_count * 2U;
      (void)in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
      (void)in_type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
      (void)in_type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16U);
      (void)in_type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, config.sample_rate);
      (void)in_type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, config.channel_count);
      (void)in_type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, block_align);
      (void)in_type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND,
                               config.sample_rate * block_align);
      if (with_mask != 0 && layout.effective_mask() != 0) {
        (void)in_type->SetUINT32(MF_MT_AUDIO_CHANNEL_MASK,
                                  static_cast<UINT32>(layout.effective_mask()));
      }
      if (SUCCEEDED(mft->SetInputType(in_id, in_type.get(), 0))) {
        input_set = true;
        break;
      }
    }
    if (!input_set) {
      return false;
    }

    // 从输出当前媒体类型的 MF_MT_USER_DATA 剥离 12 字节 HEAACWAVEINFO 头，提取裸 AudioSpecificConfig。
    ComPtr<IMFMediaType> current_out;
    if (FAILED(mft->GetOutputCurrentType(out_id, current_out.put())) || !current_out) {
      return false;
    }

    UINT32 blob_size = 0;
    if (FAILED(current_out->GetBlobSize(MF_MT_USER_DATA, &blob_size)) || blob_size <= 12U) {
      return false;
    }
    std::vector<std::uint8_t> user_data(blob_size);
    if (FAILED(current_out->GetBlob(MF_MT_USER_DATA, user_data.data(), blob_size, &blob_size)) ||
        blob_size <= 12U) {
      return false;
    }
    extradata_.assign(user_data.begin() + 12,
                      user_data.begin() + static_cast<std::ptrdiff_t>(blob_size));
    return !extradata_.empty();
  }

  bool configure_generic_audio_mft(IMFTransform* mft, DWORD in_id, DWORD out_id,
                                   const hal::AudioEncoderConfig& config,
                                   const ChannelLayout& layout, const GUID& out_subtype,
                                   bool is_lossy) {
    auto make_pcm_input = [&](bool with_mask) -> ComPtr<IMFMediaType> {
      ComPtr<IMFMediaType> in_type;
      if (FAILED(MFCreateMediaType(in_type.put())) || !in_type) {
        return {};
      }
      const UINT32 block_align = config.channel_count * 2U;
      (void)in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
      (void)in_type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
      (void)in_type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16U);
      (void)in_type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, config.sample_rate);
      (void)in_type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, config.channel_count);
      (void)in_type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, block_align);
      (void)in_type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND,
                               config.sample_rate * block_align);
      if (with_mask && layout.effective_mask() != 0) {
        (void)in_type->SetUINT32(MF_MT_AUDIO_CHANNEL_MASK,
                                  static_cast<UINT32>(layout.effective_mask()));
      }
      return in_type;
    };

    auto make_target_output = [&](bool with_mask) -> ComPtr<IMFMediaType> {
      ComPtr<IMFMediaType> out_type;
      if (FAILED(MFCreateMediaType(out_type.put())) || !out_type) {
        return {};
      }
      (void)out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
      (void)out_type->SetGUID(MF_MT_SUBTYPE, out_subtype);
      (void)out_type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16U);
      (void)out_type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, config.sample_rate);
      (void)out_type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, config.channel_count);
      if (is_lossy && config.bitrate > 0) {
        (void)out_type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, config.bitrate / 8U);
      }
      if (with_mask && layout.effective_mask() != 0) {
        (void)out_type->SetUINT32(MF_MT_AUDIO_CHANNEL_MASK,
                                  static_cast<UINT32>(layout.effective_mask()));
      }
      return out_type;
    };

    bool ok = false;
    // 先尝试「先输入后输出」（多数 FLAC/ALAC/Opus MFT 偏好），失败再试「先输出后输入」。
    for (int order = 0; order < 2 && !ok; ++order) {
      for (int with_mask = 1; with_mask >= 0 && !ok; --with_mask) {
        ComPtr<IMFMediaType> in_type = make_pcm_input(with_mask != 0);
        ComPtr<IMFMediaType> out_type = make_target_output(with_mask != 0);
        if (!in_type || !out_type) {
          continue;
        }
        if (order == 0) {
          if (SUCCEEDED(mft->SetInputType(in_id, in_type.get(), 0)) &&
              SUCCEEDED(mft->SetOutputType(out_id, out_type.get(), 0))) {
            ok = true;
          }
        } else {
          if (SUCCEEDED(mft->SetOutputType(out_id, out_type.get(), 0)) &&
              SUCCEEDED(mft->SetInputType(in_id, in_type.get(), 0))) {
            ok = true;
          }
        }
      }
    }

    if (!ok) {
      return false;
    }

    extradata_.clear();
    ComPtr<IMFMediaType> current_out;
    if (SUCCEEDED(mft->GetOutputCurrentType(out_id, current_out.put())) && current_out) {
      UINT32 blob_size = 0;
      if (SUCCEEDED(current_out->GetBlobSize(MF_MT_USER_DATA, &blob_size)) && blob_size > 0) {
        std::vector<std::uint8_t> blob(blob_size);
        if (SUCCEEDED(current_out->GetBlob(MF_MT_USER_DATA, blob.data(), blob_size, &blob_size))) {
          extradata_.assign(blob.begin(), blob.begin() + static_cast<std::ptrdiff_t>(blob_size));
        }
      }
    }
    return true;
  }

  core::Status send_pcm_chunk(std::span<const float> chunk_samples, std::size_t chunk_frames) {
    const DWORD byte_len =
        static_cast<DWORD>(chunk_samples.size() * sizeof(std::int16_t));

    ComPtr<IMFSample> sample;
    if (FAILED(MFCreateSample(sample.put())) || !sample) {
      return ErrorCode::audio_encode_failed;
    }

    ComPtr<IMFMediaBuffer> buffer;
    if (FAILED(MFCreateMemoryBuffer(byte_len, buffer.put())) || !buffer) {
      return ErrorCode::audio_encode_failed;
    }

    BYTE* raw = nullptr;
    if (FAILED(buffer->Lock(&raw, nullptr, nullptr)) || raw == nullptr) {
      return ErrorCode::audio_encode_failed;
    }

    auto* dst = reinterpret_cast<std::int16_t*>(raw);
    for (std::size_t i = 0; i < chunk_samples.size(); ++i) {
      dst[i] = float_to_int16(chunk_samples[i]);
    }
    (void)buffer->Unlock();
    (void)buffer->SetCurrentLength(byte_len);

    if (FAILED(sample->AddBuffer(buffer.get()))) {
      return ErrorCode::audio_encode_failed;
    }

    (void)sample->SetSampleTime(
        samples_to_hns(static_cast<std::int64_t>(submitted_samples_), config_.sample_rate));
    (void)sample->SetSampleDuration(
        samples_to_hns(static_cast<std::int64_t>(chunk_frames), config_.sample_rate));

    for (int retry = 0; retry < 4; ++retry) {
      const HRESULT hr = mft_->ProcessInput(in_stream_id_, sample.get(), 0);
      if (SUCCEEDED(hr)) {
        submitted_samples_ += chunk_frames;
        return drain_output();
      }
      if (hr == MF_E_NOTACCEPTING) {
        const core::Status drained = drain_output();
        if (!drained.ok()) {
          return drained;
        }
        continue;
      }
      return ErrorCode::audio_encode_failed;
    }
    return ErrorCode::audio_encode_failed;
  }

  core::Status drain_output() {
    if (!mft_) {
      return ErrorCode::not_ready;
    }

    for (;;) {
      const bool mft_provides_samples =
          (out_stream_info_.dwFlags &
           (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;

      MFT_OUTPUT_DATA_BUFFER out_buf{};
      out_buf.dwStreamID = out_stream_id_;
      ComPtr<IMFSample> caller_sample;

      if (!mft_provides_samples) {
        if (FAILED(MFCreateSample(caller_sample.put())) || !caller_sample) {
          return ErrorCode::audio_encode_failed;
        }
        const DWORD buf_size = std::max<DWORD>(out_stream_info_.cbSize, 65536U);
        ComPtr<IMFMediaBuffer> buf;
        HRESULT buf_hr = E_FAIL;
        if (out_stream_info_.cbAlignment > 1U) {
          buf_hr = MFCreateAlignedMemoryBuffer(buf_size, out_stream_info_.cbAlignment - 1U, buf.put());
        } else {
          buf_hr = MFCreateMemoryBuffer(buf_size, buf.put());
        }
        if (FAILED(buf_hr) || !buf) {
          return ErrorCode::audio_encode_failed;
        }
        if (FAILED(caller_sample->AddBuffer(buf.get()))) {
          return ErrorCode::audio_encode_failed;
        }
        out_buf.pSample = caller_sample.get();
      }

      DWORD status = 0;
      const HRESULT hr = mft_->ProcessOutput(0, 1, &out_buf, &status);

      if (out_buf.pEvents != nullptr) {
        out_buf.pEvents->Release();
        out_buf.pEvents = nullptr;
      }

      ComPtr<IMFSample> mft_owned_sample;
      if (mft_provides_samples && out_buf.pSample != nullptr) {
        mft_owned_sample.reset(out_buf.pSample);
      }

      if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT || hr == MF_E_END_OF_STREAM) {
        return {};
      }
      if (hr == MF_E_TRANSFORM_STREAM_CHANGE ||
          (SUCCEEDED(hr) && (status & MFT_PROCESS_OUTPUT_STATUS_NEW_STREAMS) != 0)) {
        ComPtr<IMFMediaType> new_out;
        if (SUCCEEDED(mft_->GetOutputAvailableType(out_stream_id_, 0, new_out.put())) && new_out) {
          (void)mft_->SetOutputType(out_stream_id_, new_out.get(), 0);
        }
        ComPtr<IMFMediaType> current_out;
        if (SUCCEEDED(mft_->GetOutputCurrentType(out_stream_id_, current_out.put())) &&
            current_out) {
          UINT32 blob_size = 0;
          if (SUCCEEDED(current_out->GetBlobSize(MF_MT_USER_DATA, &blob_size)) && blob_size > 0) {
            std::vector<std::uint8_t> blob(blob_size);
            if (SUCCEEDED(current_out->GetBlob(MF_MT_USER_DATA, blob.data(), blob_size,
                                               &blob_size))) {
              if (config_.codec == hal::AudioCodec::aac && blob_size > 12U) {
                extradata_.assign(blob.begin() + 12,
                                  blob.begin() + static_cast<std::ptrdiff_t>(blob_size));
              } else if (config_.codec != hal::AudioCodec::aac && blob_size > 0) {
                extradata_.assign(blob.begin(),
                                  blob.begin() + static_cast<std::ptrdiff_t>(blob_size));
              }
            }
          }
        }
        out_stream_info_ = {};
        (void)mft_->GetOutputStreamInfo(out_stream_id_, &out_stream_info_);
        continue;
      }
      if (FAILED(hr)) {
        return ErrorCode::audio_encode_failed;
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
        return ErrorCode::audio_encode_failed;
      }

      BYTE* raw_ptr = nullptr;
      DWORD raw_len = 0;
      if (FAILED(contiguous->Lock(&raw_ptr, nullptr, &raw_len))) {
        return ErrorCode::audio_encode_failed;
      }

      if (raw_len > 0 && raw_ptr != nullptr) {
        auto storage = std::make_shared<std::vector<std::uint8_t>>(raw_len);
        std::memcpy(storage->data(), raw_ptr, raw_len);
        (void)contiguous->Unlock();

        std::int64_t pkt_duration = static_cast<std::int64_t>(frame_samples_);
        if (config_.codec != hal::AudioCodec::aac) {
          LONGLONG dur_hns = 0;
          if (SUCCEEDED(produced->GetSampleDuration(&dur_hns)) && dur_hns > 0) {
            const std::int64_t derived = hns_to_samples(dur_hns, config_.sample_rate);
            if (derived > 0) {
              pkt_duration = derived;
            }
          }
        }

        const std::int64_t raw_pts = emitted_samples_;
        const std::chrono::nanoseconds pts_ns{samples_to_ns(raw_pts, config_.sample_rate)};

        hal::EncodedPacket pkt;
        pkt.data = std::span<const std::uint8_t>(storage->data(), storage->size());
        pkt.pts = pts_ns;
        pkt.dts = pts_ns;
        pkt.raw_pts = raw_pts;
        pkt.raw_dts = raw_pts;
        pkt.raw_duration = pkt_duration;
        pkt.time_base_num = 1U;
        pkt.time_base_den = config_.sample_rate;
        pkt.kind = hal::StreamKind::audio;
        pkt.is_key_frame = true;
        pkt.owner = std::move(storage);

        emitted_samples_ += pkt_duration;
        packets_.push_back(std::move(pkt));
      } else {
        (void)contiguous->Unlock();
      }
    }
  }

  MfRuntimeScope mf_scope_;
  ComPtr<IMFTransform> mft_;
  DWORD in_stream_id_ = 0;
  DWORD out_stream_id_ = 0;
  MFT_OUTPUT_STREAM_INFO out_stream_info_{};

  hal::AudioEncoderConfig config_{};
  ChannelLayout effective_layout_{};
  std::uint32_t frame_samples_ = 1024;
  std::vector<std::uint8_t> extradata_;
  std::deque<hal::EncodedPacket> packets_;
  std::size_t submitted_samples_ = 0;
  std::int64_t emitted_samples_ = 0;
  bool configured_ = false;
  bool flushed_ = false;
};

MfAudioEncoder::MfAudioEncoder() : impl_(std::make_unique<Impl>()) {}
MfAudioEncoder::~MfAudioEncoder() = default;

core::Status MfAudioEncoder::configure(const hal::AudioEncoderConfig& config,
                                       const core::TokenContext& context) {
  return impl_->configure(config, context);
}

core::Expected<hal::AudioStreamParams> MfAudioEncoder::stream_params() const {
  return impl_->stream_params();
}

core::Status MfAudioEncoder::submit(std::span<const float> interleaved_samples, std::size_t frames,
                                    const core::TokenContext& context) {
  return impl_->submit(interleaved_samples, frames, context);
}

core::Expected<hal::EncodedPacket> MfAudioEncoder::next_packet(const core::TokenContext& context) {
  return impl_->next_packet(context);
}

core::Status MfAudioEncoder::flush(const core::TokenContext& context) {
  return impl_->flush(context);
}

core::Status MfAudioEncoder::reset(const core::TokenContext& context) noexcept {
  return impl_->reset(context);
}

void MfAudioEncoder::close() noexcept { impl_->close(); }

std::string_view MfAudioEncoder::backend_name() const noexcept {
  return kWindowsMfAudioEncoderName;
}

}  // namespace yacut::platform::windows
