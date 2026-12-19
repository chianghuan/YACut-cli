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
#include "yacut/core/dsp/loudness.hpp"
#include "yacut/core/runtime/request.hpp"
#include "yacut/ffmpeg/media_stream_reader.hpp"
#include "yacut/ffmpeg/sample_converter.hpp"
#include "yacut/ffmpeg/soft_audio_decoder.hpp"
#include "yacut/hal/audio_decoder.hpp"

namespace yacut::editor {

namespace {

using core::ErrorCode;
using core::Expected;
using core::Status;

constexpr float kMinRmsDb = -120.0F;
constexpr double kMinRmsLinear = 1.0e-6;  // 20 * log10(1e-6) == -120 dB

core::ChannelLayout resolve_layout(core::ChannelLayout layout, std::uint32_t channels) noexcept {
  if (layout.valid() && layout.channels == channels) {
    return layout;
  }
  return core::ChannelLayout::default_for_channels(channels);
}

inline float sanitize_sample(float x) noexcept { return std::isfinite(x) ? x : 0.0F; }

inline std::int64_t frames_to_ms(std::uint64_t frames, std::uint32_t sample_rate) noexcept {
  return static_cast<std::int64_t>(
      std::llround(static_cast<double>(frames) * 1000.0 / static_cast<double>(sample_rate)));
}

class StreamingAudioAnalyzer final {
 public:
  StreamingAudioAnalyzer(std::uint32_t sample_rate, core::ChannelLayout layout,
                         const AudioAnalyzeOptions& options)
      : sample_rate_(sample_rate),
        channels_(layout.channels),
        options_(options),
        meter_(sample_rate, layout),
        hop_frames_(std::max<std::size_t>(
            1U, static_cast<std::size_t>(std::llround(static_cast<double>(sample_rate) * 0.1)))),
        window_frames_(std::max<std::uint64_t>(
            1U, static_cast<std::uint64_t>(std::llround(
                    static_cast<double>(sample_rate) *
                    static_cast<double>(options.peak_window_ms) * 0.001)))) {}

  void process_interleaved(std::span<const float> interleaved, std::size_t frames) {
    if (frames == 0 || interleaved.size() < frames * static_cast<std::size_t>(channels_)) {
      return;
    }

    // 1. Feed LoudnessMeter in chunks bounded by hop_frames_ (100ms) so every
    //    momentary (400ms) and short-term (3s) hop update is observed for peak tracking.
    std::size_t offset = 0;
    while (offset < frames) {
      const std::size_t chunk = std::min(frames - offset, hop_frames_);
      const std::span<const float> sub =
          interleaved.subspan(offset * static_cast<std::size_t>(channels_),
                              chunk * static_cast<std::size_t>(channels_));
      meter_.process_interleaved(sub, chunk);

      const double m_lufs = meter_.momentary_lufs();
      if (std::isfinite(m_lufs) && m_lufs > max_momentary_lufs_) {
        max_momentary_lufs_ = m_lufs;
      }
      const double s_lufs = meter_.short_term_lufs();
      if (std::isfinite(s_lufs) && s_lufs > max_short_term_lufs_) {
        max_short_term_lufs_ = s_lufs;
      }
      offset += chunk;
    }

    // 2. Accumulate waveform peak / RMS bins and stream silence detection.
    const std::size_t ch = static_cast<std::size_t>(channels_);
    for (std::size_t f = 0; f < frames; ++f) {
      const std::size_t base = f * ch;
      for (std::size_t c = 0; c < ch; ++c) {
        const float x = sanitize_sample(interleaved[base + c]);
        const float abs_x = std::fabs(x);
        if (abs_x > bin_peak_) {
          bin_peak_ = abs_x;
        }
        bin_sum_sq_ += static_cast<double>(x) * static_cast<double>(x);
      }
      ++bin_frames_;
      ++total_frames_;
      if (bin_frames_ >= window_frames_) {
        flush_bin();
      }
    }
  }

  AudioAnalysisReport finalize() {
    if (bin_frames_ > 0) {
      flush_bin();
    }
    flush_silence();

    AudioAnalysisReport report;
    report.duration_ms = frames_to_ms(total_frames_, sample_rate_);
    report.sample_rate = sample_rate_;
    report.channel_count = channels_;
    report.integrated_lufs = meter_.integrated_lufs();
    report.max_short_term_lufs = max_short_term_lufs_;
    report.max_momentary_lufs = max_momentary_lufs_;
    report.true_peak_dbtp = meter_.true_peak_dbtp();
    report.waveform_peaks = std::move(waveform_peaks_);
    report.silence_segments = std::move(silence_segments_);
    return report;
  }

 private:
  void flush_bin() {
    if (bin_frames_ == 0) {
      return;
    }
    const std::uint64_t end_frame = bin_start_frame_ + bin_frames_;
    const double mean_sq =
        bin_sum_sq_ / static_cast<double>(bin_frames_ * static_cast<std::uint64_t>(channels_));
    const double rms = (mean_sq > 0.0 && std::isfinite(mean_sq)) ? std::sqrt(mean_sq) : 0.0;
    const float rms_db = (rms <= kMinRmsLinear)
                             ? kMinRmsDb
                             : std::max(kMinRmsDb, static_cast<float>(20.0 * std::log10(rms)));

    WaveformPeakBin bin;
    bin.start_ms = frames_to_ms(bin_start_frame_, sample_rate_);
    bin.end_ms = frames_to_ms(end_frame, sample_rate_);
    bin.peak_linear = std::isfinite(bin_peak_) ? bin_peak_ : 0.0F;
    bin.rms_db = std::isfinite(rms_db) ? rms_db : kMinRmsDb;
    waveform_peaks_.push_back(bin);

    if (bin.rms_db <= options_.silence_threshold_db) {
      if (!in_silence_) {
        in_silence_ = true;
        silence_start_ms_ = bin.start_ms;
      }
      silence_end_ms_ = bin.end_ms;
    } else {
      flush_silence();
    }

    bin_start_frame_ = end_frame;
    bin_frames_ = 0;
    bin_peak_ = 0.0F;
    bin_sum_sq_ = 0.0;
  }

  void flush_silence() {
    if (!in_silence_) {
      return;
    }
    const std::int64_t dur_ms = silence_end_ms_ - silence_start_ms_;
    if (dur_ms >= static_cast<std::int64_t>(options_.min_silence_ms)) {
      silence_segments_.push_back(SilenceSegment{silence_start_ms_, silence_end_ms_, dur_ms});
    }
    in_silence_ = false;
  }

  std::uint32_t sample_rate_ = 48000U;
  std::uint32_t channels_ = 2U;
  AudioAnalyzeOptions options_{};
  core::LoudnessMeter meter_;
  std::size_t hop_frames_ = 4800U;
  std::uint64_t window_frames_ = 4800U;

  std::uint64_t total_frames_ = 0;
  std::uint64_t bin_start_frame_ = 0;
  std::uint64_t bin_frames_ = 0;
  float bin_peak_ = 0.0F;
  double bin_sum_sq_ = 0.0;

  double max_momentary_lufs_ = core::kSilenceLufs;
  double max_short_term_lufs_ = core::kSilenceLufs;

  bool in_silence_ = false;
  std::int64_t silence_start_ms_ = 0;
  std::int64_t silence_end_ms_ = 0;

  std::vector<WaveformPeakBin> waveform_peaks_;
  std::vector<SilenceSegment> silence_segments_;
};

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

  StreamingAudioAnalyzer analyzer(out_rate, out_layout, options);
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
