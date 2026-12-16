// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/ffmpeg/soft_audio_decoder.hpp"

#include <array>
#include <cstring>
#include <deque>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "yacut/core/runtime/buffer_pool.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

namespace yacut::ffmpeg {
namespace {

constexpr AVRational kNanosecondsTimeBase{1, 1'000'000'000};
constexpr int kStackChannelLimit = 32;

std::string error_text(int error) {
  char buffer[AV_ERROR_MAX_STRING_SIZE] = {};
  av_strerror(error, buffer, sizeof(buffer));
  return std::string(buffer);
}

AVCodecID codec_id_from_alias(std::string_view name) noexcept {
  if (name == "mp3" || name == "mp3float") return AV_CODEC_ID_MP3;
  if (name == "aac") return AV_CODEC_ID_AAC;
  if (name == "opus") return AV_CODEC_ID_OPUS;
  if (name == "vorbis") return AV_CODEC_ID_VORBIS;
  if (name == "flac") return AV_CODEC_ID_FLAC;
  if (name == "alac") return AV_CODEC_ID_ALAC;
  if (name == "ac3") return AV_CODEC_ID_AC3;
  if (name == "eac3") return AV_CODEC_ID_EAC3;
  if (name == "dts" || name == "dca") return AV_CODEC_ID_DTS;
  if (name == "wmav1") return AV_CODEC_ID_WMAV1;
  if (name == "wmav2") return AV_CODEC_ID_WMAV2;
  if (name == "wmapro") return AV_CODEC_ID_WMAPRO;
  if (name == "wmalossless") return AV_CODEC_ID_WMALOSSLESS;
  if (name == "amr_nb" || name == "amrnb") return AV_CODEC_ID_AMR_NB;
  if (name == "amr_wb" || name == "amrwb") return AV_CODEC_ID_AMR_WB;
  if (name == "pcm_s16le") return AV_CODEC_ID_PCM_S16LE;
  if (name == "pcm_s16be") return AV_CODEC_ID_PCM_S16BE;
  if (name == "pcm_s24le") return AV_CODEC_ID_PCM_S24LE;
  if (name == "pcm_s24be") return AV_CODEC_ID_PCM_S24BE;
  if (name == "pcm_s32le") return AV_CODEC_ID_PCM_S32LE;
  if (name == "pcm_s32be") return AV_CODEC_ID_PCM_S32BE;
  if (name == "pcm_f32le") return AV_CODEC_ID_PCM_F32LE;
  if (name == "pcm_f32be") return AV_CODEC_ID_PCM_F32BE;
  if (name == "pcm_f64le") return AV_CODEC_ID_PCM_F64LE;
  if (name == "pcm_f64be") return AV_CODEC_ID_PCM_F64BE;
  if (name == "pcm_u8") return AV_CODEC_ID_PCM_U8;
  if (name == "pcm_alaw") return AV_CODEC_ID_PCM_ALAW;
  if (name == "pcm_mulaw") return AV_CODEC_ID_PCM_MULAW;
  return AV_CODEC_ID_NONE;
}

const AVCodec* resolve_audio_decoder(const std::string& name) noexcept {
  if (name.empty()) {
    return nullptr;
  }
  const AVCodecID alias_id = codec_id_from_alias(name);
  if (alias_id != AV_CODEC_ID_NONE) {
    const AVCodec* codec = avcodec_find_decoder(alias_id);
    if (codec != nullptr && codec->type == AVMEDIA_TYPE_AUDIO) {
      return codec;
    }
  }
  const AVCodecDescriptor* desc = avcodec_descriptor_get_by_name(name.c_str());
  if (desc != nullptr && desc->type == AVMEDIA_TYPE_AUDIO) {
    const AVCodec* codec = avcodec_find_decoder(desc->id);
    if (codec != nullptr && codec->type == AVMEDIA_TYPE_AUDIO) {
      return codec;
    }
  }
  const AVCodec* codec = avcodec_find_decoder_by_name(name.c_str());
  if (codec != nullptr && codec->type == AVMEDIA_TYPE_AUDIO) {
    return codec;
  }
  return nullptr;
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

void set_av_channel_layout(core::ChannelLayout layout, AVChannelLayout& out) noexcept {
  av_channel_layout_uninit(&out);
  const std::uint64_t mask = layout.effective_mask();
  if (mask != 0 && av_channel_layout_from_mask(&out, mask) == 0) {
    return;
  }
  av_channel_layout_default(&out, static_cast<int>(layout.channels));
}

// 音频附属数据原样拼接；不添加起始码。
bool attach_extradata(AVCodecContext& context,
                      const std::vector<std::span<const std::uint8_t>>& sets) {
  std::size_t total = 0;
  for (const auto& set : sets) {
    total += set.size();
  }
  if (total == 0) {
    return true;
  }
  auto* buffer = static_cast<std::uint8_t*>(av_mallocz(total + AV_INPUT_BUFFER_PADDING_SIZE));
  if (buffer == nullptr) {
    return false;
  }
  std::size_t offset = 0;
  for (const auto& set : sets) {
    if (!set.empty()) {
      std::memcpy(buffer + offset, set.data(), set.size());
      offset += set.size();
    }
  }
  context.extradata = buffer;
  context.extradata_size = static_cast<int>(total);
  return true;
}

}  // namespace

class FFmpegSoftAudioDecoder::Impl {
 public:
  explicit Impl(SoftAudioDecoderOptions options) : options_(std::move(options)) {}
  ~Impl() { reset_session(); }

  hal::AudioDecoderCapabilities query_capabilities() const noexcept {
    return hal::AudioDecoderCapabilities{"ffmpeg_soft_audio_decoder", false};
  }

  core::Status configure(const hal::AudioDecoderConfig& config) {
    if (config.codec.empty()) {
      return core::ErrorCode::invalid_argument;
    }
    if (!config.channel_layout.unspecified() && !config.channel_layout.valid()) {
      return core::ErrorCode::invalid_argument;
    }
    const AVCodec* codec = resolve_audio_decoder(config.codec);
    if (codec == nullptr) {
      return core::ErrorCode::unsupported_format;
    }

    reset_session();

    AVCodecContext* context = avcodec_alloc_context3(codec);
    if (context == nullptr) {
      return core::ErrorCode::decode_failed;
    }
    context_ = context;
    // 包时间戳为纳秒绝对时间；输出帧沿用同一时间基。
    context_->pkt_timebase = kNanosecondsTimeBase;
    context_->request_sample_fmt = AV_SAMPLE_FMT_FLTP;
    if (config.sample_rate > 0) {
      context_->sample_rate = static_cast<int>(config.sample_rate);
    }
    if (config.channel_layout.valid()) {
      set_av_channel_layout(config.channel_layout, context_->ch_layout);
    } else if (config.channel_count > 0) {
      av_channel_layout_default(&context_->ch_layout, static_cast<int>(config.channel_count));
    }
    if (config.bit_rate > 0) {
      context_->bit_rate = static_cast<std::int64_t>(config.bit_rate);
    }
    if (config.block_align > 0) {
      context_->block_align = static_cast<int>(config.block_align);
    }
    if (config.bits_per_coded_sample > 0) {
      context_->bits_per_coded_sample = static_cast<int>(config.bits_per_coded_sample);
    }
    if (config.initial_padding > 0) {
      context_->initial_padding = config.initial_padding;
    }
    if (config.trailing_padding > 0) {
      context_->trailing_padding = config.trailing_padding;
    }
    if (config.seek_preroll > 0) {
      context_->seek_preroll = config.seek_preroll;
    }

    if (!attach_extradata(*context_, config.parameter_sets)) {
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
    configured_ = true;
    return {};
  }

  core::Status submit(const EncodedPacket& packet) {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    if (packet.data.empty() || packet.kind != StreamKind::audio) {
      return core::ErrorCode::invalid_argument;
    }
    if (packet.data.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
      return core::ErrorCode::invalid_argument;
    }

    PendingPacket pending;
    pending.pts = packet.pts;
    pending.dts = packet.dts;
    pending.data = packet.data;
    pending.is_discard = packet.is_discard;
    for (const hal::SideDataEntry& entry : packet.side_data) {
      if (entry.type == hal::SideDataType::skip_samples && entry.data.size() >= 10U) {
        std::array<std::uint8_t, 10> buf{};
        std::memcpy(buf.data(), entry.data.data(), buf.size());
        pending.skip_samples = buf;
        break;
      }
    }
    // 数据是零拷贝视图：持所有者引用直到该包被送入解码器。
    pending.owner = packet.owner;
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

  core::Expected<hal::AudioDecodedBlock> retrieve(const core::TokenContext& context) {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    if (context.cancelled()) {
      return core::ErrorCode::cancelled;
    }

    for (;;) {
      const int received = avcodec_receive_frame(context_, frame_);
      if (received == 0) {
        if ((frame_->flags & AV_FRAME_FLAG_DISCARD) != 0 || frame_->nb_samples <= 0) {
          // 跳过被 DISCARD 标记或完全被 skip_samples 裁空的帧，继续取下一帧。
          av_frame_unref(frame_);
          continue;
        }
        core::Expected<hal::AudioDecodedBlock> block = emit_block();
        av_frame_unref(frame_);
        return block;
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
        if (eos_signaled_ && eos_sent_) {
          return core::ErrorCode::container_eof;
        }
        // 同步驱动：没有数据可出时不挂起，由调用方继续提交包后再取。
        return core::ErrorCode::not_ready;
      }

      PendingPacket pending = std::move(queue_.front());
      queue_.pop_front();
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
      if (pending.skip_samples.has_value()) {
        std::uint8_t* sd = av_packet_new_side_data(packet_, AV_PKT_DATA_SKIP_SAMPLES,
                                                   pending.skip_samples->size());
        if (sd == nullptr) {
          av_packet_unref(packet_);
          return core::ErrorCode::decode_failed;
        }
        std::memcpy(sd, pending.skip_samples->data(), pending.skip_samples->size());
      }

      const int sent = avcodec_send_packet(context_, packet_);
      av_packet_unref(packet_);
      if (sent == AVERROR(EAGAIN)) {
        // 解码器未接收该包：放回队首，下一轮先取帧再重试，保证不丢包。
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
    avcodec_flush_buffers(context_);
    queue_.clear();
    eos_signaled_ = false;
    eos_sent_ = false;
    return {};
  }

 private:
  struct PendingPacket {
    std::span<const std::uint8_t> data;
    std::shared_ptr<const void> owner;
    std::chrono::nanoseconds pts{0};
    std::chrono::nanoseconds dts{0};
    bool is_discard = false;
    std::optional<std::array<std::uint8_t, 10>> skip_samples;
  };

  void release_swr() noexcept {
    if (swr_ != nullptr) {
      swr_free(&swr_);
    }
    av_channel_layout_uninit(&swr_layout_);
    swr_fmt_ = AV_SAMPLE_FMT_NONE;
    swr_rate_ = 0;
  }

  void reset_session() noexcept {
    queue_.clear();
    release_swr();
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
    eos_signaled_ = false;
    eos_sent_ = false;
    pool_.reset();
    capacity_bytes_ = 0;
    last_submitted_pts_ = std::chrono::nanoseconds{0};
  }

  bool ensure_swr(const AVChannelLayout& layout, int sample_rate, AVSampleFormat in_fmt) {
    if (swr_ != nullptr && swr_fmt_ == in_fmt && swr_rate_ == sample_rate &&
        av_channel_layout_compare(&swr_layout_, &layout) == 0) {
      return true;
    }
    release_swr();

    SwrContext* swr = nullptr;
    const int allocated = swr_alloc_set_opts2(&swr, &layout, AV_SAMPLE_FMT_FLTP, sample_rate,
                                              &layout, in_fmt, sample_rate, 0, nullptr);
    if (allocated < 0 || swr == nullptr) {
      if (swr != nullptr) {
        swr_free(&swr);
      }
      log_error("swr_alloc_set_opts2", allocated);
      return false;
    }
    const int initialized = swr_init(swr);
    if (initialized < 0) {
      swr_free(&swr);
      log_error("swr_init", initialized);
      return false;
    }
    if (av_channel_layout_copy(&swr_layout_, &layout) < 0) {
      swr_free(&swr);
      return false;
    }
    swr_ = swr;
    swr_fmt_ = in_fmt;
    swr_rate_ = sample_rate;
    return true;
  }

  core::Expected<hal::AudioDecodedBlock> emit_block() {
    const AVChannelLayout& effective_layout =
        frame_->ch_layout.nb_channels > 0 ? frame_->ch_layout : context_->ch_layout;
    const int channels = effective_layout.nb_channels;
    const int sample_rate = frame_->sample_rate > 0 ? frame_->sample_rate : context_->sample_rate;
    if (channels <= 0 || sample_rate <= 0) {
      return core::ErrorCode::decode_failed;
    }
    const auto sample_fmt = static_cast<AVSampleFormat>(frame_->format);
    if (sample_fmt == AV_SAMPLE_FMT_NONE) {
      return core::ErrorCode::decode_failed;
    }

    const std::size_t frame_count = static_cast<std::size_t>(frame_->nb_samples);
    const std::size_t required = static_cast<std::size_t>(channels) * frame_count * sizeof(float);

    if (!pool_ || capacity_bytes_ < required) {
      // 块长随编码帧长变化（MP3/FLAC 尾帧更短），池按见过的最大块扩容并复用。
      capacity_bytes_ = required;
      pool_ = std::make_unique<core::FrameBufferPool>(core::byte_buffer_traits(capacity_bytes_));
    }
    core::BufferHandle handle = pool_->acquire();
    if (!handle.valid()) {
      return core::ErrorCode::decode_failed;
    }
    auto* destination = static_cast<float*>(handle.data());

    if (sample_fmt == AV_SAMPLE_FMT_FLTP) {
      // 零 Swr 开销快速路径：直接拷贝各声道平面。
      for (int channel = 0; channel < channels; ++channel) {
        if (frame_->extended_data == nullptr || frame_->extended_data[channel] == nullptr) {
          return core::ErrorCode::decode_failed;
        }
        std::memcpy(destination + static_cast<std::size_t>(channel) * frame_count,
                    frame_->extended_data[channel], frame_count * sizeof(float));
      }
    } else {
      if (!ensure_swr(effective_layout, sample_rate, sample_fmt)) {
        return core::ErrorCode::decode_failed;
      }
      std::array<std::uint8_t*, kStackChannelLimit> stack_planes{};
      std::vector<std::uint8_t*> heap_planes;
      std::uint8_t** out_planes = nullptr;
      if (channels <= kStackChannelLimit) {
        for (int ch = 0; ch < channels; ++ch) {
          stack_planes[static_cast<std::size_t>(ch)] =
              reinterpret_cast<std::uint8_t*>(destination + static_cast<std::size_t>(ch) * frame_count);
        }
        out_planes = stack_planes.data();
      } else {
        heap_planes.resize(static_cast<std::size_t>(channels));
        for (int ch = 0; ch < channels; ++ch) {
          heap_planes[static_cast<std::size_t>(ch)] =
              reinterpret_cast<std::uint8_t*>(destination + static_cast<std::size_t>(ch) * frame_count);
        }
        out_planes = heap_planes.data();
      }
      const int converted =
          swr_convert(swr_, out_planes, static_cast<int>(frame_count),
                      const_cast<const std::uint8_t**>(frame_->extended_data), frame_->nb_samples);
      if (converted < 0) {
        log_error("swr_convert", converted);
        return core::ErrorCode::decode_failed;
      }
      if (static_cast<std::size_t>(converted) != frame_count) {
        // 同采样率同布局纯样本格式转换不应产生延迟差；若出现则压缩平面步长以保持契约一致。
        const std::size_t actual = static_cast<std::size_t>(converted);
        for (int ch = 1; ch < channels; ++ch) {
          std::memmove(destination + static_cast<std::size_t>(ch) * actual,
                       destination + static_cast<std::size_t>(ch) * frame_count,
                       actual * sizeof(float));
        }
        hal::AudioDecodedBlock block;
        block.samples = core::FrameRef(std::move(handle));
        block.sample_rate = static_cast<std::uint32_t>(sample_rate);
        block.channel_count = static_cast<std::uint32_t>(channels);
        block.channel_layout = extract_channel_layout(effective_layout);
        block.frame_count = actual;
        block.pts = frame_pts();
        return block;
      }
    }

    hal::AudioDecodedBlock block;
    block.samples = core::FrameRef(std::move(handle));
    block.sample_rate = static_cast<std::uint32_t>(sample_rate);
    block.channel_count = static_cast<std::uint32_t>(channels);
    block.channel_layout = extract_channel_layout(effective_layout);
    block.frame_count = frame_count;
    block.pts = frame_pts();
    return block;
  }

  std::chrono::nanoseconds frame_pts() const noexcept {
    const std::int64_t timestamp = frame_->best_effort_timestamp != AV_NOPTS_VALUE
                                       ? frame_->best_effort_timestamp
                                       : frame_->pts;
    if (timestamp == AV_NOPTS_VALUE) {
      return last_submitted_pts_;
    }
    return std::chrono::nanoseconds{timestamp};
  }

  void log_error(const char* operation, int error) const {
    options_.tracer.logf(core::LogLevel::error, core::TraceContext{},
                         "audio decode: %s failed: %s", operation, error_text(error).c_str());
  }

  SoftAudioDecoderOptions options_;
  bool configured_ = false;
  bool eos_signaled_ = false;
  bool eos_sent_ = false;
  AVCodecContext* context_ = nullptr;
  AVFrame* frame_ = nullptr;
  AVPacket* packet_ = nullptr;
  SwrContext* swr_ = nullptr;
  AVChannelLayout swr_layout_{};
  AVSampleFormat swr_fmt_ = AV_SAMPLE_FMT_NONE;
  int swr_rate_ = 0;
  std::deque<PendingPacket> queue_;
  std::unique_ptr<core::FrameBufferPool> pool_;
  std::size_t capacity_bytes_ = 0;
  std::chrono::nanoseconds last_submitted_pts_{0};
};

FFmpegSoftAudioDecoder::FFmpegSoftAudioDecoder(SoftAudioDecoderOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

FFmpegSoftAudioDecoder::~FFmpegSoftAudioDecoder() = default;

hal::AudioDecoderCapabilities FFmpegSoftAudioDecoder::query_capabilities() const noexcept {
  return impl_->query_capabilities();
}

core::Status FFmpegSoftAudioDecoder::configure(const hal::AudioDecoderConfig& config) {
  return impl_->configure(config);
}

core::Status FFmpegSoftAudioDecoder::submit_packet(const EncodedPacket& packet) {
  return impl_->submit(packet);
}

core::Task<core::Expected<hal::AudioDecodedBlock>> FFmpegSoftAudioDecoder::retrieve(
    const core::TokenContext& context) {
  co_return impl_->retrieve(context);
}

core::Status FFmpegSoftAudioDecoder::signal_end_of_stream() {
  return impl_->signal_end_of_stream();
}

core::Status FFmpegSoftAudioDecoder::flush() { return impl_->flush(); }

}  // namespace yacut::ffmpeg
