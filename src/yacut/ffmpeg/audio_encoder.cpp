// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/ffmpeg/audio_encoder.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <deque>
#include <limits>
#include <string>
#include <utility>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mathematics.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

namespace yacut::ffmpeg {
namespace {

constexpr AVRational kNanosecondsTimeBase{1, 1'000'000'000};
constexpr std::size_t kDefaultVariableFrameSize = 1024;

std::string error_text(int error) {
  char buffer[AV_ERROR_MAX_STRING_SIZE] = {};
  av_strerror(error, buffer, sizeof(buffer));
  return std::string(buffer);
}

std::chrono::nanoseconds to_nanoseconds(std::int64_t timestamp,
                                        const AVRational& time_base) noexcept {
  if (timestamp == AV_NOPTS_VALUE) {
    return std::chrono::nanoseconds{0};
  }
  return std::chrono::nanoseconds{av_rescale_q(timestamp, time_base, kNanosecondsTimeBase)};
}

bool is_lossless_or_pcm(hal::AudioCodec codec) noexcept {
  switch (codec) {
    case hal::AudioCodec::flac:
    case hal::AudioCodec::alac:
    case hal::AudioCodec::pcm_s16le:
    case hal::AudioCodec::pcm_f32le:
      return true;
    case hal::AudioCodec::aac:
    case hal::AudioCodec::mp3:
    case hal::AudioCodec::opus:
      return false;
  }
  return false;
}

const AVCodec* find_audio_encoder(hal::AudioCodec codec) noexcept {
  switch (codec) {
    case hal::AudioCodec::aac:
      return avcodec_find_encoder(AV_CODEC_ID_AAC);
    case hal::AudioCodec::mp3: {
      if (const AVCodec* lame = avcodec_find_encoder_by_name("libmp3lame"); lame != nullptr) {
        return lame;
      }
      return avcodec_find_encoder(AV_CODEC_ID_MP3);
    }
    case hal::AudioCodec::flac:
      return avcodec_find_encoder(AV_CODEC_ID_FLAC);
    case hal::AudioCodec::opus: {
      if (const AVCodec* libopus = avcodec_find_encoder_by_name("libopus"); libopus != nullptr) {
        return libopus;
      }
      return avcodec_find_encoder(AV_CODEC_ID_OPUS);
    }
    case hal::AudioCodec::alac:
      return avcodec_find_encoder(AV_CODEC_ID_ALAC);
    case hal::AudioCodec::pcm_s16le:
      return avcodec_find_encoder(AV_CODEC_ID_PCM_S16LE);
    case hal::AudioCodec::pcm_f32le:
      return avcodec_find_encoder(AV_CODEC_ID_PCM_F32LE);
  }
  return nullptr;
}

AVSampleFormat choose_sample_format(const AVCodec* codec, hal::AudioCodec audio_codec) noexcept {
  const AVSampleFormat* supported = nullptr;
  int count = 0;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
  const void* raw_configs = nullptr;
  if (avcodec_get_supported_config(nullptr, codec, AV_CODEC_CONFIG_SAMPLE_FORMAT, 0, &raw_configs,
                                   &count) >= 0 &&
      raw_configs != nullptr) {
    supported = static_cast<const AVSampleFormat*>(raw_configs);
  }
#else
  supported = codec->sample_fmts;
  if (supported != nullptr) {
    while (supported[count] != AV_SAMPLE_FMT_NONE) {
      ++count;
    }
  }
#endif

  auto contains = [&](AVSampleFormat fmt) noexcept {
    if (supported == nullptr) {
      return false;
    }
    for (int i = 0; i < count; ++i) {
      if (supported[i] == fmt) {
        return true;
      }
    }
    return false;
  };

  if (supported == nullptr || count == 0) {
    switch (audio_codec) {
      case hal::AudioCodec::pcm_s16le:
        return AV_SAMPLE_FMT_S16;
      case hal::AudioCodec::pcm_f32le:
        return AV_SAMPLE_FMT_FLT;
      default:
        return AV_SAMPLE_FMT_FLTP;
    }
  }

  static constexpr std::array<AVSampleFormat, 6> kPreferred{
      AV_SAMPLE_FMT_FLT, AV_SAMPLE_FMT_FLTP, AV_SAMPLE_FMT_S16,
      AV_SAMPLE_FMT_S16P, AV_SAMPLE_FMT_S32, AV_SAMPLE_FMT_S32P,
  };
  for (AVSampleFormat fmt : kPreferred) {
    if (contains(fmt)) {
      return fmt;
    }
  }
  return supported[0];
}

void set_av_channel_layout(core::ChannelLayout layout, AVChannelLayout& out) noexcept {
  av_channel_layout_uninit(&out);
  const std::uint64_t mask = layout.effective_mask();
  if (mask != 0 && av_channel_layout_from_mask(&out, mask) == 0) {
    return;
  }
  av_channel_layout_default(&out, static_cast<int>(layout.channels));
}

core::ChannelLayout extract_channel_layout(const AVChannelLayout& av_layout) noexcept {
  const std::uint32_t nb_channels =
      av_layout.nb_channels > 0 ? static_cast<std::uint32_t>(av_layout.nb_channels) : 0U;
  if (nb_channels == 0) {
    return core::ChannelLayout{};
  }
  if (av_layout.order == AV_CHANNEL_ORDER_NATIVE && av_layout.u.mask != 0) {
    return core::ChannelLayout{nb_channels, av_layout.u.mask};
  }
  return core::ChannelLayout::default_for_channels(nb_channels);
}

}  // namespace

class AudioEncoder::Impl {
 public:
  explicit Impl(AudioEncoderOptions options) : options_(std::move(options)) {}
  ~Impl() { close(); }

  core::Status configure(const AudioEncoderConfig& config, const core::TokenContext& context) {
    close();

    core::ChannelLayout effective_layout{};
    if (!config.channel_layout.unspecified()) {
      if (!config.channel_layout.valid()) {
        return core::ErrorCode::invalid_argument;
      }
      if (config.channel_count != 0 && config.channel_count != config.channel_layout.channels) {
        return core::ErrorCode::invalid_argument;
      }
      effective_layout = config.channel_layout;
      if (effective_layout.mask == 0) {
        effective_layout.mask = effective_layout.effective_mask();
      }
    } else {
      if (config.channel_count == 0) {
        return core::ErrorCode::invalid_argument;
      }
      effective_layout = core::ChannelLayout::default_for_channels(config.channel_count);
    }

    const std::uint32_t channels = effective_layout.channels;
    if (config.sample_rate == 0 || channels == 0 ||
        (!is_lossless_or_pcm(config.codec) && config.bitrate == 0) ||
        config.sample_rate > static_cast<std::uint32_t>(std::numeric_limits<int>::max()) ||
        channels > static_cast<std::uint32_t>(std::numeric_limits<int>::max()) ||
        config.bitrate > static_cast<std::uint32_t>(std::numeric_limits<int>::max())) {
      return core::ErrorCode::invalid_argument;
    }
    if (config.input_format != SampleFormat::f32_interleaved) {
      return core::ErrorCode::audio_encode_config_unsupported;
    }

    const AVCodec* codec = find_audio_encoder(config.codec);
    if (codec == nullptr) {
      return core::ErrorCode::audio_encode_config_unsupported;
    }
    context_ = avcodec_alloc_context3(codec);
    if (context_ == nullptr) {
      return core::ErrorCode::audio_encode_failed;
    }

    const AVSampleFormat chosen_fmt = choose_sample_format(codec, config.codec);
    context_->sample_fmt = chosen_fmt;
    context_->sample_rate = static_cast<int>(config.sample_rate);
    if (config.bitrate > 0 && !is_lossless_or_pcm(config.codec)) {
      context_->bit_rate = static_cast<std::int64_t>(config.bitrate);
    }
    context_->time_base = AVRational{1, context_->sample_rate};
    context_->pkt_timebase = context_->time_base;
    if (config.codec == hal::AudioCodec::aac) {
#ifdef AV_PROFILE_AAC_LOW
      context_->profile = AV_PROFILE_AAC_LOW;
#else
      context_->profile = FF_PROFILE_AAC_LOW;
#endif
    }
    if ((codec->capabilities & AV_CODEC_CAP_EXPERIMENTAL) != 0) {
      context_->strict_std_compliance = FF_COMPLIANCE_EXPERIMENTAL;
    }
    context_->thread_count = 1;
    context_->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    set_av_channel_layout(effective_layout, context_->ch_layout);

    const int opened = avcodec_open2(context_, codec, nullptr);
    if (opened < 0) {
      log_error("avcodec_open2", opened, context);
      close();
      return core::ErrorCode::audio_encode_config_unsupported;
    }

    frame_ = av_frame_alloc();
    packet_ = av_packet_alloc();
    if (frame_ == nullptr || packet_ == nullptr) {
      close();
      return core::ErrorCode::audio_encode_failed;
    }

    frame_size_ = context_->frame_size > 0 ? static_cast<std::size_t>(context_->frame_size)
                                           : kDefaultVariableFrameSize;

    // 当编码器期望非 float32 格式（如 S16/S16P/S32/S32P）时建立 Swr 格式转换器。
    if (context_->sample_fmt != AV_SAMPLE_FMT_FLT && context_->sample_fmt != AV_SAMPLE_FMT_FLTP) {
      const int swr_alloc = swr_alloc_set_opts2(
          &swr_, &context_->ch_layout, context_->sample_fmt, context_->sample_rate,
          &context_->ch_layout, AV_SAMPLE_FMT_FLT, context_->sample_rate, 0, nullptr);
      if (swr_alloc < 0 || swr_ == nullptr || swr_init(swr_) < 0) {
        log_error("swr_init", swr_alloc < 0 ? swr_alloc : AVERROR(EINVAL), context);
        close();
        return core::ErrorCode::audio_encode_failed;
      }
    }

    if (context_->extradata != nullptr && context_->extradata_size > 0) {
      extradata_.assign(context_->extradata, context_->extradata + context_->extradata_size);
    }

    config_ = config;
    config_.channel_count = channels;
    effective_layout_ = extract_channel_layout(context_->ch_layout);
    if (effective_layout_.unspecified()) {
      effective_layout_ = effective_layout;
    }
    config_.channel_layout = effective_layout_;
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
    params.channel_count = effective_layout_.channels;
    params.channel_layout = effective_layout_;
    params.extradata = extradata_;
    params.frame_duration = std::chrono::nanoseconds{
        static_cast<std::int64_t>(frame_size_) * 1'000'000'000LL / context_->sample_rate};
    return params;
  }

  core::Status submit(std::span<const float> samples, std::size_t frames,
                      const core::TokenContext& context) {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    const std::size_t channels = effective_layout_.channels;
    if (flushed_ || frames == 0 || frames > std::numeric_limits<std::size_t>::max() / channels) {
      return core::ErrorCode::invalid_argument;
    }
    const std::size_t required = frames * channels;
    if (samples.size() < required) {
      return core::ErrorCode::invalid_argument;
    }

    std::size_t consumed = 0;

    // 先补齐上次遗留的半帧。
    if (!pending_samples_.empty()) {
      const std::size_t pending_frames = pending_samples_.size() / channels;
      const std::size_t needed = frame_size_ - pending_frames;
      const std::size_t take = std::min(needed, frames);
      pending_samples_.insert(pending_samples_.end(), samples.begin(),
                              samples.begin() + static_cast<std::ptrdiff_t>(take * channels));
      consumed += take;
      if (pending_samples_.size() == frame_size_ * channels) {
        const core::Status sent = send_chunk(pending_samples_, frame_size_, context);
        pending_samples_.clear();
        if (!sent.ok()) {
          return sent;
        }
      }
    }

    // 直接发送整帧切片，避免多余拷贝。
    while (frames - consumed >= frame_size_) {
      const core::Status sent =
          send_chunk(samples.subspan(consumed * channels, frame_size_ * channels), frame_size_,
                     context);
      if (!sent.ok()) {
        return sent;
      }
      consumed += frame_size_;
    }

    // 剩余不足一帧的尾部样本缓存到下一批 submit 或 flush。
    if (consumed < frames) {
      const std::size_t rem_samples = (frames - consumed) * channels;
      const auto begin = samples.begin() + static_cast<std::ptrdiff_t>(consumed * channels);
      pending_samples_.insert(pending_samples_.end(), begin,
                              begin + static_cast<std::ptrdiff_t>(rem_samples));
    }
    return {};
  }

  core::Expected<EncodedPacket> next_packet(const core::TokenContext& context) {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    if (packets_.empty()) {
      const core::Status received = receive_available(context);
      if (!received.ok()) {
        return received.error();
      }
    }
    if (!packets_.empty()) {
      EncodedPacket packet = std::move(packets_.front());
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

    // 冲刷尾部不足一帧的样本。
    if (!pending_samples_.empty()) {
      const std::size_t channels = effective_layout_.channels;
      std::size_t rem_frames = pending_samples_.size() / channels;
      const bool small_last_ok =
          (context_->codec != nullptr) &&
          ((context_->codec->capabilities &
            (AV_CODEC_CAP_SMALL_LAST_FRAME | AV_CODEC_CAP_VARIABLE_FRAME_SIZE)) != 0);
      if (!small_last_ok && rem_frames < frame_size_) {
        pending_samples_.resize(frame_size_ * channels, 0.0F);
        rem_frames = frame_size_;
      }
      const core::Status sent = send_chunk(pending_samples_, rem_frames, context);
      pending_samples_.clear();
      if (!sent.ok()) {
        return sent;
      }
    }

    for (;;) {
      const int sent = avcodec_send_frame(context_, nullptr);
      if (sent == AVERROR(EAGAIN)) {
        const core::Status received = receive_available(context);
        if (!received.ok()) {
          return received;
        }
        continue;
      }
      if (sent < 0 && sent != AVERROR_EOF) {
        log_error("avcodec_send_frame(flush)", sent, context);
        return core::ErrorCode::audio_encode_failed;
      }
      break;
    }
    flushed_ = true;
    return receive_available(context);
  }

  core::Status reset(const core::TokenContext& context) noexcept {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    const AudioEncoderConfig config = config_;
    return configure(config, context);
  }

  void close() noexcept {
    packets_.clear();
    pending_samples_.clear();
    extradata_.clear();
    if (swr_ != nullptr) {
      swr_free(&swr_);
    }
    if (frame_ != nullptr) {
      av_frame_free(&frame_);
    }
    if (packet_ != nullptr) {
      av_packet_free(&packet_);
    }
    if (context_ != nullptr) {
      avcodec_free_context(&context_);
    }
    config_ = AudioEncoderConfig{};
    effective_layout_ = core::ChannelLayout{};
    frame_size_ = 0;
    submitted_samples_ = 0;
    configured_ = false;
    flushed_ = false;
  }

  std::string_view backend_name() const noexcept { return "ffmpeg_audio_encoder"; }

#if defined(YACUT_AUDIO_ENCODER_TESTING)
  void corrupt_context_for_test() noexcept {
    if (context_ != nullptr) {
      av_channel_layout_uninit(&context_->ch_layout);
    }
  }
#endif

 private:
  core::Status send_chunk(std::span<const float> samples, std::size_t frames,
                          const core::TokenContext& context) {
    av_frame_unref(frame_);
    frame_->format = context_->sample_fmt;
    frame_->sample_rate = context_->sample_rate;
    frame_->nb_samples = static_cast<int>(frames);
    if (context_->time_base.num == 1 && context_->time_base.den == context_->sample_rate) {
      frame_->pts = static_cast<std::int64_t>(submitted_samples_);
    } else {
      frame_->pts = av_rescale_q(static_cast<std::int64_t>(submitted_samples_),
                                 AVRational{1, context_->sample_rate}, context_->time_base);
    }
    const int layout = av_channel_layout_copy(&frame_->ch_layout, &context_->ch_layout);
    if (layout < 0) {
      log_error("av_channel_layout_copy", layout, context);
      return core::ErrorCode::audio_encode_failed;
    }
    const int allocated = av_frame_get_buffer(frame_, 0);
    if (allocated < 0) {
      log_error("av_frame_get_buffer", allocated, context);
      return core::ErrorCode::audio_encode_failed;
    }

    const std::size_t channels = effective_layout_.channels;
    if (context_->sample_fmt == AV_SAMPLE_FMT_FLT) {
      std::memcpy(frame_->data[0], samples.data(), frames * channels * sizeof(float));
    } else if (context_->sample_fmt == AV_SAMPLE_FMT_FLTP) {
      for (std::size_t frame = 0; frame < frames; ++frame) {
        for (std::size_t channel = 0; channel < channels; ++channel) {
          auto* plane = reinterpret_cast<float*>(frame_->extended_data[channel]);
          plane[frame] = samples[frame * channels + channel];
        }
      }
    } else {
      if (swr_ == nullptr) {
        av_frame_unref(frame_);
        return core::ErrorCode::audio_encode_failed;
      }
      const auto* in_ptr = reinterpret_cast<const std::uint8_t*>(samples.data());
      const int converted =
          swr_convert(swr_, frame_->extended_data, static_cast<int>(frames), &in_ptr,
                      static_cast<int>(frames));
      if (converted < 0) {
        log_error("swr_convert", converted, context);
        av_frame_unref(frame_);
        return core::ErrorCode::audio_encode_failed;
      }
    }

    for (;;) {
      const int sent = avcodec_send_frame(context_, frame_);
      if (sent == AVERROR(EAGAIN)) {
        const core::Status received = receive_available(context);
        if (!received.ok()) {
          return received;
        }
        continue;
      }
      if (sent < 0) {
        log_error("avcodec_send_frame", sent, context);
        av_frame_unref(frame_);
        return core::ErrorCode::audio_encode_failed;
      }
      break;
    }
    submitted_samples_ += frames;
    av_frame_unref(frame_);
    return receive_available(context);
  }

  core::Status receive_available(const core::TokenContext& context) {
    for (;;) {
      const int received = avcodec_receive_packet(context_, packet_);
      if (received == AVERROR(EAGAIN) || received == AVERROR_EOF) {
        return {};
      }
      if (received < 0) {
        log_error("avcodec_receive_packet", received, context);
        return core::ErrorCode::audio_encode_failed;
      }

      if (packet_->size <= 0 || packet_->data == nullptr) {
        // 某些无损编码器（如 FLAC）在 flush 时会产出空负载但携带 AV_PKT_DATA_NEW_EXTRADATA
        // 的更新包（包含最终 MD5/总样本数）：同尺寸原地刷新避免使已发出的 extradata 视图悬垂。
        std::size_t sd_size = 0;
        const std::uint8_t* new_ed =
            av_packet_get_side_data(packet_, AV_PKT_DATA_NEW_EXTRADATA, &sd_size);
        if (new_ed != nullptr && sd_size > 0) {
          if (sd_size == extradata_.size()) {
            std::memcpy(extradata_.data(), new_ed, sd_size);
          } else if (extradata_.empty()) {
            extradata_.assign(new_ed, new_ed + sd_size);
          }
        }
        av_packet_unref(packet_);
        continue;
      }

      auto adopted = adopt_native_packet(packet_);
      if (!adopted) {
        av_packet_unref(packet_);
        return adopted.error();
      }
      EncodedPacket packet = std::move(adopted).value();
      packet.kind = StreamKind::audio;
      const std::int64_t pts_ticks =
          packet_->pts != AV_NOPTS_VALUE ? packet_->pts : packet_->dts;
      const std::int64_t dts_ticks =
          packet_->dts != AV_NOPTS_VALUE ? packet_->dts : pts_ticks;
      packet.pts = to_nanoseconds(pts_ticks, context_->time_base);
      packet.dts = to_nanoseconds(dts_ticks, context_->time_base);
      packet.raw_pts = pts_ticks;
      packet.raw_dts = dts_ticks;
      packet.raw_duration =
          packet_->duration > 0 ? packet_->duration : static_cast<std::int64_t>(frame_size_);
      packet.time_base_num = static_cast<std::uint32_t>(context_->time_base.num);
      packet.time_base_den = static_cast<std::uint32_t>(context_->time_base.den);
      packet.is_key_frame = (packet_->flags & AV_PKT_FLAG_KEY) != 0;
      packets_.push_back(std::move(packet));
      av_packet_unref(packet_);
    }
  }

  void log_error(const char* operation, int error, const core::TokenContext& context) const {
    options_.tracer.logf(core::LogLevel::error, core::TraceContext::from_context(context),
                         "audio encode: %s failed: %s", operation, error_text(error).c_str());
  }

  AudioEncoderOptions options_;
  AudioEncoderConfig config_;
  core::ChannelLayout effective_layout_{};
  std::size_t frame_size_ = 0;
  bool configured_ = false;
  bool flushed_ = false;
  std::size_t submitted_samples_ = 0;
  AVCodecContext* context_ = nullptr;
  AVFrame* frame_ = nullptr;
  AVPacket* packet_ = nullptr;
  SwrContext* swr_ = nullptr;
  std::deque<EncodedPacket> packets_;
  std::vector<float> pending_samples_;
  std::vector<std::uint8_t> extradata_;
};

AudioEncoder::AudioEncoder(AudioEncoderOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

AudioEncoder::~AudioEncoder() = default;

core::Status AudioEncoder::configure(const hal::AudioEncoderConfig& config,
                                     const core::TokenContext& context) {
  AudioEncoderConfig adapted;
  adapted.codec = config.codec;
  adapted.sample_rate = config.sample_rate;
  adapted.channel_count = config.channel_count;
  adapted.channel_layout = config.channel_layout;
  adapted.bitrate = config.bitrate;
  adapted.input_format = SampleFormat::f32_interleaved;
  return impl_->configure(adapted, context);
}

core::Status AudioEncoder::configure(const AudioEncoderConfig& config,
                                     const core::TokenContext& context) {
  return impl_->configure(config, context);
}

core::Expected<hal::AudioStreamParams> AudioEncoder::stream_params() const {
  return impl_->stream_params();
}

core::Status AudioEncoder::submit(std::span<const float> samples, std::size_t frames,
                                  const core::TokenContext& context) {
  return impl_->submit(samples, frames, context);
}

core::Expected<EncodedPacket> AudioEncoder::next_packet(const core::TokenContext& context) {
  return impl_->next_packet(context);
}

core::Status AudioEncoder::flush(const core::TokenContext& context) {
  return impl_->flush(context);
}

core::Status AudioEncoder::reset(const core::TokenContext& context) noexcept {
  return impl_->reset(context);
}

void AudioEncoder::close() noexcept { impl_->close(); }

std::string_view AudioEncoder::backend_name() const noexcept { return impl_->backend_name(); }

#if defined(YACUT_AUDIO_ENCODER_TESTING)
void AudioEncoder::corrupt_context_for_test() noexcept { impl_->corrupt_context_for_test(); }
#endif

}  // namespace yacut::ffmpeg
