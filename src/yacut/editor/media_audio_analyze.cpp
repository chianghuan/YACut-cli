// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/media_audio_analyze.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "yacut/core/audio_layout.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/runtime/request.hpp"
#include "yacut/editor/streaming_audio_analyzer.hpp"
#include "yacut/ffmpeg/media_stream_reader.hpp"
#include "yacut/ffmpeg/sample_converter.hpp"
#include "yacut/ffmpeg/soft_audio_decoder.hpp"
#include "yacut/hal/audio_decoder.hpp"

namespace yacut::editor {
namespace {

using core::ErrorCode;
using core::Expected;
using core::Status;

core::ChannelLayout resolve_layout(core::ChannelLayout layout, std::uint32_t channels) noexcept {
  if (layout.valid() && layout.channels == channels) {
    return layout;
  }
  return core::ChannelLayout::default_for_channels(channels);
}

}  // namespace

Expected<AudioAnalysisReport> analyze_media_audio(std::string_view media_path,
                                                  const AudioAnalyzeOptions& options) {
  if (media_path.empty() || options.peak_window_ms == 0U || options.min_silence_ms == 0U ||
      !std::isfinite(options.silence_threshold_db) || options.silence_threshold_db > 0.0F) {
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
  if (audio_stream == nullptr || audio_stream->audio.sample_rate == 0U ||
      audio_stream->audio.channel_count == 0U) {
    return ErrorCode::unsupported_format;
  }

  const std::uint32_t out_rate = audio_stream->audio.sample_rate;
  const core::ChannelLayout out_layout =
      resolve_layout(audio_stream->audio.channel_layout, audio_stream->audio.channel_count);
  const std::uint32_t out_ch = out_layout.channels;

  hal::AudioDecoderConfig dec_cfg;
  dec_cfg.codec = audio_stream->audio.codec_name;
  dec_cfg.sample_rate = audio_stream->audio.sample_rate;
  dec_cfg.channel_count = audio_stream->audio.channel_count;
  dec_cfg.channel_layout = out_layout;
  dec_cfg.bit_rate = audio_stream->audio.bit_rate;
  dec_cfg.block_align = audio_stream->audio.block_align;
  dec_cfg.bits_per_coded_sample = audio_stream->audio.bits_per_coded_sample;
  dec_cfg.parameter_sets = audio_stream->audio.parameter_sets;
  dec_cfg.initial_padding = audio_stream->audio.initial_padding;
  dec_cfg.trailing_padding = audio_stream->audio.trailing_padding;
  dec_cfg.seek_preroll = audio_stream->audio.seek_preroll;

  ffmpeg::FFmpegSoftAudioDecoder decoder;
  if (const Status cfg_st = decoder.configure(dec_cfg); !cfg_st.ok()) {
    return cfg_st.error();
  }

  std::uint32_t src_rate = out_rate;
  std::uint32_t src_ch = out_ch;
  core::ChannelLayout src_layout = out_layout;

  ffmpeg::SampleConverter converter;
  if (const Status conv_st = converter.configure(
          ffmpeg::SampleFormat::f32_planar, src_rate, src_layout,
          ffmpeg::SampleFormat::f32_interleaved, out_rate, out_layout);
      !conv_st.ok()) {
    return conv_st.error();
  }

  detail::StreamingAudioAnalyzer analyzer(out_rate, out_layout, options);
  std::vector<float> interleaved;
  core::TokenContext tok_ctx;

  auto consume_block = [&](const hal::AudioDecodedBlock& block) -> Status {
    if (block.frame_count == 0U || !block.samples.valid() ||
        block.sample_rate == 0U || block.channel_count == 0U) {
      return {};
    }
    const core::ChannelLayout block_layout =
        resolve_layout(block.channel_layout, block.channel_count);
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

    const std::size_t max_out =
        std::max<std::size_t>(converter.max_output_frames(block.frame_count), 1U);
    interleaved.resize(max_out * static_cast<std::size_t>(out_ch));
    const std::span<const float> planar_in(
        block.samples.as<float>(),
        block.frame_count * static_cast<std::size_t>(block.channel_count));
    Expected<std::size_t> got =
        converter.convert(planar_in, block.frame_count, interleaved, max_out);
    if (!got) {
      return got.error();
    }
    if (got.value() > 0U) {
      analyzer.process_interleaved(
          std::span<const float>(interleaved.data(),
                                 got.value() * static_cast<std::size_t>(out_ch)),
          got.value());
    }
    return {};
  };

  Status run_status{};
  auto drain_decoder = [&]() {
    for (;;) {
      Expected<hal::AudioDecodedBlock> block = core::sync_wait(decoder.retrieve(tok_ctx));
      if (!block) {
        if (block.error() == ErrorCode::not_ready || block.error() == ErrorCode::container_eof) {
          break;
        }
        run_status = block.error();
        break;
      }
      const Status st = consume_block(block.value());
      if (!st.ok()) {
        run_status = st;
        break;
      }
    }
  };

  while (run_status.ok()) {
    Expected<ffmpeg::EncodedPacket> pkt =
        core::sync_wait(reader.next_packet(hal::StreamKind::audio));
    if (!pkt) {
      if (pkt.error() == ErrorCode::container_eof) {
        if (const Status eos = decoder.signal_end_of_stream(); !eos.ok()) {
          run_status = eos;
        } else {
          drain_decoder();
        }
        break;
      }
      run_status = pkt.error();
      break;
    }
    if (const Status sub = decoder.submit_packet(pkt.value()); !sub.ok()) {
      run_status = sub;
      break;
    }
    drain_decoder();
  }

  if (!run_status.ok()) {
    return run_status.error();
  }
  return analyzer.finalize();
}

}  // namespace yacut::editor
