// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/export_wav.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <span>
#include <vector>

#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/platform/atomic_file.hpp"
#include "yacut/ffmpeg/sample_converter.hpp"

namespace yacut::editor::detail {
namespace {

class WavCommitter final : public core::IAudioCommitter {
 public:
  WavCommitter(ffmpeg::SampleConverter& conv, std::ofstream& out, std::uint32_t out_channels,
               bool use_f32, std::uint64_t& written_bytes)
      : conv_(conv),
        out_(out),
        out_channels_(out_channels),
        use_f32_(use_f32),
        written_bytes_(written_bytes) {}

  core::Status commit(const core::AudioRequest&, std::span<const float> interleaved_pcm,
                      std::size_t frames) override {
    if (frames == 0 || interleaved_pcm.empty()) {
      return {};
    }
    const std::size_t max_out = std::max<std::size_t>(conv_.max_output_frames(frames), 1U);
    resampled_.resize(max_out * out_channels_);
    core::Expected<std::size_t> got = conv_.convert(interleaved_pcm, frames, resampled_, max_out);
    if (!got) {
      return got.error();
    }
    const std::size_t total_samples = got.value() * out_channels_;
    if (total_samples == 0) {
      return {};
    }
    if (use_f32_) {
      const std::size_t bytes = total_samples * sizeof(float);
      out_.write(reinterpret_cast<const char*>(resampled_.data()),
                 static_cast<std::streamsize>(bytes));
      written_bytes_ += bytes;
    } else {
      pcm16_.resize(total_samples);
      for (std::size_t i = 0; i < total_samples; ++i) {
        const float clamped = std::clamp(resampled_[i], -1.0F, 1.0F);
        pcm16_[i] = static_cast<std::int16_t>(std::lrint(clamped * 32767.0F));
      }
      const std::size_t bytes = total_samples * sizeof(std::int16_t);
      out_.write(reinterpret_cast<const char*>(pcm16_.data()),
                 static_cast<std::streamsize>(bytes));
      written_bytes_ += bytes;
    }
    return out_.good() ? core::Status{} : core::Status(core::ErrorCode::container_write_failed);
  }

 private:
  ffmpeg::SampleConverter& conv_;
  std::ofstream& out_;
  std::uint32_t out_channels_ = 2;
  bool use_f32_ = false;
  std::uint64_t& written_bytes_;
  std::vector<float> resampled_;
  std::vector<std::int16_t> pcm16_;
};

}  // namespace

core::Expected<ResolvedAudioFormat> resolve_audio_output_format(
    const ExportAudioOptions& opts, const core::AudioFormat& source_fmt) noexcept {
  if (!opts.channel_layout.unspecified() && !opts.channel_layout.valid()) {
    return core::ErrorCode::invalid_argument;
  }
  ResolvedAudioFormat resolved;
  resolved.sample_rate = opts.sample_rate > 0 ? opts.sample_rate : source_fmt.sample_rate;
  resolved.layout = opts.channel_layout.valid()
                        ? opts.channel_layout
                        : core::ChannelLayout::default_for_channels(
                              opts.channel_count > 0 ? opts.channel_count : source_fmt.channel_count);
  return resolved;
}

core::Status pump_audio_range(AudioPipeline& audio, std::int64_t& next_sample,
                              std::int64_t target_sample, std::uint64_t run_epoch,
                              core::CancelView cancel_view,
                              const std::atomic<bool>& cancel_requested, bool flush_tail,
                              const AudioPumpProgress* progress) {
  const std::chrono::nanoseconds export_duration =
      progress != nullptr ? (progress->export_out - progress->export_in)
                          : std::chrono::nanoseconds::zero();
  while (next_sample < target_sample) {
    if (cancel_requested.load(std::memory_order_acquire)) {
      return core::ErrorCode::cancelled;
    }
    const std::int64_t remaining = target_sample - next_sample;
    // AAC 编码器要求非末帧必须严格满 1024 样本；未到尾部冲刷前不提交不足一块的零头。
    if (!flush_tail && remaining < kExportAudioBlockFrames) {
      break;
    }
    const std::int64_t count = std::min<std::int64_t>(kExportAudioBlockFrames, remaining);
    core::AudioRequest req =
        audio.make_request(core::SampleRange{next_sample, count}, run_epoch, cancel_view, 1.0, 1.0F,
                           false);
    const core::AudioResult res = core::sync_wait(audio.execute(req));
    if (res.status == core::ExecStatus::cancelled) {
      return core::ErrorCode::cancelled;
    }
    if (res.status == core::ExecStatus::failed) {
      return core::ErrorCode::audio_encode_failed;
    }
    next_sample += count;
    if (progress != nullptr && progress->on_block) {
      const std::chrono::nanoseconds cur_ts =
          std::min(core::sample_to_time(next_sample, progress->sample_rate), progress->export_out);
      const bool has_prog = export_duration.count() > 0;
      const double pct =
          has_prog ? std::clamp(static_cast<double>((cur_ts - progress->export_in).count()) /
                                    static_cast<double>(export_duration.count()),
                                0.0, 0.99)
                   : 0.0;
      progress->on_block(cur_ts, pct, has_prog);
    }
  }
  return {};
}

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
    const std::uint16_t fmt_tag = is_f32 ? 3U : 1U;  // 3=IEEE_FLOAT, 1=PCM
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
    const std::uint16_t fmt_tag = 0xFFFEU;  // WAVE_FORMAT_EXTENSIBLE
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

WavExportResult run_wav_export(const WavExportContext& ctx) {
  const core::AudioFormat afmt = ctx.graph.audio()->format();
  const core::Expected<ResolvedAudioFormat> resolved =
      resolve_audio_output_format(ctx.config.audio, afmt);
  if (!resolved) {
    return WavExportResult{ExportState::failed, resolved.error(), 0};
  }
  const bool use_f32 = (ctx.config.audio.codec == AudioExportCodec::pcm_f32le);
  const std::uint32_t out_rate = resolved.value().sample_rate;
  const core::ChannelLayout out_layout = resolved.value().layout;
  const std::uint32_t out_ch = out_layout.channels;
  const bool use_extensible =
      should_use_wav_extensible(out_ch, ctx.config.audio.channel_layout, out_layout);

  ffmpeg::SampleConverter converter;
  if (const core::Status conv_ok = converter.configure(
          ffmpeg::SampleFormat::f32_interleaved, afmt.sample_rate, afmt.effective_layout(),
          ffmpeg::SampleFormat::f32_interleaved, out_rate, out_layout);
      !conv_ok.ok()) {
    return WavExportResult{ExportState::failed, conv_ok, 0};
  }

  StagedFileGuard staged_guard(ctx.staged_path);
  std::ofstream wav(ctx.staged_path, std::ios::binary | std::ios::trunc);
  if (!wav) {
    return WavExportResult{ExportState::failed, core::ErrorCode::container_open_failed, 0};
  }

  // 预留 44 字节标准 RIFF/WAV 头或 68 字节 WAVEFORMATEXTENSIBLE 头，写完后回填长度。
  const WavHeaderBuffer placeholder_hdr =
      build_wav_header(out_rate, out_ch, out_layout, use_f32, use_extensible, 0);
  wav.write(reinterpret_cast<const char*>(placeholder_hdr.bytes),
            static_cast<std::streamsize>(placeholder_hdr.size));

  std::uint64_t data_bytes = 0;
  WavCommitter wav_committer(converter, wav, out_ch, use_f32, data_bytes);
  AudioSinkDetachGuard sink_guard(&ctx.graph, false);
  if (const core::Status attached = ctx.graph.audio()->attach_offline_sink(wav_committer);
      !attached.ok()) {
    return WavExportResult{ExportState::failed, attached, 0};
  }
  sink_guard.arm();

  if (const core::Status synced = ctx.graph.barrier().run(ctx.run_epoch, ctx.export_in);
      !synced.ok()) {
    return WavExportResult{ExportState::failed, synced, 0};
  }

  if (ctx.on_backend_ready) {
    ctx.on_backend_ready(use_f32 ? "pcm_wav_f32le" : "pcm_wav_s16le");
  }

  const std::int64_t end_sample = core::time_to_sample(ctx.export_out, afmt.sample_rate);
  std::int64_t cur_sample = core::time_to_sample(ctx.export_in, afmt.sample_rate);
  AudioPumpProgress progress{afmt.sample_rate, ctx.export_in, ctx.export_out, ctx.on_progress};
  core::Status wav_err = pump_audio_range(*ctx.graph.audio(), cur_sample, end_sample, ctx.run_epoch,
                                          ctx.cancel_view, ctx.cancel_requested,
                                          /*flush_tail=*/true, &progress);

  sink_guard.detach();
  if (wav_err.ok()) {
    const WavHeaderBuffer final_hdr =
        build_wav_header(out_rate, out_ch, out_layout, use_f32, use_extensible, data_bytes);
    wav.seekp(0, std::ios::beg);
    wav.write(reinterpret_cast<const char*>(final_hdr.bytes),
              static_cast<std::streamsize>(final_hdr.size));
    wav.flush();
    if (!wav.good()) {
      wav_err = core::ErrorCode::container_write_failed;
    }
  }
  wav.close();

  if (wav_err.ok() && !ctx.cancel_requested.load(std::memory_order_acquire)) {
    const core::Status replaced = core::atomic_replace_file(ctx.staged_path, ctx.output_path);
    if (replaced.ok()) {
      staged_guard.disarm();
      std::error_code ec;
      const std::uint64_t final_bytes =
          static_cast<std::uint64_t>(std::filesystem::file_size(ctx.output_path, ec));
      return WavExportResult{ExportState::completed, {}, final_bytes};
    }
    wav_err = replaced;
  }

  staged_guard.cleanup();
  if (ctx.cancel_requested.load(std::memory_order_acquire) ||
      wav_err.error() == core::ErrorCode::cancelled) {
    return WavExportResult{ExportState::cancelled, core::ErrorCode::cancelled, 0};
  }
  return WavExportResult{ExportState::failed, wav_err, 0};
}

}  // namespace yacut::editor::detail
