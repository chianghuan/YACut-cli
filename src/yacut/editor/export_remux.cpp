// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/export_remux.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/platform/atomic_file.hpp"
#include "yacut/editor/export_committers.hpp"
#include "yacut/ffmpeg/audio_encoder.hpp"
#include "yacut/ffmpeg/media_stream_reader.hpp"
#include "yacut/ffmpeg/muxer.hpp"
#include "yacut/ffmpeg/sample_converter.hpp"

namespace yacut::editor::detail {
namespace {

constexpr std::chrono::nanoseconds kRemuxAudioInterleaveLead = std::chrono::milliseconds(200);
constexpr std::int64_t kNsPerSec = 1'000'000'000LL;

std::unique_ptr<hal::IAudioEncoder> try_create_registered_audio_encoder(
    const core::BackendRegistry& backends, std::string_view name,
    const hal::AudioEncoderConfig& cfg) {
  core::Expected<std::unique_ptr<core::Backend>> created =
      backends.create(core::BackendKind::audio_encoder, name);
  if (!created || !created.value()) {
    return nullptr;
  }
  auto* backend = dynamic_cast<hal::AudioEncoderBackend*>(created.value().get());
  if (backend == nullptr) {
    return nullptr;
  }
  std::unique_ptr<hal::IAudioEncoder> enc = backend->take_encoder();
  if (!enc) {
    return nullptr;
  }
  if (!enc->configure(cfg).ok()) {
    return nullptr;
  }
  return enc;
}

std::chrono::nanoseconds ticks_to_ns(std::int64_t ticks, std::uint32_t timescale) noexcept {
  if (timescale == 0U) {
    return std::chrono::nanoseconds::zero();
  }
  const std::int64_t den = static_cast<std::int64_t>(timescale);
  const std::int64_t whole = ticks / den;
  const std::int64_t rem = ticks % den;
  return std::chrono::nanoseconds{whole * kNsPerSec + (rem * kNsPerSec) / den};
}

struct ScannedSegment {
  std::vector<std::int64_t> local_frame_indices;
  std::uint64_t start_frame = 0;
};

struct ScannedVideoPlan {
  std::vector<ScannedSegment> segments;
  std::vector<std::vector<std::uint8_t>> parameter_sets;
  std::vector<std::uint8_t> extradata;
  std::int64_t global_min_slack_ticks = 0;
  std::uint64_t total_packets = 0;
};

core::Expected<ScannedVideoPlan> scan_video_segments(
    const std::vector<std::filesystem::path>& segments, const hal::ExportVideoTimeBase& video_tb,
    const std::atomic<bool>& cancel_requested) {
  ScannedVideoPlan plan;
  plan.segments.reserve(segments.size());

  std::uint64_t running_start_frame = 0;
  for (std::size_t k = 0; k < segments.size(); ++k) {
    if (cancel_requested.load(std::memory_order_acquire)) {
      return core::ErrorCode::cancelled;
    }

    ffmpeg::ReaderOptions opts;
    opts.subscribed_kinds = (1U << static_cast<unsigned>(ffmpeg::StreamKind::video));
    ffmpeg::MediaStreamReader reader(opts);
    auto opened = reader.open(core::path_to_utf8(segments[k]));
    if (!opened) {
      return opened.error();
    }
    const std::optional<std::uint8_t> vid_idx_opt = opened.value().video_stream_index;
    if (!vid_idx_opt.has_value()) {
      return core::ErrorCode::container_read_failed;
    }
    if (k == 0U) {
      const std::uint8_t vid_idx = *vid_idx_opt;
      for (const auto& s : opened.value().streams) {
        if (s.kind == ffmpeg::StreamKind::video && s.stream_index == vid_idx) {
          plan.parameter_sets.reserve(s.video.parameter_sets.size());
          for (const auto& ps : s.video.parameter_sets) {
            plan.parameter_sets.emplace_back(ps.begin(), ps.end());
          }
          plan.extradata.assign(s.video.extradata.begin(), s.video.extradata.end());
          break;
        }
      }
    }

    std::vector<std::chrono::nanoseconds> raw_pts;
    for (;;) {
      if (cancel_requested.load(std::memory_order_acquire)) {
        return core::ErrorCode::cancelled;
      }
      auto pkt = core::sync_wait(reader.next_packet(ffmpeg::StreamKind::video));
      if (!pkt) {
        if (pkt.error() == core::ErrorCode::container_eof) {
          break;
        }
        return pkt.error();
      }
      raw_pts.push_back(pkt.value().pts);
    }
    reader.close();

    if (raw_pts.empty()) {
      return core::ErrorCode::container_read_failed;
    }

    const std::chrono::nanoseconds seg_min_pts =
        *std::min_element(raw_pts.begin(), raw_pts.end());

    ScannedSegment seg;
    seg.start_frame = running_start_frame;
    seg.local_frame_indices.reserve(raw_pts.size());
    const double fps_scale = static_cast<double>(video_tb.fps_num) /
                             (1'000'000'000.0 * static_cast<double>(video_tb.fps_den));
    for (std::size_t j = 0; j < raw_pts.size(); ++j) {
      const double delta_ns = static_cast<double>((raw_pts[j] - seg_min_pts).count());
      const std::int64_t local_idx =
          std::max<std::int64_t>(0, static_cast<std::int64_t>(std::llround(delta_ns * fps_scale)));
      seg.local_frame_indices.push_back(local_idx);
      const std::int64_t slack =
          (local_idx - static_cast<std::int64_t>(j)) * video_tb.ticks_per_frame;
      plan.global_min_slack_ticks = std::min(plan.global_min_slack_ticks, slack);
    }

    running_start_frame += raw_pts.size();
    plan.segments.push_back(std::move(seg));
  }

  plan.total_packets = running_start_frame;
  return plan;
}

class ContinuousPcmAudioEncoder {
 public:
  core::Status init(const RemuxExportRequest& req, hal::AudioStreamParams& out_stream_params,
                    std::string& out_backend) {
    const core::Expected<ResolvedAudioFormat> resolved =
        resolve_audio_output_format(req.config.audio, req.audio_pcm_format);
    if (!resolved) {
      return resolved.error();
    }
    out_format_ = resolved.value();
    src_format_ = req.audio_pcm_format;
    total_src_frames_ = req.audio_pcm_frames;

    hal::AudioEncoderConfig a_cfg;
    a_cfg.codec = to_hal_audio_codec(req.config.audio.codec);
    a_cfg.sample_rate = out_format_.sample_rate;
    a_cfg.channel_count = out_format_.layout.channels;
    a_cfg.channel_layout = out_format_.layout;
    a_cfg.bitrate = req.config.audio.bitrate_bps;

    core::Status a_status{};
    encoder_ = create_export_audio_encoder(req.backends, req.config.audio, a_cfg, a_status);
    if (!encoder_ || !a_status.ok()) {
      return a_status.ok() ? core::Status(core::ErrorCode::audio_encode_config_unsupported)
                           : a_status;
    }
    out_backend = std::string(encoder_->backend_name());
    core::Expected<hal::AudioStreamParams> params = encoder_->stream_params();
    if (!params) {
      return params.error();
    }
    out_stream_params = params.value();

    const core::ChannelLayout in_layout = src_format_.effective_layout();
    if (src_format_.sample_rate != out_format_.sample_rate ||
        src_format_.channel_count != out_format_.layout.channels ||
        in_layout.effective_mask() != out_format_.layout.effective_mask()) {
      need_convert_ = true;
      if (const core::Status st = converter_.configure(
              ffmpeg::SampleFormat::f32_interleaved, src_format_.sample_rate, in_layout,
              ffmpeg::SampleFormat::f32_interleaved, out_format_.sample_rate, out_format_.layout);
          !st.ok()) {
        return st;
      }
    }
    norm_stage_.configure(req.norm_plan, out_format_.sample_rate, out_format_.layout.channels);

    pcm_file_.open(req.audio_pcm_path, std::ios::binary);
    if (!pcm_file_) {
      return core::ErrorCode::container_open_failed;
    }
    return {};
  }

  core::Status pump_up_to(std::chrono::nanoseconds target_ts, bool flush_all, ffmpeg::Muxer& muxer,
                          std::uint8_t audio_stream_idx,
                          const std::atomic<bool>& cancel_requested) {
    if (!encoder_) {
      return {};
    }
    const std::uint64_t target_frames =
        flush_all ? total_src_frames_
                  : std::min<std::uint64_t>(
                        total_src_frames_,
                        static_cast<std::uint64_t>(std::max<std::int64_t>(
                            0, core::time_to_sample(target_ts, src_format_.sample_rate))));

    core::TokenContext ctx{};
    ctx.output_kind = core::OutputKind::export_;

    while (frames_read_ < target_frames) {
      if (cancel_requested.load(std::memory_order_acquire)) {
        return core::ErrorCode::cancelled;
      }
      const std::uint64_t remaining = target_frames - frames_read_;
      if (!flush_all && remaining < static_cast<std::uint64_t>(kExportAudioBlockFrames)) {
        break;
      }
      const std::size_t chunk_frames = static_cast<std::size_t>(
          std::min<std::uint64_t>(static_cast<std::uint64_t>(kExportAudioBlockFrames), remaining));
      const std::size_t chunk_samples =
          chunk_frames * static_cast<std::size_t>(src_format_.channel_count);
      read_buf_.resize(chunk_samples);
      pcm_file_.read(reinterpret_cast<char*>(read_buf_.data()),
                     static_cast<std::streamsize>(chunk_samples * sizeof(float)));
      if (static_cast<std::size_t>(pcm_file_.gcount()) != chunk_samples * sizeof(float)) {
        return core::ErrorCode::container_read_failed;
      }
      frames_read_ += chunk_frames;

      std::span<const float> to_process(read_buf_.data(), chunk_samples);
      std::size_t process_frames = chunk_frames;
      if (need_convert_) {
        const std::size_t max_out =
            std::max<std::size_t>(converter_.max_output_frames(chunk_frames), 1U);
        resampled_.resize(max_out * static_cast<std::size_t>(out_format_.layout.channels));
        core::Expected<std::size_t> got =
            converter_.convert(to_process, chunk_frames, resampled_, max_out);
        if (!got) {
          return got.error();
        }
        if (got.value() == 0U) {
          continue;
        }
        process_frames = got.value();
        to_process = std::span<const float>(
            resampled_.data(),
            process_frames * static_cast<std::size_t>(out_format_.layout.channels));
      }

      const core::Status st = norm_stage_.process(
          to_process, process_frames,
          [&](std::span<const float> pcm, std::size_t out_frames) -> core::Status {
            return submit_and_drain(pcm, out_frames, ctx, muxer, audio_stream_idx);
          });
      if (!st.ok()) {
        return st;
      }
    }

    if (flush_all && !flushed_) {
      flushed_ = true;
      if (const core::Status st = norm_stage_.flush(
              [&](std::span<const float> pcm, std::size_t out_frames) -> core::Status {
                return submit_and_drain(pcm, out_frames, ctx, muxer, audio_stream_idx);
              });
          !st.ok()) {
        return st;
      }
      if (const core::Status st = encoder_->flush(ctx); !st.ok()) {
        return st;
      }
      if (const core::Status st = drain_encoder_to_muxer(
              [&] { return encoder_->next_packet(ctx); }, muxer, audio_stream_idx,
              /*stop_on_eof=*/true);
          !st.ok()) {
        return st;
      }
    }
    return {};
  }

  void close() noexcept {
    pcm_file_.close();
    encoder_.reset();
  }

 private:
  core::Status submit_and_drain(std::span<const float> pcm, std::size_t frames,
                                const core::TokenContext& ctx, ffmpeg::Muxer& muxer,
                                std::uint8_t stream_idx) {
    if (const core::Status st = encoder_->submit(pcm, frames, ctx); !st.ok()) {
      return st;
    }
    return drain_encoder_to_muxer([&] { return encoder_->next_packet(ctx); }, muxer, stream_idx,
                                  /*stop_on_eof=*/false);
  }

  std::unique_ptr<hal::IAudioEncoder> encoder_;
  core::AudioFormat src_format_{};
  ResolvedAudioFormat out_format_{};
  bool need_convert_ = false;
  ffmpeg::SampleConverter converter_;
  AudioNormalizationStage norm_stage_;
  std::ifstream pcm_file_;
  std::uint64_t total_src_frames_ = 0;
  std::uint64_t frames_read_ = 0;
  bool flushed_ = false;
  std::vector<float> read_buf_;
  std::vector<float> resampled_;
};

}  // namespace

hal::AudioCodec to_hal_audio_codec(AudioExportCodec codec) noexcept {
  switch (codec) {
    case AudioExportCodec::aac_lc:
      return hal::AudioCodec::aac;
    case AudioExportCodec::mp3:
      return hal::AudioCodec::mp3;
    case AudioExportCodec::pcm_s16le:
      return hal::AudioCodec::pcm_s16le;
    case AudioExportCodec::pcm_f32le:
      return hal::AudioCodec::pcm_f32le;
    case AudioExportCodec::flac:
      return hal::AudioCodec::flac;
    case AudioExportCodec::opus:
      return hal::AudioCodec::opus;
    case AudioExportCodec::alac:
      return hal::AudioCodec::alac;
  }
  return hal::AudioCodec::aac;
}

std::unique_ptr<hal::IAudioEncoder> create_export_audio_encoder(
    const core::BackendRegistry& backends, const ExportAudioOptions& opts,
    const hal::AudioEncoderConfig& cfg, core::Status& out_status) {
  std::unique_ptr<hal::IAudioEncoder> encoder;
  if (!opts.preferred_backend.empty()) {
    encoder = try_create_registered_audio_encoder(backends, opts.preferred_backend, cfg);
  } else {
    for (const core::BackendInfo& info : backends.available(core::BackendKind::audio_encoder)) {
      encoder = try_create_registered_audio_encoder(backends, info.name, cfg);
      if (encoder) {
        break;
      }
    }
  }
  if (encoder) {
    out_status = {};
    return encoder;
  }
  if (!opts.allow_software_fallback) {
    out_status = core::ErrorCode::audio_encode_config_unsupported;
    return nullptr;
  }
  auto fallback = std::make_unique<ffmpeg::AudioEncoder>();
  out_status = fallback->configure(cfg);
  if (!out_status.ok()) {
    return nullptr;
  }
  return fallback;
}

LoudnessNormalizationPlan build_loudness_plan_from_measured(double measured_lufs, float target_lufs,
                                                            float true_peak_limit_dbtp) noexcept {
  LoudnessNormalizationPlan plan{};
  plan.enabled = true;
  plan.measured_lufs = measured_lufs;
  plan.true_peak_limit_dbtp = true_peak_limit_dbtp;
  if (std::isfinite(measured_lufs) && measured_lufs > -70.0) {
    const double delta_db =
        std::clamp(static_cast<double>(target_lufs) - measured_lufs, -24.0, 24.0);
    plan.linear_gain = static_cast<float>(std::pow(10.0, delta_db / 20.0));
  } else {
    plan.linear_gain = 1.0F;
  }
  return plan;
}

core::Status remux_export_segments(const RemuxExportRequest& req) {
  const bool has_video = !req.video_segments.empty();
  const bool has_audio = !req.audio_pcm_path.empty() && req.audio_pcm_frames > 0U;
  if (!has_video && !has_audio) {
    return core::ErrorCode::invalid_argument;
  }

  // 1. 扫描所有视频分段：提取首段参数集/extradata 并计算全局单调 DTS 重排偏移下界。
  ScannedVideoPlan video_plan;
  if (has_video) {
    auto scanned = scan_video_segments(req.video_segments, req.video_tb, req.cancel_requested);
    if (!scanned) {
      return scanned.error();
    }
    video_plan = std::move(scanned.value());
  }

  // 2. 初始化单次连续音频编码器（若存在音频）。
  ContinuousPcmAudioEncoder audio_pump;
  hal::AudioStreamParams audio_stream_params{};
  std::string audio_backend;
  if (has_audio) {
    if (const core::Status st = audio_pump.init(req, audio_stream_params, audio_backend);
        !st.ok()) {
      return st;
    }
    if (req.out_active_audio_backend != nullptr) {
      *req.out_active_audio_backend = audio_backend;
    }
  }

  // 3. 配置并打开最终封装器（MP4/MOV 启用 fast_start 将 moov 前置）。
  std::vector<hal::StreamParams> streams;
  std::uint8_t video_stream_idx = 0;
  std::uint8_t audio_stream_idx = 0;
  std::vector<std::uint8_t> subtitle_stream_indices;

  if (has_video) {
    video_stream_idx = static_cast<std::uint8_t>(streams.size());
    hal::StreamParams vp;
    vp.kind = hal::StreamKind::video;
    vp.video.codec = req.config.video.codec;
    vp.video.profile = req.config.video.profile;
    vp.video.width = req.target_w;
    vp.video.height = req.target_h;
    vp.video.fps_numerator = req.video_tb.fps_num;
    vp.video.fps_denominator = req.video_tb.fps_den;
    vp.video.time_base_num = 1U;
    vp.video.time_base_den = req.video_tb.timescale;
    vp.video.frame_duration =
        ticks_to_ns(req.video_tb.ticks_per_frame, req.video_tb.timescale);
    vp.video.parameter_sets.reserve(video_plan.parameter_sets.size());
    for (const auto& ps : video_plan.parameter_sets) {
      vp.video.parameter_sets.emplace_back(ps.data(), ps.size());
    }
    vp.video.extradata = video_plan.extradata;
    vp.video.color = req.export_color;
    vp.video.hdr_metadata = req.config.video.hdr_metadata;
    vp.video.has_alpha = req.preserve_alpha;
    streams.push_back(std::move(vp));
  }
  if (has_audio) {
    audio_stream_idx = static_cast<std::uint8_t>(streams.size());
    hal::StreamParams ap;
    ap.kind = hal::StreamKind::audio;
    ap.audio = audio_stream_params;
    streams.push_back(std::move(ap));
  }
  if (req.subtitle_export.soft_mux_enabled) {
    subtitle_stream_indices.reserve(req.subtitle_export.soft_streams.size());
    for (const hal::SubtitleStreamParams& sp_params : req.subtitle_export.soft_streams) {
      subtitle_stream_indices.push_back(static_cast<std::uint8_t>(streams.size()));
      hal::StreamParams sp;
      sp.kind = hal::StreamKind::subtitle;
      sp.subtitle = sp_params;
      streams.push_back(std::move(sp));
    }
  }

  std::string mux_format = req.config.container.format;
  if (mux_format == "mkv") {
    mux_format = "matroska";
  }
  const bool is_mp4_family =
      (mux_format == "mp4" || mux_format == "mov" || mux_format == "m4a");
  hal::MuxOptions mux_opts;
  mux_opts.interleave = true;
  mux_opts.fast_start = req.config.container.fast_start && is_mp4_family;
  mux_opts.metadata = req.config.container.metadata;

  ffmpeg::Muxer muxer;
  if (const core::Status opened =
          muxer.open(core::path_to_utf8(req.output_staged_path), mux_format, streams, mux_opts);
      !opened.ok()) {
    audio_pump.close();
    return opened;
  }
  if (const core::Status hdr = muxer.write_header(); !hdr.ok()) {
    muxer.close();
    audio_pump.close();
    return hdr;
  }
  if (const core::Status sub_st =
          emit_soft_subtitle_packets(req.subtitle_export, subtitle_stream_indices, muxer);
      !sub_st.ok()) {
    muxer.close();
    audio_pump.close();
    return sub_st;
  }

  // 4. 包级零重编复制所有视频分段并交错推进单次连续音频编码。
  core::Status status{};
  if (has_video) {
    for (std::size_t k = 0; k < req.video_segments.size() && status.ok(); ++k) {
      ffmpeg::ReaderOptions opts;
      opts.subscribed_kinds = (1U << static_cast<unsigned>(ffmpeg::StreamKind::video));
      ffmpeg::MediaStreamReader reader(opts);
      auto opened = reader.open(core::path_to_utf8(req.video_segments[k]));
      if (!opened) {
        status = opened.error();
        break;
      }

      const ScannedSegment& seg_info = video_plan.segments[k];
      std::size_t pkt_idx = 0;
      for (;;) {
        if (req.cancel_requested.load(std::memory_order_acquire)) {
          status = core::ErrorCode::cancelled;
          break;
        }
        auto pkt_res = core::sync_wait(reader.next_packet(ffmpeg::StreamKind::video));
        if (!pkt_res) {
          if (pkt_res.error() == core::ErrorCode::container_eof) {
            break;
          }
          status = pkt_res.error();
          break;
        }
        if (pkt_idx >= seg_info.local_frame_indices.size()) {
          status = core::ErrorCode::container_read_failed;
          break;
        }

        hal::EncodedPacket pkt = std::move(pkt_res.value());
        const std::int64_t global_frame =
            static_cast<std::int64_t>(seg_info.start_frame) + seg_info.local_frame_indices[pkt_idx];
        const std::int64_t global_decode_slot =
            static_cast<std::int64_t>(seg_info.start_frame) + static_cast<std::int64_t>(pkt_idx);

        pkt.stream_index = video_stream_idx;
        pkt.kind = hal::StreamKind::video;
        pkt.time_base_num = 1U;
        pkt.time_base_den = req.video_tb.timescale;
        pkt.raw_pts = global_frame * req.video_tb.ticks_per_frame;
        pkt.raw_dts =
            global_decode_slot * req.video_tb.ticks_per_frame + video_plan.global_min_slack_ticks;
        pkt.raw_duration = req.video_tb.ticks_per_frame;
        pkt.pts = ticks_to_ns(pkt.raw_pts, req.video_tb.timescale);
        pkt.dts = ticks_to_ns(pkt.raw_dts, req.video_tb.timescale);

        if (const core::Status sub = muxer.submit_packet(pkt); !sub.ok()) {
          status = sub;
          break;
        }

        if (has_audio) {
          const std::chrono::nanoseconds lead_ts =
              std::max(std::chrono::nanoseconds::zero(), pkt.dts) + kRemuxAudioInterleaveLead;
          if (const core::Status a_st = audio_pump.pump_up_to(lead_ts, /*flush_all=*/false, muxer,
                                                              audio_stream_idx,
                                                              req.cancel_requested);
              !a_st.ok()) {
            status = a_st;
            break;
          }
        }
        ++pkt_idx;
      }
      reader.close();
    }
  }

  // 5. 冲刷尾部剩余音频 -> 写 trailer -> 关闭句柄。
  if (status.ok() && has_audio) {
    status = audio_pump.pump_up_to(std::chrono::nanoseconds::max(), /*flush_all=*/true, muxer,
                                   audio_stream_idx, req.cancel_requested);
  }
  if (status.ok()) {
    status = muxer.write_trailer();
  }
  muxer.close();
  audio_pump.close();
  return status;
}

core::Status finalize_wav_from_pcm(const std::filesystem::path& audio_pcm_path,
                                   const core::AudioFormat& audio_pcm_format,
                                   std::uint64_t audio_pcm_frames, const ExportAudioOptions& opts,
                                   const LoudnessNormalizationPlan& norm_plan,
                                   const std::filesystem::path& output_staged_path,
                                   const std::atomic<bool>& cancel_requested) {
  const core::Expected<ResolvedAudioFormat> resolved =
      resolve_audio_output_format(opts, audio_pcm_format);
  if (!resolved) {
    return resolved.error();
  }
  const bool use_f32 = (opts.codec == AudioExportCodec::pcm_f32le);
  const std::uint32_t out_rate = resolved.value().sample_rate;
  const core::ChannelLayout out_layout = resolved.value().layout;
  const std::uint32_t out_ch = out_layout.channels;
  const bool use_extensible =
      should_use_wav_extensible(out_ch, opts.channel_layout, out_layout);

  ffmpeg::SampleConverter converter;
  if (const core::Status conv_ok = converter.configure(
          ffmpeg::SampleFormat::f32_interleaved, audio_pcm_format.sample_rate,
          audio_pcm_format.effective_layout(), ffmpeg::SampleFormat::f32_interleaved, out_rate,
          out_layout);
      !conv_ok.ok()) {
    return conv_ok;
  }

  std::ifstream in(audio_pcm_path, std::ios::binary);
  if (!in) {
    return core::ErrorCode::container_open_failed;
  }
  std::ofstream wav(output_staged_path, std::ios::binary | std::ios::trunc);
  if (!wav) {
    return core::ErrorCode::container_open_failed;
  }

  const WavHeaderBuffer placeholder_hdr =
      build_wav_header(out_rate, out_ch, out_layout, use_f32, use_extensible, 0);
  wav.write(reinterpret_cast<const char*>(placeholder_hdr.bytes),
            static_cast<std::streamsize>(placeholder_hdr.size));

  AudioNormalizationStage norm_stage;
  norm_stage.configure(norm_plan, out_rate, out_ch);

  std::uint64_t data_bytes = 0;
  std::vector<float> read_buf;
  std::vector<float> resampled;
  std::vector<std::int16_t> pcm16;

  auto write_pcm = [&](std::span<const float> pcm, std::size_t frames) -> core::Status {
    const std::size_t total_samples = frames * static_cast<std::size_t>(out_ch);
    if (total_samples == 0U) {
      return {};
    }
    if (use_f32) {
      const std::size_t bytes = total_samples * sizeof(float);
      wav.write(reinterpret_cast<const char*>(pcm.data()), static_cast<std::streamsize>(bytes));
      data_bytes += bytes;
    } else {
      pcm16.resize(total_samples);
      for (std::size_t i = 0; i < total_samples; ++i) {
        const float clamped = std::clamp(pcm[i], -1.0F, 1.0F);
        pcm16[i] = static_cast<std::int16_t>(std::lrint(clamped * 32767.0F));
      }
      const std::size_t bytes = total_samples * sizeof(std::int16_t);
      wav.write(reinterpret_cast<const char*>(pcm16.data()), static_cast<std::streamsize>(bytes));
      data_bytes += bytes;
    }
    return wav.good() ? core::Status{} : core::Status(core::ErrorCode::container_write_failed);
  };

  core::Status err{};
  std::uint64_t frames_read = 0;
  while (frames_read < audio_pcm_frames && err.ok()) {
    if (cancel_requested.load(std::memory_order_acquire)) {
      err = core::ErrorCode::cancelled;
      break;
    }
    const std::size_t chunk_frames = static_cast<std::size_t>(std::min<std::uint64_t>(
        static_cast<std::uint64_t>(kExportAudioBlockFrames), audio_pcm_frames - frames_read));
    const std::size_t chunk_samples =
        chunk_frames * static_cast<std::size_t>(audio_pcm_format.channel_count);
    read_buf.resize(chunk_samples);
    in.read(reinterpret_cast<char*>(read_buf.data()),
            static_cast<std::streamsize>(chunk_samples * sizeof(float)));
    if (static_cast<std::size_t>(in.gcount()) != chunk_samples * sizeof(float)) {
      err = core::ErrorCode::container_read_failed;
      break;
    }
    frames_read += chunk_frames;

    const std::size_t max_out =
        std::max<std::size_t>(converter.max_output_frames(chunk_frames), 1U);
    resampled.resize(max_out * static_cast<std::size_t>(out_ch));
    core::Expected<std::size_t> got = converter.convert(
        std::span<const float>(read_buf.data(), chunk_samples), chunk_frames, resampled, max_out);
    if (!got) {
      err = got.error();
      break;
    }
    if (got.value() == 0U) {
      continue;
    }
    err = norm_stage.process(
        std::span<const float>(resampled.data(), got.value() * static_cast<std::size_t>(out_ch)),
        got.value(), write_pcm);
  }

  if (err.ok()) {
    err = norm_stage.flush(write_pcm);
  }
  if (err.ok()) {
    const WavHeaderBuffer final_hdr =
        build_wav_header(out_rate, out_ch, out_layout, use_f32, use_extensible, data_bytes);
    wav.seekp(0, std::ios::beg);
    wav.write(reinterpret_cast<const char*>(final_hdr.bytes),
              static_cast<std::streamsize>(final_hdr.size));
    wav.flush();
    if (!wav.good()) {
      err = core::ErrorCode::container_write_failed;
    }
  }
  wav.close();
  in.close();
  return err;
}

}  // namespace yacut::editor::detail
