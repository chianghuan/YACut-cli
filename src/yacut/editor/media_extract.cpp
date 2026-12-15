// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/media_extract.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/platform/atomic_file.hpp"
#include "yacut/ffmpeg/audio_encoder.hpp"
#include "yacut/ffmpeg/media_stream_reader.hpp"
#include "yacut/ffmpeg/muxer.hpp"
#include "yacut/ffmpeg/sample_converter.hpp"
#include "yacut/ffmpeg/soft_audio_decoder.hpp"
#include "yacut/hal/audio_decoder.hpp"
#include "yacut/hal/audio_encoder.hpp"

namespace yacut::editor {

namespace {

using core::ErrorCode;
using core::Expected;
using core::Status;

Status atomic_replace_path(const std::filesystem::path& staged,
                           const std::filesystem::path& target) {
  const Status replaced = core::atomic_replace_file(staged, target);
  if (!replaced.ok()) {
    std::error_code ec;
    std::filesystem::remove(staged, ec);
  }
  return replaced;
}

core::ChannelLayout resolve_layout(core::ChannelLayout layout, std::uint32_t channels) noexcept {
  if (layout.valid() && layout.channels == channels) {
    return layout;
  }
  return core::ChannelLayout::default_for_channels(channels);
}

struct WavHeaderBuffer {
  std::uint8_t bytes[68]{};
  std::size_t size = 44;
};

bool should_use_wav_extensible(std::uint32_t channels, core::ChannelLayout requested_layout,
                               core::ChannelLayout effective_layout) noexcept {
  if (channels > 2U) {
    return true;
  }
  if (requested_layout.unspecified()) {
    return false;
  }
  return effective_layout.effective_mask() !=
         core::ChannelLayout::default_for_channels(channels).mask;
}

WavHeaderBuffer build_wav_header(std::uint32_t sample_rate, std::uint32_t channels,
                                 core::ChannelLayout layout, bool is_f32, bool extensible,
                                 std::uint64_t data_bytes) noexcept {
  WavHeaderBuffer hdr;
  const std::uint16_t bits = is_f32 ? 32U : 16U;
  const std::uint16_t ch_u16 = static_cast<std::uint16_t>(channels);
  const std::uint16_t block_align = static_cast<std::uint16_t>(channels * (bits / 8U));
  const std::uint32_t byte_rate = sample_rate * block_align;

  if (!extensible) {
    hdr.size = 44;
    const auto data_u32 = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(data_bytes, 0xFFFFFFFFULL - 36ULL));
    const std::uint32_t riff_size = 36U + data_u32;
    const std::uint32_t fmt_size = 16U;
    const std::uint16_t fmt_tag = is_f32 ? 3U : 1U;
    std::memcpy(hdr.bytes + 0, "RIFF", 4);
    std::memcpy(hdr.bytes + 4, &riff_size, 4);
    std::memcpy(hdr.bytes + 8, "WAVE", 4);
    std::memcpy(hdr.bytes + 12, "fmt ", 4);
    std::memcpy(hdr.bytes + 16, &fmt_size, 4);
    std::memcpy(hdr.bytes + 20, &fmt_tag, 2);
    std::memcpy(hdr.bytes + 22, &ch_u16, 2);
    std::memcpy(hdr.bytes + 24, &sample_rate, 4);
    std::memcpy(hdr.bytes + 28, &byte_rate, 4);
    std::memcpy(hdr.bytes + 32, &block_align, 2);
    std::memcpy(hdr.bytes + 34, &bits, 2);
    std::memcpy(hdr.bytes + 36, "data", 4);
    std::memcpy(hdr.bytes + 40, &data_u32, 4);
  } else {
    hdr.size = 68;
    const auto data_u32 = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(data_bytes, 0xFFFFFFFFULL - 60ULL));
    const std::uint32_t riff_size = 60U + data_u32;
    const std::uint32_t fmt_size = 40U;
    const std::uint16_t fmt_tag = 0xFFFEU;
    const std::uint16_t cb_size = 22U;
    const std::uint16_t valid_bits = bits;
    const std::uint32_t channel_mask =
        static_cast<std::uint32_t>(layout.effective_mask() & 0xFFFFFFFFULL);
    const std::uint8_t subformat[16] = {
        static_cast<std::uint8_t>(is_f32 ? 0x03U : 0x01U),
        0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
        0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71,
    };
    std::memcpy(hdr.bytes + 0, "RIFF", 4);
    std::memcpy(hdr.bytes + 4, &riff_size, 4);
    std::memcpy(hdr.bytes + 8, "WAVE", 4);
    std::memcpy(hdr.bytes + 12, "fmt ", 4);
    std::memcpy(hdr.bytes + 16, &fmt_size, 4);
    std::memcpy(hdr.bytes + 20, &fmt_tag, 2);
    std::memcpy(hdr.bytes + 22, &ch_u16, 2);
    std::memcpy(hdr.bytes + 24, &sample_rate, 4);
    std::memcpy(hdr.bytes + 28, &byte_rate, 4);
    std::memcpy(hdr.bytes + 32, &block_align, 2);
    std::memcpy(hdr.bytes + 34, &bits, 2);
    std::memcpy(hdr.bytes + 36, &cb_size, 2);
    std::memcpy(hdr.bytes + 38, &valid_bits, 2);
    std::memcpy(hdr.bytes + 40, &channel_mask, 4);
    std::memcpy(hdr.bytes + 44, subformat, 16);
    std::memcpy(hdr.bytes + 60, "data", 4);
    std::memcpy(hdr.bytes + 64, &data_u32, 4);
  }
  return hdr;
}

std::unique_ptr<hal::IAudioDecoder> create_extract_audio_decoder(
    const core::BackendRegistry* backends, const hal::AudioDecoderConfig& cfg, Status& out_status) {
  if (backends != nullptr) {
    for (const core::BackendInfo& info : backends->available(core::BackendKind::audio_decoder)) {
      Expected<std::unique_ptr<core::Backend>> created =
          backends->create(core::BackendKind::audio_decoder, info.name);
      if (!created || !created.value()) {
        continue;
      }
      auto* backend = dynamic_cast<hal::AudioDecoderBackend*>(created.value().get());
      if (backend == nullptr) {
        continue;
      }
      std::unique_ptr<hal::IAudioDecoder> dec = backend->take_decoder();
      if (dec && dec->configure(cfg).ok()) {
        out_status = {};
        return dec;
      }
    }
  }
  auto fallback = std::make_unique<ffmpeg::FFmpegSoftAudioDecoder>();
  out_status = fallback->configure(cfg);
  if (!out_status.ok()) {
    return nullptr;
  }
  return fallback;
}

std::unique_ptr<hal::IAudioEncoder> create_extract_audio_encoder(
    const core::BackendRegistry* backends, const hal::AudioEncoderConfig& cfg, Status& out_status) {
  if (backends != nullptr) {
    for (const core::BackendInfo& info : backends->available(core::BackendKind::audio_encoder)) {
      Expected<std::unique_ptr<core::Backend>> created =
          backends->create(core::BackendKind::audio_encoder, info.name);
      if (!created || !created.value()) {
        continue;
      }
      auto* backend = dynamic_cast<hal::AudioEncoderBackend*>(created.value().get());
      if (backend == nullptr) {
        continue;
      }
      std::unique_ptr<hal::IAudioEncoder> enc = backend->take_encoder();
      if (enc && enc->configure(cfg).ok()) {
        out_status = {};
        return enc;
      }
    }
  }
  auto fallback = std::make_unique<ffmpeg::AudioEncoder>();
  out_status = fallback->configure(cfg);
  if (!out_status.ok()) {
    return nullptr;
  }
  return fallback;
}

}  // namespace

Status extract_audio(std::string_view media_path, std::string_view output_path,
                     const ExtractAudioOptions& options) {
  if (media_path.empty() || output_path.empty() ||
      options.start < std::chrono::nanoseconds::zero()) {
    return ErrorCode::invalid_argument;
  }
  if (options.end > std::chrono::nanoseconds::zero() && options.end <= options.start) {
    return ErrorCode::invalid_argument;
  }
  if (!options.channel_layout.unspecified() && !options.channel_layout.valid()) {
    return ErrorCode::invalid_argument;
  }

  ffmpeg::ReaderOptions reader_opts;
  reader_opts.subscribed_kinds = 1U << static_cast<unsigned>(hal::StreamKind::audio);
  ffmpeg::MediaStreamReader reader(reader_opts);
  Expected<ffmpeg::ContainerInfo> opened = reader.open(std::string(media_path));
  if (!opened) {
    return opened.error();
  }

  const ffmpeg::ContainerInfo& container = opened.value();
  if (!container.audio_stream_index.has_value()) {
    return ErrorCode::unsupported_format;
  }
  const ffmpeg::StreamInfo* audio_stream = nullptr;
  for (const ffmpeg::StreamInfo& s : container.streams) {
    if (s.kind == hal::StreamKind::audio &&
        s.stream_index == container.audio_stream_index.value()) {
      audio_stream = &s;
      break;
    }
  }
  if (audio_stream == nullptr || audio_stream->audio.sample_rate == 0 ||
      audio_stream->audio.channel_count == 0) {
    return ErrorCode::unsupported_format;
  }

  core::ChannelLayout in_layout =
      resolve_layout(audio_stream->audio.channel_layout, audio_stream->audio.channel_count);
  hal::AudioDecoderConfig dec_cfg;
  dec_cfg.codec = audio_stream->audio.codec_name;
  dec_cfg.sample_rate = audio_stream->audio.sample_rate;
  dec_cfg.channel_count = audio_stream->audio.channel_count;
  dec_cfg.channel_layout = in_layout;
  dec_cfg.bit_rate = audio_stream->audio.bit_rate;
  dec_cfg.block_align = audio_stream->audio.block_align;
  dec_cfg.bits_per_coded_sample = audio_stream->audio.bits_per_coded_sample;
  dec_cfg.parameter_sets = audio_stream->audio.parameter_sets;
  dec_cfg.initial_padding = audio_stream->audio.initial_padding;
  dec_cfg.trailing_padding = audio_stream->audio.trailing_padding;
  dec_cfg.seek_preroll = audio_stream->audio.seek_preroll;

  Status cfg_st{};
  std::unique_ptr<hal::IAudioDecoder> decoder =
      create_extract_audio_decoder(options.backends, dec_cfg, cfg_st);
  if (!decoder || !cfg_st.ok()) {
    return cfg_st.ok() ? Status(ErrorCode::decode_failed) : cfg_st;
  }

  const std::uint32_t out_rate =
      options.sample_rate > 0 ? options.sample_rate : audio_stream->audio.sample_rate;
  const core::ChannelLayout out_layout =
      options.channel_layout.valid()
          ? options.channel_layout
          : (options.channel_count > 0
                 ? core::ChannelLayout::default_for_channels(options.channel_count)
                 : in_layout);
  const std::uint32_t out_ch = out_layout.channels;

  std::uint32_t src_rate = audio_stream->audio.sample_rate;
  std::uint32_t src_ch = audio_stream->audio.channel_count;
  core::ChannelLayout src_layout = in_layout;

  ffmpeg::SampleConverter converter;
  if (const Status conv_st = converter.configure(
          ffmpeg::SampleFormat::f32_planar, src_rate, src_layout,
          ffmpeg::SampleFormat::f32_interleaved, out_rate, out_layout);
      !conv_st.ok()) {
    return conv_st;
  }

  if (options.start > std::chrono::nanoseconds::zero()) {
    static_cast<void>(reader.seek(options.start));
  }

  const std::filesystem::path target_path = core::utf8_to_path(output_path);
  std::error_code ec;
  if (target_path.has_parent_path()) {
    std::filesystem::create_directories(target_path.parent_path(), ec);
    if (ec) {
      return ErrorCode::container_open_failed;
    }
  }
  const std::filesystem::path staged_path = core::utf8_to_path(
      std::string(output_path) + ".yacut.part." +
      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

  const bool is_m4a = (options.format == AudioExtractFormat::m4a_aac);
  const bool is_f32 = (options.format == AudioExtractFormat::wav_pcm_f32le);
  const bool use_wav_extensible =
      should_use_wav_extensible(out_ch, options.channel_layout, out_layout);

  std::ofstream wav_file;
  std::uint64_t wav_data_bytes = 0;

  std::unique_ptr<hal::IAudioEncoder> aac_encoder;
  std::unique_ptr<ffmpeg::Muxer> muxer;
  std::vector<float> aac_pending;
  constexpr std::size_t kAacFrameSamples = 1024;

  if (is_m4a) {
    hal::AudioEncoderConfig enc_cfg;
    enc_cfg.codec = hal::AudioCodec::aac;
    enc_cfg.sample_rate = out_rate;
    enc_cfg.channel_count = out_ch;
    enc_cfg.channel_layout = out_layout;
    enc_cfg.bitrate = options.bitrate_bps;
    Status enc_st{};
    aac_encoder = create_extract_audio_encoder(options.backends, enc_cfg, enc_st);
    if (!aac_encoder || !enc_st.ok()) {
      return enc_st.ok() ? Status(ErrorCode::audio_encode_config_unsupported) : enc_st;
    }
    Expected<hal::AudioStreamParams> params = aac_encoder->stream_params();
    if (!params) {
      return params.error();
    }
    hal::StreamParams sp;
    sp.kind = hal::StreamKind::audio;
    sp.audio = params.value();
    muxer = std::make_unique<ffmpeg::Muxer>();
    hal::MuxOptions mux_opts;
    mux_opts.fast_start = true;
    if (const Status st = muxer->open(core::path_to_utf8(staged_path), "m4a",
                                      std::span<const hal::StreamParams>(&sp, 1), mux_opts);
        !st.ok()) {
      std::filesystem::remove(staged_path, ec);
      return st;
    }
    if (const Status st = muxer->write_header(); !st.ok()) {
      muxer->close();
      std::filesystem::remove(staged_path, ec);
      return st;
    }
  } else {
    wav_file.open(staged_path, std::ios::binary | std::ios::trunc);
    if (!wav_file) {
      return ErrorCode::container_open_failed;
    }
    const WavHeaderBuffer placeholder_hdr =
        build_wav_header(out_rate, out_ch, out_layout, is_f32, use_wav_extensible, 0);
    wav_file.write(reinterpret_cast<const char*>(placeholder_hdr.bytes),
                   static_cast<std::streamsize>(placeholder_hdr.size));
  }

  std::vector<float> resampled;
  std::vector<std::int16_t> pcm16;
  core::TokenContext tok_ctx;

  auto flush_aac_chunks = [&](bool flush_partial) -> Status {
    while (aac_pending.size() >= kAacFrameSamples * out_ch ||
           (flush_partial && !aac_pending.empty())) {
      const std::size_t frames =
          std::min<std::size_t>(kAacFrameSamples, aac_pending.size() / out_ch);
      const std::size_t sample_count = frames * out_ch;
      if (const Status st = aac_encoder->submit(
              std::span<const float>(aac_pending.data(), sample_count), frames, tok_ctx);
          !st.ok()) {
        return st;
      }
      aac_pending.erase(aac_pending.begin(),
                        aac_pending.begin() + static_cast<std::ptrdiff_t>(sample_count));
      for (;;) {
        Expected<ffmpeg::EncodedPacket> pkt = aac_encoder->next_packet(tok_ctx);
        if (!pkt) {
          if (pkt.error() == ErrorCode::not_ready) break;
          return pkt.error();
        }
        pkt.value().stream_index = 0;
        if (const Status st = muxer->submit_packet(pkt.value()); !st.ok()) {
          return st;
        }
      }
    }
    return {};
  };

  auto emit_pcm_block = [&](const hal::AudioDecodedBlock& block) -> Status {
    if (block.frame_count == 0 || !block.samples.valid()) {
      return {};
    }
    const core::ChannelLayout block_layout = resolve_layout(block.channel_layout, block.channel_count);
    if (block.sample_rate != src_rate || block.channel_count != src_ch ||
        block_layout.effective_mask() != src_layout.effective_mask()) {
      if (const Status reconf = converter.configure(
              ffmpeg::SampleFormat::f32_planar, block.sample_rate, block_layout,
              ffmpeg::SampleFormat::f32_interleaved, out_rate, out_layout);
          !reconf.ok()) {
        return reconf;
      }
      src_rate = block.sample_rate;
      src_ch = block.channel_count;
      src_layout = block_layout;
    }
    const std::chrono::nanoseconds block_dur(
        static_cast<std::int64_t>(block.frame_count) * 1'000'000'000LL /
        static_cast<std::int64_t>(block.sample_rate));
    const std::chrono::nanoseconds block_end = block.pts + block_dur;
    if (block_end <= options.start) {
      return {};
    }
    if (options.end > std::chrono::nanoseconds::zero() && block.pts >= options.end) {
      return ErrorCode::container_eof;
    }

    const std::size_t max_out =
        std::max<std::size_t>(converter.max_output_frames(block.frame_count), 1U);
    resampled.resize(max_out * out_ch);
    const std::span<const float> planar_in(block.samples.as<float>(),
                                           block.frame_count * block.channel_count);
    Expected<std::size_t> got = converter.convert(planar_in, block.frame_count, resampled, max_out);
    if (!got) {
      return got.error();
    }
    std::size_t out_frames = got.value();
    std::size_t skip_frames = 0;
    if (block.pts < options.start) {
      const auto delta_ns = (options.start - block.pts).count();
      skip_frames = static_cast<std::size_t>(
          std::min<std::int64_t>(static_cast<std::int64_t>(out_frames),
                                 delta_ns * static_cast<std::int64_t>(out_rate) / 1'000'000'000LL));
    }
    if (options.end > std::chrono::nanoseconds::zero() && block_end > options.end) {
      const auto keep_ns = std::max<std::int64_t>(0, (options.end - block.pts).count());
      const auto max_keep = static_cast<std::size_t>(
          keep_ns * static_cast<std::int64_t>(out_rate) / 1'000'000'000LL);
      out_frames = std::min(out_frames, max_keep);
    }
    if (skip_frames >= out_frames) {
      return {};
    }
    const std::size_t keep_frames = out_frames - skip_frames;
    const float* start_ptr = resampled.data() + skip_frames * out_ch;
    const std::size_t total_samples = keep_frames * out_ch;

    if (is_m4a) {
      aac_pending.insert(aac_pending.end(), start_ptr, start_ptr + total_samples);
      return flush_aac_chunks(/*flush_partial=*/false);
    }
    if (is_f32) {
      const std::size_t bytes = total_samples * sizeof(float);
      wav_file.write(reinterpret_cast<const char*>(start_ptr), static_cast<std::streamsize>(bytes));
      wav_data_bytes += bytes;
    } else {
      pcm16.resize(total_samples);
      for (std::size_t i = 0; i < total_samples; ++i) {
        const float clamped = std::clamp(start_ptr[i], -1.0F, 1.0F);
        pcm16[i] = static_cast<std::int16_t>(std::lrint(clamped * 32767.0F));
      }
      const std::size_t bytes = total_samples * sizeof(std::int16_t);
      wav_file.write(reinterpret_cast<const char*>(pcm16.data()),
                     static_cast<std::streamsize>(bytes));
      wav_data_bytes += bytes;
    }
    return wav_file.good() ? Status{} : Status(ErrorCode::container_write_failed);
  };

  Status run_status{};
  bool reached_end = false;
  auto drain_decoder = [&]() {
    for (;;) {
      Expected<hal::AudioDecodedBlock> block = core::sync_wait(decoder->retrieve(tok_ctx));
      if (!block) {
        if (block.error() == ErrorCode::not_ready || block.error() == ErrorCode::container_eof) {
          break;
        }
        run_status = block.error();
        break;
      }
      const Status em = emit_pcm_block(block.value());
      if (em.error() == ErrorCode::container_eof) {
        reached_end = true;
        break;
      }
      if (!em.ok()) {
        run_status = em;
        break;
      }
    }
  };

  while (!reached_end && run_status.ok()) {
    Expected<ffmpeg::EncodedPacket> pkt =
        core::sync_wait(reader.next_packet(hal::StreamKind::audio));
    if (!pkt) {
      if (pkt.error() == ErrorCode::container_eof) {
        if (const Status eos = decoder->signal_end_of_stream(); !eos.ok()) {
          run_status = eos;
        } else {
          drain_decoder();
        }
        break;
      }
      run_status = pkt.error();
      break;
    }
    if (const Status sub = decoder->submit_packet(pkt.value()); !sub.ok()) {
      run_status = sub;
      break;
    }
    drain_decoder();
  }

  if (is_m4a) {
    if (run_status.ok()) run_status = flush_aac_chunks(/*flush_partial=*/true);
    if (run_status.ok()) {
      run_status = aac_encoder->flush();
      if (run_status.ok()) {
        for (;;) {
          Expected<ffmpeg::EncodedPacket> pkt = aac_encoder->next_packet(tok_ctx);
          if (!pkt) {
            if (pkt.error() == ErrorCode::not_ready || pkt.error() == ErrorCode::container_eof) {
              break;
            }
            run_status = pkt.error();
            break;
          }
          pkt.value().stream_index = 0;
          if (const Status st = muxer->submit_packet(pkt.value()); !st.ok()) {
            run_status = st;
            break;
          }
        }
      }
    }
    if (run_status.ok()) run_status = muxer->write_trailer();
    muxer->close();
    muxer.reset();
    aac_encoder.reset();
  } else {
    if (run_status.ok()) {
      const WavHeaderBuffer final_hdr = build_wav_header(
          out_rate, out_ch, out_layout, is_f32, use_wav_extensible, wav_data_bytes);
      wav_file.seekp(0, std::ios::beg);
      wav_file.write(reinterpret_cast<const char*>(final_hdr.bytes),
                     static_cast<std::streamsize>(final_hdr.size));
      wav_file.flush();
      if (!wav_file.good()) run_status = ErrorCode::container_write_failed;
    }
    wav_file.close();
  }

  if (!run_status.ok()) {
    std::filesystem::remove(staged_path, ec);
    return run_status;
  }
  return atomic_replace_path(staged_path, target_path);
}

}  // namespace yacut::editor
