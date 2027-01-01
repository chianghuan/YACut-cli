// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/audio_pipeline.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "yacut/core/audio_layout.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/dsp/time_stretcher.hpp"
#include "yacut/core/runtime/run_on.hpp"
#include "yacut/ffmpeg/media_stream_reader.hpp"
#include "yacut/ffmpeg/sample_converter.hpp"
#include "yacut/ffmpeg/soft_audio_decoder.hpp"
#include "yacut/hal/audio_decoder.hpp"

namespace yacut::editor {
namespace {

using core::AudioBlock;
using core::AudioClipRequest;
using core::AudioFormat;
using core::AudioRequest;
using core::AudioResult;
using core::ErrorCode;
using core::Expected;
using core::ExecError;
using core::Status;
using ffmpeg::StreamKind;

// 倒放分段正向解码窗口：每次正向解码 2 秒（48kHz stereo float32 ≈ 768 KB），
// 兼顾任意长素材倒放与极低恒定内存占用。
constexpr std::chrono::nanoseconds kReverseWindowDuration = std::chrono::seconds(2);
// AAC/MP3 等 MDCT 解码器 flush 后前 1~2 帧处于 overlap-add 预热期，seek 时提前预滚 100ms
// 让解码器在进入有效读取区间前完全稳定，消除 seek/倒放切窗时的咔哒爆音。
constexpr std::chrono::nanoseconds kDecoderPrerollMargin = std::chrono::milliseconds(100);
// 正放滑窗跳跃阈值：目标超前或落后超出该值时执行 seek，避免线性空解码。
constexpr std::chrono::nanoseconds kForwardSeekThreshold = std::chrono::milliseconds(250);
// 正放滑窗尾部保留余量（允许轻微回访/重采样边界对齐）。
constexpr std::chrono::nanoseconds kForwardRetainMargin = std::chrono::milliseconds(50);

// 已转换为目标输出格式（planar float32）的连续源时间 PCM 窗口。
struct DecodedPcmWindow {
  AudioFormat format{};
  std::chrono::nanoseconds origin_ts{0};
  std::int64_t trimmed_frames = 0;
  std::size_t frames = 0;
  std::vector<std::vector<float>> channels;  // [channel][frame]
  bool valid = false;

  void clear() {
    trimmed_frames = 0;
    frames = 0;
    for (auto& ch : channels) {
      ch.clear();
    }
    valid = false;
  }

  std::chrono::nanoseconds start_ts() const noexcept {
    if (!valid || !format.valid()) {
      return origin_ts;
    }
    return origin_ts + core::sample_to_time(trimmed_frames, format.sample_rate);
  }

  std::chrono::nanoseconds end_ts() const noexcept {
    if (!valid || !format.valid()) {
      return origin_ts;
    }
    return origin_ts +
           core::sample_to_time(trimmed_frames + static_cast<std::int64_t>(frames),
                                format.sample_rate);
  }

  void ensure_channels(AudioFormat fmt) {
    if (format != fmt || channels.size() != fmt.channel_count) {
      format = fmt;
      channels.assign(fmt.channel_count, {});
      trimmed_frames = 0;
      frames = 0;
      valid = false;
    }
  }

  // channel_stride 是平面缓冲中相邻声道的样本步长（注意：SampleConverter 输出时按
  // out_capacity 而非 out_frames 分段，必须用真实 stride 读取右声道，否则每帧开头串入垃圾样本！）。
  void append_planar(std::chrono::nanoseconds block_pts, const float* planar_data,
                     std::size_t block_frames, std::size_t channel_stride, AudioFormat fmt) {
    if (block_frames == 0 || !fmt.valid()) {
      return;
    }
    ensure_channels(fmt);

    constexpr std::chrono::milliseconds kDriftTolerance{2};
    constexpr std::chrono::seconds kMaxPadGap{2};

    std::size_t src_offset = 0;
    if (!valid) {
      origin_ts = block_pts;
      trimmed_frames = 0;
      valid = true;
    } else {
      const std::chrono::nanoseconds drift = block_pts - end_ts();
      if (drift > kDriftTolerance) {
        if (drift <= kMaxPadGap) {
          // 中小正向空洞（如 edit list 静音段、DISCARD 裁切或丢包）：补静音对齐时间轴。
          const std::int64_t pad_samples = core::time_to_sample(drift, fmt.sample_rate);
          if (pad_samples > 0) {
            const auto pad_count = static_cast<std::size_t>(pad_samples);
            for (std::uint32_t c = 0; c < fmt.channel_count; ++c) {
              channels[c].insert(channels[c].end(), pad_count, 0.0F);
            }
            frames += pad_count;
          }
        } else {
          // 大跨度不连续：重锚定窗口起点，避免无界分配静音缓冲。
          clear();
          origin_ts = block_pts;
          valid = true;
        }
      } else if (drift < -kDriftTolerance) {
        // 负向重叠/回退：跳过已覆盖的前导样本；整块早于当前窗口尾部时直接丢弃。
        const std::int64_t overlap = core::time_to_sample(-drift, fmt.sample_rate);
        if (overlap >= static_cast<std::int64_t>(block_frames)) {
          return;
        }
        if (overlap > 0) {
          src_offset = static_cast<std::size_t>(overlap);
        }
      }
    }

    const std::size_t copy_frames = block_frames - src_offset;
    for (std::uint32_t c = 0; c < fmt.channel_count; ++c) {
      const float* src = planar_data + static_cast<std::size_t>(c) * channel_stride + src_offset;
      channels[c].insert(channels[c].end(), src, src + copy_frames);
    }
    frames += copy_frames;
  }

  void trim_before(std::chrono::nanoseconds cutoff) {
    const std::chrono::nanoseconds cur_start = start_ts();
    if (!valid || cutoff <= cur_start || !format.valid()) {
      return;
    }
    const std::int64_t drop_samples = core::time_to_sample(cutoff - cur_start, format.sample_rate);
    if (drop_samples <= 0) {
      return;
    }
    const std::size_t to_drop =
        std::min<std::size_t>(static_cast<std::size_t>(drop_samples), frames);
    if (to_drop == 0) {
      return;
    }
    for (auto& ch : channels) {
      ch.erase(ch.begin(), ch.begin() + static_cast<std::ptrdiff_t>(to_drop));
    }
    frames -= to_drop;
    trimmed_frames += static_cast<std::int64_t>(to_drop);
    if (frames == 0) {
      valid = false;
    }
  }

  // 在源时刻 source_ts 处做线性插值采样（超出范围返回 0.0f）。
  float sample_at(std::uint32_t channel, std::chrono::nanoseconds source_ts) const noexcept {
    if (!valid || frames == 0 || channel >= channels.size() || !format.valid()) {
      return 0.0F;
    }
    const long double rel_ns = static_cast<long double>((source_ts - start_ts()).count());
    const long double pos =
        rel_ns * static_cast<long double>(format.sample_rate) / 1'000'000'000.0L;
    if (pos < 0.0L || pos >= static_cast<long double>(frames)) {
      return 0.0F;
    }
    const auto idx0 = static_cast<std::size_t>(pos);
    const std::size_t idx1 = std::min(idx0 + 1, frames - 1);
    const float frac = static_cast<float>(pos - static_cast<long double>(idx0));
    const auto& ch = channels[channel];
    return ch[idx0] * (1.0F - frac) + ch[idx1] * frac;
  }
};

core::ChannelLayout resolve_channel_layout(core::ChannelLayout layout,
                                           std::uint32_t channels) noexcept {
  if (layout.valid() && layout.channels == channels) {
    return layout;
  }
  return core::ChannelLayout::default_for_channels(channels);
}

std::unique_ptr<hal::IAudioDecoder> create_configured_audio_decoder(
    const core::BackendRegistry& backends, const hal::AudioDecoderConfig& config,
    Status& out_status, bool force_software = false) {
  if (!force_software) {
    for (const core::BackendInfo& info : backends.available(core::BackendKind::audio_decoder)) {
      Expected<std::unique_ptr<core::Backend>> created =
          backends.create(core::BackendKind::audio_decoder, info.name);
      if (!created || !created.value()) {
        continue;
      }
      auto* backend = dynamic_cast<hal::AudioDecoderBackend*>(created.value().get());
      if (backend == nullptr) {
        continue;
      }
      std::unique_ptr<hal::IAudioDecoder> candidate = backend->take_decoder();
      if (!candidate) {
        continue;
      }
      if (candidate->configure(config).ok()) {
        out_status = {};
        return candidate;
      }
    }
  }

  auto fallback = std::make_unique<ffmpeg::FFmpegSoftAudioDecoder>();
  out_status = fallback->configure(config);
  if (!out_status.ok()) {
    return nullptr;
  }
  return fallback;
}

const ffmpeg::StreamInfo* find_first_audio_stream(const ffmpeg::ContainerInfo& info) noexcept {
  for (const ffmpeg::StreamInfo& stream : info.streams) {
    if (stream.kind == StreamKind::audio) {
      return &stream;
    }
  }
  return nullptr;
}

hal::AudioDecoderConfig build_audio_decoder_config(const ffmpeg::StreamInfo& audio,
                                                   core::ChannelLayout in_layout) {
  hal::AudioDecoderConfig dec_cfg;
  dec_cfg.codec = audio.audio.codec_name;
  dec_cfg.sample_rate = audio.audio.sample_rate;
  dec_cfg.channel_count = audio.audio.channel_count;
  dec_cfg.channel_layout = in_layout;
  dec_cfg.bit_rate = audio.audio.bit_rate;
  dec_cfg.block_align = audio.audio.block_align;
  dec_cfg.bits_per_coded_sample = audio.audio.bits_per_coded_sample;
  dec_cfg.parameter_sets = audio.audio.parameter_sets;
  dec_cfg.initial_padding = audio.audio.initial_padding;
  dec_cfg.trailing_padding = audio.audio.trailing_padding;
  dec_cfg.seek_preroll = audio.audio.seek_preroll;
  return dec_cfg;
}

struct StretchState {
  core::dsp::TimeStretcher stretcher;
  bool active = false;
  core::ClipId clip_id = 0;
  bool reversed = false;
  std::chrono::nanoseconds expected_timeline_start{0};
  std::chrono::nanoseconds fed_source_ts{0};
  std::vector<std::vector<float>> feed_channels;
  std::vector<float*> feed_ptrs;
  std::vector<std::vector<float>> pop_channels;
  std::vector<float*> pop_ptrs;

  void ensure_scratch(std::uint32_t channels, std::size_t feed_frames, std::size_t pop_frames) {
    if (feed_channels.size() != channels) {
      feed_channels.assign(channels, {});
      feed_ptrs.resize(channels, nullptr);
    }
    for (std::uint32_t c = 0; c < channels; ++c) {
      feed_channels[c].resize(feed_frames);
      feed_ptrs[c] = feed_channels[c].data();
    }
    if (pop_channels.size() != channels) {
      pop_channels.assign(channels, {});
      pop_ptrs.resize(channels, nullptr);
    }
    for (std::uint32_t c = 0; c < channels; ++c) {
      pop_channels[c].resize(pop_frames);
      pop_ptrs[c] = pop_channels[c].data();
    }
  }
};

bool should_time_stretch(const AudioClipRequest& clip) noexcept {
  return clip.preserve_pitch && std::isfinite(clip.effective_speed) &&
         std::fabs(clip.effective_speed - 1.0) > 1e-4;
}

bool is_high_speed_auto_mute(const AudioClipRequest& clip) noexcept {
  return std::isfinite(clip.effective_speed) &&
         clip.effective_speed > core::dsp::TimeStretcher::kMaxSpeed;
}

core::dsp::TimeStretcherQuality select_stretch_quality(core::OutputKind output_kind) noexcept {
  if (output_kind == core::OutputKind::export_) {
    return core::dsp::TimeStretcherQuality::default_quality;
  }
  return core::dsp::TimeStretcherQuality::realtime_cheaper;
}

int compute_max_feed_iterations(std::size_t out_frames, double speed,
                                std::size_t input_latency, std::size_t output_latency,
                                std::size_t feed_chunk) noexcept {
  const double safe_speed =
      (std::isfinite(speed) && speed > 0.0)
          ? std::clamp(speed, core::dsp::TimeStretcher::kMinSpeed,
                       core::dsp::TimeStretcher::kMaxSpeed)
          : 1.0;
  const double latency_in =
      static_cast<double>(input_latency) + static_cast<double>(output_latency) * safe_speed;
  const double needed_in = static_cast<double>(out_frames) * safe_speed + latency_in;
  const auto iters = static_cast<std::int64_t>(
      std::ceil(needed_in / static_cast<double>(std::max<std::size_t>(1U, feed_chunk))));
  constexpr std::int64_t kMargin = 8;
  return static_cast<int>(std::clamp<std::int64_t>(iters + kMargin, 16, 4096));
}

bool is_stretch_continuous(const StretchState& st, const AudioClipRequest& clip, AudioFormat fmt,
                           core::dsp::TimeStretcherQuality quality) noexcept {
  if (!st.active || st.clip_id != clip.clip_id || st.reversed != clip.reversed) {
    return false;
  }
  if (st.stretcher.sample_rate() != fmt.sample_rate ||
      st.stretcher.channel_count() != fmt.channel_count ||
      st.stretcher.quality_mode() != quality) {
    return false;
  }
  const auto delta = clip.slice_timeline_start - st.expected_timeline_start;
  const auto abs_delta = (delta >= std::chrono::nanoseconds::zero()) ? delta : -delta;
  return abs_delta <= std::chrono::milliseconds(5);
}

void reset_or_update_stretch(StretchState& st, const AudioClipRequest& clip, AudioFormat fmt,
                             core::dsp::TimeStretcherQuality quality,
                             std::chrono::nanoseconds start_source_ts, bool force_reset) {
  const bool format_changed = st.stretcher.sample_rate() != fmt.sample_rate ||
                              st.stretcher.channel_count() != fmt.channel_count ||
                              st.stretcher.quality_mode() != quality;
  if (format_changed) {
    st.stretcher.configure(fmt.sample_rate, fmt.channel_count, quality);
  }
  if (force_reset || format_changed || !is_stretch_continuous(st, clip, fmt, quality)) {
    st.stretcher.reset();
    st.stretcher.set_speed(clip.effective_speed);
    st.active = true;
    st.clip_id = clip.clip_id;
    st.reversed = clip.reversed;
    st.fed_source_ts = start_source_ts;
  } else {
    st.stretcher.set_speed(clip.effective_speed);
  }
}

// 片段增益包络与淡入淡出求值上下文（支持 L1 热更与关键帧动画）。
struct ClipEnvelopeContext {
  const AudioClipRequest* clip = nullptr;
  const core::EffectParams* params = nullptr;
  long double out_sample_ns = 0.0L;
  std::int64_t fade_in_ns = 0;
  std::int64_t fade_out_ns = 0;
  bool has_fade = false;
  bool animated = false;

  static ClipEnvelopeContext make(const AudioClipRequest& in_clip, AudioFormat output_format,
                                  const core::EffectParams* in_params) noexcept {
    ClipEnvelopeContext ctx;
    ctx.clip = &in_clip;
    ctx.params = in_params;
    const long double transport_scale =
        (in_clip.clip_speed > 0.0 && std::isfinite(in_clip.effective_speed) &&
         in_clip.effective_speed > 0.0)
            ? static_cast<long double>(in_clip.effective_speed / in_clip.clip_speed)
            : 1.0L;
    ctx.out_sample_ns = output_format.sample_rate > 0
                            ? (1'000'000'000.0L * transport_scale /
                               static_cast<long double>(output_format.sample_rate))
                            : 0.0L;
    // 优先从 EffectParams 读取实时淡入/淡出时长（支持 L1 热更），未覆盖时回落 Clip 静态值。
    ctx.fade_in_ns = in_clip.fade_in.count();
    ctx.fade_out_ns = in_clip.fade_out.count();
    if (in_params != nullptr) {
      if (const auto* ca = in_params->find_clip_audio(in_clip.track, in_clip.clip_id);
          ca != nullptr) {
        ctx.fade_in_ns = ca->fade_in_ms > 0 ? ca->fade_in_ms * 1'000'000LL : 0LL;
        ctx.fade_out_ns = ca->fade_out_ms > 0 ? ca->fade_out_ms * 1'000'000LL : 0LL;
      }
    }
    ctx.has_fade = (ctx.fade_in_ns > 0 || ctx.fade_out_ns > 0);
    ctx.animated =
        (in_params != nullptr) && in_params->is_audio_animated(in_clip.track, in_clip.clip_id);
    return ctx;
  }

  float eval_gain_at(std::int64_t sample_index) const noexcept {
    if (params == nullptr) {
      return clip->gain;
    }
    const std::int64_t t_ns =
        clip->slice_timeline_start.count() +
        static_cast<std::int64_t>(out_sample_ns * static_cast<long double>(sample_index));
    const double t_ms = static_cast<double>(t_ns) / 1'000'000.0;
    const double local_ms =
        static_cast<double>(t_ns - clip->clip_timeline_start.count()) / 1'000'000.0;
    return params->eval_audio_gain(clip->track, clip->clip_id, t_ms, local_ms).value_or(clip->gain);
  }

  float apply_fade(std::int64_t sample_index, float gain) const noexcept {
    if (!has_fade) {
      return gain;
    }
    const std::int64_t t_ns =
        clip->slice_timeline_start.count() +
        static_cast<std::int64_t>(out_sample_ns * static_cast<long double>(sample_index));
    if (fade_in_ns > 0) {
      const std::int64_t from_start = t_ns - clip->clip_timeline_start.count();
      if (from_start < fade_in_ns) {
        gain *= std::clamp(static_cast<float>(from_start) / static_cast<float>(fade_in_ns), 0.0F,
                           1.0F);
      }
    }
    if (fade_out_ns > 0) {
      const std::int64_t to_end = clip->clip_timeline_end.count() - t_ns;
      if (to_end < fade_out_ns) {
        gain *= std::clamp(static_cast<float>(to_end) / static_cast<float>(fade_out_ns), 0.0F,
                           1.0F);
      }
    }
    return gain;
  }
};

template <typename SampleFn>
float mix_static_gain_into(const ClipEnvelopeContext& env_ctx, const AudioClipRequest& clip,
                           AudioBlock& output, float cur_gain, SampleFn&& get_sample) {
  const std::uint32_t channels = output.format.channel_count;
  const std::int64_t frames = clip.output_frames;
  const std::int64_t offset = clip.output_offset;

  // 静态/热更路径：相邻 Block 增益无跳变走常数快速路径；发生热更跳变或 mute 切换时做 ~5ms 线性爬坡防爆音。
  const float target_gain = env_ctx.eval_gain_at(0);
  const bool need_ramp = std::fabs(target_gain - cur_gain) > 1e-5F;
  const std::int64_t ramp_frames =
      need_ramp ? std::min<std::int64_t>(
                      frames, std::max<std::int64_t>(
                                  64, static_cast<std::int64_t>(output.format.sample_rate) / 200))
                : 0;
  const float ramp_step =
      (ramp_frames > 0) ? ((target_gain - cur_gain) / static_cast<float>(ramp_frames)) : 0.0F;
  for (std::int64_t i = 0; i < frames; ++i) {
    const float g =
        (i < ramp_frames) ? (cur_gain + ramp_step * static_cast<float>(i + 1)) : target_gain;
    const float env = env_ctx.apply_fade(i, g);
    for (std::uint32_t c = 0; c < channels; ++c) {
      output.channel_data(c)[offset + i] += get_sample(c, i) * env;
    }
  }
  return (ramp_frames >= frames && ramp_frames > 0)
             ? (cur_gain + ramp_step * static_cast<float>(frames))
             : target_gain;
}

template <typename SampleFn>
float mix_animated_gain_into(const ClipEnvelopeContext& env_ctx, const AudioClipRequest& clip,
                             AudioBlock& output, float cur_gain, SampleFn&& get_sample) {
  const std::uint32_t channels = output.format.channel_count;
  const std::int64_t frames = clip.output_frames;
  const std::int64_t offset = clip.output_offset;

  // 关键帧动画路径：每 64 samples（≈1.33ms @ 48kHz）求值一次目标增益，子块内逐样本线性插值，消除 50Hz zipper noise。
  constexpr std::int64_t kSubBlock = 64;
  for (std::int64_t sb_start = 0; sb_start < frames; sb_start += kSubBlock) {
    const std::int64_t sb_len = std::min<std::int64_t>(kSubBlock, frames - sb_start);
    const float target_gain = env_ctx.eval_gain_at(sb_start + sb_len - 1);
    const float step = (target_gain - cur_gain) / static_cast<float>(sb_len);
    for (std::int64_t k = 0; k < sb_len; ++k) {
      const std::int64_t i = sb_start + k;
      const float g = cur_gain + step * static_cast<float>(k + 1);
      const float env = env_ctx.apply_fade(i, g);
      for (std::uint32_t c = 0; c < channels; ++c) {
        output.channel_data(c)[offset + i] += get_sample(c, i) * env;
      }
    }
    cur_gain = target_gain;
  }
  return cur_gain;
}

template <typename SampleFn>
void mix_samples_into(const AudioClipRequest& clip, AudioBlock& output,
                      const core::EffectParams* params,
                      std::unordered_map<core::ClipId, float>& last_clip_gain,
                      SampleFn&& get_sample) {
  if (clip.output_frames <= 0) {
    return;
  }
  const ClipEnvelopeContext env_ctx = ClipEnvelopeContext::make(clip, output.format, params);
  const auto prev_it = last_clip_gain.find(clip.clip_id);
  const float cur_gain = (prev_it != last_clip_gain.end()) ? prev_it->second : env_ctx.eval_gain_at(0);

  last_clip_gain[clip.clip_id] =
      env_ctx.animated
          ? mix_animated_gain_into(env_ctx, clip, output, cur_gain, std::forward<SampleFn>(get_sample))
          : mix_static_gain_into(env_ctx, clip, output, cur_gain, std::forward<SampleFn>(get_sample));
}

void sample_slice_into(const DecodedPcmWindow& window, const AudioClipRequest& clip,
                       AudioBlock& output, const core::EffectParams* params,
                       std::unordered_map<core::ClipId, float>& last_clip_gain) {
  const std::int64_t frames = clip.output_frames;
  if (frames <= 0) {
    return;
  }
  const long double start_ns = static_cast<long double>(clip.source_start.count());
  const long double span_ns =
      static_cast<long double>((clip.source_end - clip.source_start).count());
  const long double step_ns = span_ns / static_cast<long double>(frames);
  mix_samples_into(clip, output, params, last_clip_gain,
                   [&](std::uint32_t c, std::int64_t i) noexcept -> float {
                     const std::chrono::nanoseconds src_ts{
                         static_cast<std::int64_t>(start_ns + step_ns * static_cast<long double>(i))};
                     return window.sample_at(c, src_ts);
                   });
}

}  // namespace

// 单条音频轨的端到端解码器（经 core::run_on 治理切到轨道专属 strand）：
// 独占独立的音频 MediaStreamReader + hal::IAudioDecoder（平台优先、软解兜底）+ SampleConverter，
// 支持同轨多素材自动切源、正放流式解码、变速重采样以及 2 秒有界滑窗倒放。
class AudioTrackDecoder final {
 public:
  AudioTrackDecoder(std::string name, core::Executor& executor, core::TrackId track,
                    const core::BackendRegistry& backends,
                    std::shared_ptr<const AssetTable> sources,
                    const core::EffectParamsVersion* params_version = nullptr)
      : name_(std::move(name)),
        executor_(executor),
        track_(track),
        backends_(backends),
        params_version_(params_version),
        sources_(std::move(sources)) {}

  std::string active_decoder_backend() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_decoder_name_;
  }

  void set_sources(std::shared_ptr<const AssetTable> sources) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    sources_ = std::move(sources);
  }

  void set_metrics(core::Metrics* metrics) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    metrics_ = metrics;
  }

  void abort_in_flight() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (reader_ != nullptr) {
      reader_->set_abort(true);
    }
  }

  void set_epoch(std::uint64_t epoch) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    epoch_ = epoch;
  }

  void reset_after_barrier(std::uint64_t epoch) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    epoch_ = epoch;
    if (reader_ != nullptr) {
      reader_->set_abort(false);
    }
    needs_reset_ = true;
  }

  core::Task<AudioResult> decode(AudioRequest request) {
    // 先提取轻量 TokenContext 再移动 request，避免同一函数调用实参间的 use-after-move。
    const core::TokenContext ctx = request.context;
    core::Metrics* metrics = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      metrics = metrics_;
    }
    return core::run_on<AudioResult>(
        executor_, ctx, name_, metrics,
        [this, req = std::move(request)]() -> core::Task<AudioResult> {
          co_return decode_on_executor(req);
        });
  }

 private:
  // 当前打开源的解码器与重采样转换器状态（仅在轨道 strand 上访问）。
  struct SourceDecodeState {
    core::AssetId active_source = 0;
    bool has_no_audio = false;
    std::uint32_t sample_rate = 0;
    std::uint32_t channels = 0;
    core::ChannelLayout layout{};
    AudioFormat target_format{};

    std::unique_ptr<hal::IAudioDecoder> decoder;
    ffmpeg::SampleConverter converter;
    bool decoder_configured = false;
    bool using_software_fallback = false;
    bool converter_configured = false;
    std::vector<float> convert_scratch;

    void flush_and_reset_converter() noexcept {
      if (decoder != nullptr && decoder_configured) {
        static_cast<void>(decoder->flush());
      }
      if (converter_configured) {
        static_cast<void>(converter.reset());
      }
    }

    void flush_for_seek() noexcept {
      if (decoder != nullptr) {
        static_cast<void>(decoder->flush());
      }
      static_cast<void>(converter.reset());
    }

    Status reconfigure_converter_if_needed(std::uint32_t rate, std::uint32_t ch,
                                           core::ChannelLayout in_layout,
                                           core::ChannelLayout target_layout) {
      if (rate == sample_rate && ch == channels &&
          in_layout.effective_mask() == layout.effective_mask()) {
        return {};
      }
      if (const Status reconf = converter.configure(
              ffmpeg::SampleFormat::f32_planar, rate, in_layout,
              ffmpeg::SampleFormat::f32_planar, target_format.sample_rate, target_layout);
          !reconf.ok()) {
        return reconf;
      }
      sample_rate = rate;
      channels = ch;
      layout = in_layout;
      return {};
    }

    Status append_decoded_block(const hal::AudioDecodedBlock& block, DecodedPcmWindow& window) {
      if (block.frame_count == 0 || !block.samples.valid()) {
        return {};
      }
      const core::ChannelLayout block_layout =
          resolve_channel_layout(block.channel_layout, block.channel_count);
      const core::ChannelLayout target_layout = target_format.effective_layout();

      // 若码流首帧或流中揭示的真实采样率/声道数/布局发生变化，动态重配转换器。
      if (const Status reconf = reconfigure_converter_if_needed(
              block.sample_rate, block.channel_count, block_layout, target_layout);
          !reconf.ok()) {
        return reconf;
      }

      const auto* in_ptr = static_cast<const float*>(block.samples.payload());
      if (block.sample_rate == target_format.sample_rate &&
          block.channel_count == target_format.channel_count &&
          block_layout.effective_mask() == target_layout.effective_mask()) {
        // 采样率、声道数与声道布局完全一致时直接零重采样拷贝 planar float32。
        window.append_planar(block.pts, in_ptr, block.frame_count, block.frame_count,
                             target_format);
        return {};
      }

      const std::size_t max_out = converter.max_output_frames(block.frame_count);
      convert_scratch.resize(max_out * static_cast<std::size_t>(target_format.channel_count));
      const std::span<const float> in_span(
          in_ptr, block.frame_count * static_cast<std::size_t>(block.channel_count));
      Expected<std::size_t> out_frames =
          converter.convert(in_span, block.frame_count, convert_scratch, max_out);
      if (!out_frames) {
        return out_frames.error();
      }
      if (out_frames.value() > 0) {
        // SampleConverter 平面输出按 out_capacity(max_out) 作为声道步长。
        window.append_planar(block.pts, convert_scratch.data(), out_frames.value(), max_out,
                             target_format);
      }
      return {};
    }
  };

  // 正/倒放滑窗、变速状态机与代次缓存（仅在轨道 strand 上访问）。
  struct PlaybackWindowState {
    DecodedPcmWindow forward_window;
    DecodedPcmWindow reverse_window;
    std::unordered_map<core::ClipId, StretchState> stretch_states;
    std::unordered_map<core::ClipId, float> last_clip_gain;
    std::optional<bool> last_reader_reversed;
    bool eof = false;
    std::uint64_t last_epoch = 0;
    bool have_last_epoch = false;

    void reset_windows() noexcept {
      forward_window.clear();
      reverse_window.clear();
      stretch_states.clear();
      eof = false;
    }

    void reset_all() noexcept {
      reset_windows();
      last_clip_gain.clear();
    }
  };

  std::uint64_t current_epoch() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return epoch_;
  }

  bool should_skip_silent_clip(const AudioClipRequest& clip, const core::EffectParams* params) {
    const bool has_prev_gain = playback_.last_clip_gain.count(clip.clip_id) > 0U;
    const float prev_gain = has_prev_gain ? playback_.last_clip_gain[clip.clip_id] : -1.0F;
    const bool animated_gain =
        (params != nullptr) && params->is_audio_animated(clip.track, clip.clip_id);
    if (animated_gain) {
      return false;
    }
    const double t_ms = static_cast<double>(clip.slice_timeline_start.count()) / 1'000'000.0;
    const double local_ms =
        static_cast<double>((clip.slice_timeline_start - clip.clip_timeline_start).count()) /
        1'000'000.0;
    const float live_gain =
        (params != nullptr)
            ? params->eval_audio_gain(clip.track, clip.clip_id, t_ms, local_ms).value_or(clip.gain)
            : clip.gain;
    if (live_gain <= 0.0F && (!has_prev_gain || prev_gain <= 0.0F)) {
      playback_.last_clip_gain[clip.clip_id] = 0.0F;
      return true;
    }
    return false;
  }

  Status render_clip_with_fallback(const AudioRequest& request, const AudioClipRequest& clip,
                                   AudioBlock& output, const core::EffectParams* params) {
    Status rendered = clip.reversed ? render_reverse_slice(request, clip, output, params)
                                    : render_forward_slice(request, clip, output, params);
    if (!rendered.ok() && rendered.error() != ErrorCode::cancelled &&
        !source_.using_software_fallback) {
      // 平台硬/系统音频解码器（如 Windows MF MFT）可能 configure 成功但首包解码失败：
      // 自动切回 FFmpeg 软解并重试一次当前音频块。
      if (ensure_source_open(clip.asset_id, request.output_format, /*force_software=*/true).ok() &&
          !source_.has_no_audio) {
        rendered = clip.reversed ? render_reverse_slice(request, clip, output, params)
                                 : render_forward_slice(request, clip, output, params);
      }
    }
    return rendered;
  }

  AudioResult decode_on_executor(const AudioRequest& request) {
    bool should_reset = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (request.cancelled() || request.context.epoch < epoch_) {
        return AudioResult::cancelled();
      }
      should_reset = std::exchange(needs_reset_, false);
    }
    if (!request.output_format.valid() || request.range.empty()) {
      return AudioResult::failed(ExecError::invalid_state);
    }

    if (should_reset || !playback_.have_last_epoch ||
        playback_.last_epoch != request.context.epoch) {
      reset_local_state();
      playback_.last_epoch = request.context.epoch;
      playback_.have_last_epoch = true;
    }

    AudioBlock output = AudioBlock::silence(request.output_format, request.range.frames);
    if (request.clips.empty()) {
      return AudioResult::success(std::move(output), request.range);
    }

    const core::EffectParamsVersion::Snapshot params_snap =
        (params_version_ != nullptr) ? params_version_->acquire() : nullptr;

    for (const AudioClipRequest& clip : request.clips) {
      if (request.cancelled()) {
        return AudioResult::cancelled();
      }
      if (clip.muted || clip.output_frames <= 0 ||
          should_skip_silent_clip(clip, params_snap.get())) {
        continue;
      }
      if (is_high_speed_auto_mute(clip)) {
        // 超高速（> 8.0x）自动静音，跳过素材打开、解码与变速，避免 20x/100x 延时摄影 IO 爆炸与音画漂移。
        playback_.stretch_states.erase(clip.clip_id);
        continue;
      }
      if (const Status prepared = ensure_source_open(clip.asset_id, request.output_format);
          !prepared.ok()) {
        // 预览与导出统一容错：单条坏/无法打开的音频素材降级静音，不中断其它音轨、视频播放或整体导出。
        mark_source_silenced(clip.asset_id, request.output_format);
        continue;
      }
      // 纯视频无音轨素材（如无声录屏/测试视频）：合法输出等长静音，不报错中断。
      if (source_.has_no_audio) {
        continue;
      }

      const Status rendered = render_clip_with_fallback(request, clip, output, params_snap.get());
      if (!rendered.ok()) {
        if (rendered.error() == ErrorCode::cancelled) {
          return AudioResult::cancelled();
        }
        // 软解仍失败时降级该片段为静音，保证播放与导出继续完成。
        mark_source_silenced(clip.asset_id, request.output_format);
        continue;
      }
    }

    return AudioResult::success(std::move(output), request.range);
  }

  void reset_local_state() {
    playback_.reset_all();
    source_.flush_and_reset_converter();
  }

  void mark_source_silenced(core::AssetId source, AudioFormat target_format) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      reader_.reset();
      active_decoder_name_.clear();
    }
    source_.decoder.reset();
    source_.decoder_configured = false;
    source_.using_software_fallback = false;
    source_.active_source = source;
    source_.target_format = target_format;
    source_.has_no_audio = true;
    playback_.reset_windows();
  }

  Status ensure_source_open(core::AssetId source, AudioFormat target_format,
                            bool force_software = false) {
    if (!force_software && source_.active_source == source &&
        source_.target_format == target_format &&
        (reader_ != nullptr || source_.has_no_audio)) {
      return {};
    }

    std::shared_ptr<const AssetTable> sources;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      sources = sources_;
    }
    if (!sources) {
      return ErrorCode::container_open_failed;
    }
    const auto it = sources->find(source);
    if (it == sources->end()) {
      return ErrorCode::container_open_failed;
    }

    ffmpeg::ReaderOptions options;
    options.subscribed_kinds = 1U << static_cast<unsigned>(StreamKind::audio);
    auto next_reader = std::make_unique<ffmpeg::MediaStreamReader>(options);
    Expected<ffmpeg::ContainerInfo> opened = next_reader->open(it->second.path);
    if (!opened) {
      return opened.error();
    }

    const ffmpeg::StreamInfo* audio = find_first_audio_stream(opened.value());
    if (audio == nullptr || audio->audio.sample_rate == 0 || audio->audio.channel_count == 0) {
      // 视频文件本身不包含音频流：释放读取器并标记无音轨，后续输出静音。
      mark_source_silenced(source, target_format);
      return {};
    }
    source_.has_no_audio = false;

    const core::ChannelLayout in_layout =
        resolve_channel_layout(audio->audio.channel_layout, audio->audio.channel_count);
    const hal::AudioDecoderConfig dec_cfg = build_audio_decoder_config(*audio, in_layout);

    Status dec_ok{};
    std::unique_ptr<hal::IAudioDecoder> next_decoder =
        create_configured_audio_decoder(backends_, dec_cfg, dec_ok, force_software);
    if (!next_decoder || !dec_ok.ok()) {
      return dec_ok.ok() ? Status(ErrorCode::decode_failed) : dec_ok;
    }

    const core::ChannelLayout out_layout = target_format.effective_layout();
    if (const Status conv_ok = source_.converter.configure(
            ffmpeg::SampleFormat::f32_planar, audio->audio.sample_rate, in_layout,
            ffmpeg::SampleFormat::f32_planar, target_format.sample_rate, out_layout);
        !conv_ok.ok()) {
      return conv_ok;
    }
    source_.converter_configured = true;

    const std::string backend_name(next_decoder->query_capabilities().name);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      reader_ = std::move(next_reader);
      active_decoder_name_ = backend_name;
    }
    source_.decoder = std::move(next_decoder);
    source_.decoder_configured = true;
    source_.using_software_fallback =
        force_software || (backend_name == "ffmpeg_soft_audio_decoder");
    source_.active_source = source;
    source_.sample_rate = audio->audio.sample_rate;
    source_.channels = audio->audio.channel_count;
    source_.layout = in_layout;
    source_.target_format = target_format;
    playback_.reset_windows();
    return {};
  }

  Status drain_decoded_blocks(const AudioRequest& request, DecodedPcmWindow& window) {
    for (;;) {
      Expected<hal::AudioDecodedBlock> decoded =
          core::sync_wait(source_.decoder->retrieve(request.context));
      if (!decoded) {
        if (decoded.error() == ErrorCode::not_ready ||
            decoded.error() == ErrorCode::container_eof) {
          return {};
        }
        return decoded.error();
      }
      if (const Status appended = source_.append_decoded_block(decoded.value(), window);
          !appended.ok()) {
        return appended;
      }
    }
  }

  Status decode_until(const AudioRequest& request, DecodedPcmWindow& window,
                      std::chrono::nanoseconds target_end) {
    while (!playback_.eof && (!window.valid || window.end_ts() < target_end)) {
      if (request.cancelled() || request.context.epoch < current_epoch()) {
        return ErrorCode::cancelled;
      }

      Expected<ffmpeg::EncodedPacket> pkt =
          core::sync_wait(reader_->next_packet(StreamKind::audio));
      if (!pkt) {
        if (pkt.error() == ErrorCode::container_eof) {
          if (source_.decoder != nullptr) {
            if (const Status eos = source_.decoder->signal_end_of_stream(); !eos.ok()) {
              return eos;
            }
            if (const Status drained = drain_decoded_blocks(request, window); !drained.ok()) {
              return drained;
            }
          }
          playback_.eof = true;
          break;
        }
        return pkt.error();
      }

      if (const Status sub = source_.decoder->submit_packet(pkt.value()); !sub.ok()) {
        return sub;
      }

      if (const Status drained = drain_decoded_blocks(request, window); !drained.ok()) {
        return drained;
      }
    }
    return {};
  }

  Status seek_forward_window(std::chrono::nanoseconds target_start) {
    playback_.forward_window.clear();
    playback_.eof = false;
    source_.flush_for_seek();
    reader_->set_abort(false);
    const std::chrono::nanoseconds seek_pos =
        target_start > kDecoderPrerollMargin ? (target_start - kDecoderPrerollMargin)
                                             : std::chrono::nanoseconds::zero();
    if (const Status sought = reader_->seek(seek_pos); !sought.ok()) {
      return sought;
    }
    playback_.last_reader_reversed = false;
    return {};
  }

  Status ensure_reverse_window_covers(const AudioRequest& request, const AudioClipRequest& clip,
                                      std::chrono::nanoseconds need_lo,
                                      std::chrono::nanoseconds need_hi) {
    const DecodedPcmWindow& rev = playback_.reverse_window;
    const bool at_file_start = rev.start_ts() <= std::chrono::milliseconds(5);
    const bool start_covered =
        at_file_start ? (rev.start_ts() <= need_lo)
                      : (rev.start_ts() + kDecoderPrerollMargin <= need_lo);
    const bool covered = rev.valid && start_covered && rev.end_ts() >= need_hi;
    if (covered) {
      return {};
    }

    const std::chrono::nanoseconds clip_hi = std::max(clip.clip_source_in, clip.clip_source_out);
    const std::chrono::nanoseconds win_end =
        std::min(clip_hi, need_hi + std::chrono::milliseconds(50));
    const std::chrono::nanoseconds raw_start =
        win_end > kReverseWindowDuration ? (win_end - kReverseWindowDuration)
                                         : std::chrono::nanoseconds::zero();
    const std::chrono::nanoseconds target_lo = std::min(need_lo, raw_start);
    // 倒放窗向前多预滚 100ms 给 AAC 解码器完成 MDCT 预热，避免切窗时出现衰减咔哒声。
    const std::chrono::nanoseconds seek_start =
        target_lo > kDecoderPrerollMargin ? (target_lo - kDecoderPrerollMargin)
                                          : std::chrono::nanoseconds::zero();

    playback_.reverse_window.clear();
    playback_.eof = false;
    source_.flush_for_seek();
    reader_->set_abort(false);
    if (const Status sought = reader_->seek(seek_start); !sought.ok()) {
      return sought;
    }
    playback_.last_reader_reversed = true;
    return decode_until(request, playback_.reverse_window, win_end);
  }

  void pop_and_mix_stretched(StretchState& st, const AudioClipRequest& clip, AudioBlock& output,
                             const core::EffectParams* params) {
    const std::uint32_t channels = output.format.channel_count;
    const std::uint32_t sr = output.format.sample_rate;
    const auto out_frames = static_cast<std::size_t>(clip.output_frames);

    const std::size_t popped = st.stretcher.pop_planar(st.pop_ptrs.data(), out_frames);
    if (popped < out_frames) {
      for (std::uint32_t c = 0; c < channels; ++c) {
        std::fill(st.pop_channels[c].begin() + static_cast<std::ptrdiff_t>(popped),
                  st.pop_channels[c].end(), 0.0F);
      }
    }

    mix_samples_into(clip, output, params, playback_.last_clip_gain,
                     [&](std::uint32_t c, std::int64_t i) noexcept -> float {
                       return st.pop_channels[c][static_cast<std::size_t>(i)];
                     });
    st.expected_timeline_start =
        clip.slice_timeline_end > clip.slice_timeline_start
            ? clip.slice_timeline_end
            : (clip.slice_timeline_start + core::sample_to_time(clip.output_frames, sr));
  }

  Status render_forward_stretched_slice(const AudioRequest& request, const AudioClipRequest& clip,
                                        AudioBlock& output, const core::EffectParams* params,
                                        std::chrono::nanoseconds need_start, bool mode_switched) {
    StretchState& st = playback_.stretch_states[clip.clip_id];
    const core::dsp::TimeStretcherQuality quality =
        select_stretch_quality(request.context.output_kind);
    const bool continuous =
        !mode_switched && is_stretch_continuous(st, clip, output.format, quality);
    const std::chrono::nanoseconds read_start = continuous ? st.fed_source_ts : need_start;
    const bool need_seek =
        mode_switched || !playback_.forward_window.valid ||
        read_start < playback_.forward_window.start_ts() ||
        read_start > playback_.forward_window.end_ts() + kForwardSeekThreshold;
    if (need_seek) {
      if (const Status sought = seek_forward_window(need_start); !sought.ok()) {
        return sought;
      }
    }
    reset_or_update_stretch(st, clip, output.format, quality, need_start,
                            /*force_reset=*/need_seek || mode_switched);

    const std::uint32_t channels = output.format.channel_count;
    const std::uint32_t sr = output.format.sample_rate;
    const auto out_frames = static_cast<std::size_t>(clip.output_frames);
    const std::chrono::nanoseconds clip_hi = std::max(clip.clip_source_in, clip.clip_source_out);
    const long double sample_ns = 1'000'000'000.0L / static_cast<long double>(sr);
    constexpr std::size_t kFeedChunk = 1024U;
    const int max_feed_iterations = compute_max_feed_iterations(
        out_frames, clip.effective_speed, st.stretcher.input_latency(),
        st.stretcher.output_latency(), kFeedChunk);

    st.ensure_scratch(channels, kFeedChunk, out_frames);
    for (int iter = 0; iter < max_feed_iterations && st.stretcher.available_frames() < out_frames;
         ++iter) {
      if (st.fed_source_ts >= clip_hi) {
        st.stretcher.flush();
        break;
      }
      const std::int64_t rem_samples = core::time_to_sample(clip_hi - st.fed_source_ts, sr);
      const std::size_t chunk = std::min<std::size_t>(
          kFeedChunk, static_cast<std::size_t>(std::max<std::int64_t>(1, rem_samples)));
      const std::chrono::nanoseconds chunk_end = std::min(
          clip_hi, st.fed_source_ts + core::sample_to_time(static_cast<std::int64_t>(chunk), sr));
      if (const Status dec = decode_until(request, playback_.forward_window, chunk_end);
          !dec.ok()) {
        return dec;
      }
      if (playback_.eof &&
          (!playback_.forward_window.valid ||
           st.fed_source_ts >= playback_.forward_window.end_ts())) {
        st.stretcher.flush();
        break;
      }
      const long double base_ns = static_cast<long double>(st.fed_source_ts.count());
      for (std::size_t i = 0; i < chunk; ++i) {
        const std::chrono::nanoseconds ts{
            static_cast<std::int64_t>(base_ns + sample_ns * static_cast<long double>(i))};
        for (std::uint32_t c = 0; c < channels; ++c) {
          st.feed_channels[c][i] = playback_.forward_window.sample_at(c, ts);
        }
      }
      st.stretcher.push_planar(st.feed_ptrs.data(), chunk);
      st.fed_source_ts = chunk_end;
    }

    pop_and_mix_stretched(st, clip, output, params);
    if (st.fed_source_ts > kForwardRetainMargin) {
      playback_.forward_window.trim_before(st.fed_source_ts - kForwardRetainMargin);
    }
    return {};
  }

  Status render_reverse_stretched_slice(const AudioRequest& request, const AudioClipRequest& clip,
                                        AudioBlock& output, const core::EffectParams* params) {
    StretchState& st = playback_.stretch_states[clip.clip_id];
    const core::dsp::TimeStretcherQuality quality =
        select_stretch_quality(request.context.output_kind);
    const bool mode_switched =
        playback_.last_reader_reversed.has_value() && !*playback_.last_reader_reversed;
    const std::chrono::nanoseconds start_src =
        std::max(std::chrono::nanoseconds::zero(), clip.source_start);
    reset_or_update_stretch(st, clip, output.format, quality, start_src,
                            /*force_reset=*/mode_switched);

    const std::uint32_t channels = output.format.channel_count;
    const std::uint32_t sr = output.format.sample_rate;
    const auto out_frames = static_cast<std::size_t>(clip.output_frames);
    const std::chrono::nanoseconds clip_lo =
        std::max(std::chrono::nanoseconds::zero(),
                 std::min(clip.clip_source_in, clip.clip_source_out));
    const long double sample_ns = 1'000'000'000.0L / static_cast<long double>(sr);
    constexpr std::size_t kFeedChunk = 1024U;
    const int max_feed_iterations = compute_max_feed_iterations(
        out_frames, clip.effective_speed, st.stretcher.input_latency(),
        st.stretcher.output_latency(), kFeedChunk);

    st.ensure_scratch(channels, kFeedChunk, out_frames);
    for (int iter = 0; iter < max_feed_iterations && st.stretcher.available_frames() < out_frames;
         ++iter) {
      if (st.fed_source_ts <= clip_lo) {
        st.stretcher.flush();
        break;
      }
      const std::int64_t rem_samples = core::time_to_sample(st.fed_source_ts - clip_lo, sr);
      const std::size_t chunk = std::min<std::size_t>(
          kFeedChunk, static_cast<std::size_t>(std::max<std::int64_t>(1, rem_samples)));
      const std::chrono::nanoseconds step_dur =
          core::sample_to_time(static_cast<std::int64_t>(chunk), sr);
      const std::chrono::nanoseconds chunk_lo =
          (st.fed_source_ts > clip_lo + step_dur) ? (st.fed_source_ts - step_dur) : clip_lo;
      const std::chrono::nanoseconds chunk_hi = st.fed_source_ts;
      if (const Status cov = ensure_reverse_window_covers(request, clip, chunk_lo, chunk_hi);
          !cov.ok()) {
        return cov;
      }
      const long double base_ns = static_cast<long double>(st.fed_source_ts.count());
      for (std::size_t i = 0; i < chunk; ++i) {
        const std::chrono::nanoseconds ts{
            static_cast<std::int64_t>(base_ns - sample_ns * static_cast<long double>(i))};
        for (std::uint32_t c = 0; c < channels; ++c) {
          st.feed_channels[c][i] = playback_.reverse_window.sample_at(c, ts);
        }
      }
      st.stretcher.push_planar(st.feed_ptrs.data(), chunk);
      st.fed_source_ts = chunk_lo;
    }

    pop_and_mix_stretched(st, clip, output, params);
    return {};
  }

  Status render_forward_slice(const AudioRequest& request, const AudioClipRequest& clip,
                              AudioBlock& output, const core::EffectParams* params) {
    if (std::max(clip.source_start, clip.source_end) <= std::chrono::nanoseconds::zero()) {
      return {};
    }
    const std::chrono::nanoseconds need_start =
        std::max(std::chrono::nanoseconds::zero(), clip.source_start);
    const std::chrono::nanoseconds need_end = std::max(need_start, clip.source_end);
    const bool mode_switched =
        playback_.last_reader_reversed.has_value() && *playback_.last_reader_reversed;

    if (should_time_stretch(clip)) {
      return render_forward_stretched_slice(request, clip, output, params, need_start,
                                            mode_switched);
    }

    const bool need_seek =
        mode_switched || !playback_.forward_window.valid ||
        need_start < playback_.forward_window.start_ts() ||
        need_start > playback_.forward_window.end_ts() + kForwardSeekThreshold;
    if (need_seek) {
      if (const Status sought = seek_forward_window(need_start); !sought.ok()) {
        return sought;
      }
    }

    if (const Status dec = decode_until(request, playback_.forward_window, need_end); !dec.ok()) {
      return dec;
    }

    sample_slice_into(playback_.forward_window, clip, output, params, playback_.last_clip_gain);
    if (need_end > kForwardRetainMargin) {
      playback_.forward_window.trim_before(need_end - kForwardRetainMargin);
    }
    return {};
  }

  // 分段反向窗口倒放：把 [win_start, win_end) 正向解码入 2 秒有界缓存，再反向采样。
  Status render_reverse_slice(const AudioRequest& request, const AudioClipRequest& clip,
                              AudioBlock& output, const core::EffectParams* params) {
    if (std::max(clip.source_start, clip.source_end) <= std::chrono::nanoseconds::zero()) {
      return {};
    }
    if (should_time_stretch(clip)) {
      return render_reverse_stretched_slice(request, clip, output, params);
    }

    const std::chrono::nanoseconds need_lo =
        std::max(std::chrono::nanoseconds::zero(), std::min(clip.source_start, clip.source_end));
    const std::chrono::nanoseconds need_hi =
        std::max(need_lo, std::max(clip.source_start, clip.source_end));
    if (const Status cov = ensure_reverse_window_covers(request, clip, need_lo, need_hi);
        !cov.ok()) {
      return cov;
    }

    sample_slice_into(playback_.reverse_window, clip, output, params, playback_.last_clip_gain);
    return {};
  }

  std::string name_;
  core::Executor& executor_;
  [[maybe_unused]] core::TrackId track_ = 0;
  const core::BackendRegistry& backends_;
  const core::EffectParamsVersion* params_version_ = nullptr;

  mutable std::mutex mutex_;
  core::Metrics* metrics_ = nullptr;
  std::shared_ptr<const AssetTable> sources_;
  std::unique_ptr<ffmpeg::MediaStreamReader> reader_;
  std::string active_decoder_name_;
  std::uint64_t epoch_ = 0;
  bool needs_reset_ = false;

  SourceDecodeState source_;
  PlaybackWindowState playback_;
};

AudioPipeline::AudioPipeline(EditorRuntime& runtime, AudioPipelineConfig config)
    : runtime_(runtime),
      config_(config),
      ring_(std::make_unique<core::SpscAudioRingBuffer>(config.ring_capacity_frames,
                                                        config.output_format.channel_count)),
      mixer_(std::make_unique<core::AudioMixer>("audio.mix", runtime.audio_mix)),
      realtime_sink_(
          std::make_unique<core::RealtimeAudioSink>("audio.output", runtime.audio, *ring_)) {
  sync_metrics();
}

AudioPipeline::AudioPipeline(EditorRuntime& runtime, core::IAudioCommitter& committer,
                             AudioPipelineConfig config)
    : runtime_(runtime),
      config_(config),
      offline_committer_(&committer),
      mixer_(std::make_unique<core::AudioMixer>("audio.mix", runtime.audio_mix)),
      offline_sink_(std::make_unique<core::OfflineAudioSink>("audio.export", runtime.audio,
                                                             committer)) {
  sync_metrics();
}

AudioPipeline::~AudioPipeline() { shutdown(); }

void AudioPipeline::sync_metrics() noexcept {
  for (auto& [track, decoder] : tracks_) {
    if (decoder != nullptr) {
      decoder->set_metrics(runtime_.metrics);
    }
  }
  if (mixer_ != nullptr) {
    mixer_->set_metrics(runtime_.metrics);
  }
  if (realtime_sink_ != nullptr) {
    realtime_sink_->set_metrics(runtime_.metrics);
  }
  if (offline_sink_ != nullptr) {
    offline_sink_->set_metrics(runtime_.metrics);
  }
}

core::Status AudioPipeline::attach_realtime_sink() {
  if (!mixer_) {
    return core::ErrorCode::not_ready;
  }
  offline_committer_ = nullptr;
  offline_sink_.reset();
  if (!ring_) {
    ring_ = std::make_unique<core::SpscAudioRingBuffer>(config_.ring_capacity_frames,
                                                        config_.output_format.channel_count);
  }
  realtime_sink_ =
      std::make_unique<core::RealtimeAudioSink>("audio.output", runtime_.audio, *ring_);
  sync_metrics();
  return {};
}

core::Status AudioPipeline::attach_offline_sink(core::IAudioCommitter& committer) {
  if (!mixer_) {
    return core::ErrorCode::not_ready;
  }
  offline_committer_ = &committer;
  realtime_sink_.reset();
  ring_.reset();
  offline_sink_ = std::make_unique<core::OfflineAudioSink>("audio.export", runtime_.audio,
                                                           committer);
  sync_metrics();
  return {};
}

void AudioPipeline::detach_sink() noexcept {
  offline_committer_ = nullptr;
  realtime_sink_.reset();
  offline_sink_.reset();
  ring_.reset();
}

void AudioPipeline::abort_in_flight() noexcept {
  for (auto& [track, decoder] : tracks_) {
    if (decoder != nullptr) {
      decoder->abort_in_flight();
    }
  }
}

void AudioPipeline::shutdown() noexcept {
  for (auto& [track, decoder] : tracks_) {
    if (decoder != nullptr) {
      decoder->abort_in_flight();
    }
  }
  tracks_.clear();
  track_order_.clear();
  realtime_sink_.reset();
  offline_sink_.reset();
  mixer_.reset();
}

AudioCompileResult AudioPipeline::compile(const EditorContent& content) {
  AudioCompileResult result;
  if (!mixer_) {
    result.status = core::ErrorCode::not_ready;
    return result;
  }

  content_snapshot_ = content;
  sources_snapshot_ = std::make_shared<const AssetTable>(content_snapshot_.assets);
  const core::Timeline audio_timeline = content.audio_timeline();

  std::vector<core::TrackId> next_tracks;
  for (const core::Clip& clip : audio_timeline.clips()) {
    next_tracks.push_back(clip.track);
  }
  std::sort(next_tracks.begin(), next_tracks.end());
  next_tracks.erase(std::unique(next_tracks.begin(), next_tracks.end()), next_tracks.end());

  for (auto it = tracks_.begin(); it != tracks_.end();) {
    if (std::find(next_tracks.begin(), next_tracks.end(), it->first) == next_tracks.end()) {
      it = tracks_.erase(it);
      ++result.removed_tracks;
    } else {
      ++it;
    }
  }

  for (core::TrackId track : next_tracks) {
    const auto existing = tracks_.find(track);
    if (existing != tracks_.end()) {
      if (existing->second != nullptr) {
        existing->second->set_sources(sources_snapshot_);
      }
      ++result.reused_tracks;
      continue;
    }
    auto decoder = std::make_unique<AudioTrackDecoder>(
        "audio.track." + std::to_string(track), runtime_.audio_track_executor(track), track,
        runtime_.backends, sources_snapshot_, &runtime_.params);
    tracks_.emplace(track, std::move(decoder));
    ++result.created_tracks;
  }

  track_order_ = next_tracks;
  result.tracks = std::move(next_tracks);
  sync_metrics();
  return result;
}

core::Task<core::AudioResult> AudioPipeline::execute(core::AudioRequest request) {
  if (request.cancelled()) {
    co_return core::AudioResult::cancelled();
  }
  if (!mixer_) {
    co_return core::AudioResult::failed(core::ExecError::invalid_state);
  }

  // mix 按值持有 request（需保留本函数的一份供末端 Sink 使用），此处一次拷贝即可。
  core::AudioResult mixed = co_await mixer_->mix(
      request, track_order_,
      [this](core::TrackId track,
             core::AudioRequest sub_request) -> core::Task<core::AudioResult> {
        const auto it = tracks_.find(track);
        if (it == tracks_.end() || it->second == nullptr) {
          co_return core::AudioResult::failed(core::ExecError::invalid_state);
        }
        co_return co_await it->second->decode(std::move(sub_request));
      });

  if (realtime_sink_ != nullptr) {
    co_return co_await realtime_sink_->consume(std::move(request), std::move(mixed));
  }
  if (offline_sink_ != nullptr) {
    co_return co_await offline_sink_->consume(std::move(request), std::move(mixed));
  }
  co_return mixed;
}

void AudioPipeline::quiesce(std::uint64_t epoch, std::chrono::nanoseconds /*target*/) {
  if (ring_ != nullptr) {
    ring_->set_epoch(epoch);
  }
  for (auto& [track, decoder] : tracks_) {
    if (decoder != nullptr) {
      decoder->set_epoch(epoch);
      decoder->abort_in_flight();
    }
  }
}

core::Status AudioPipeline::position_sources(std::uint64_t epoch,
                                             std::chrono::nanoseconds /*target*/) {
  // 音频轨独占 Reader，下一次 decode 会根据切片源区间精确 seek，这里只需解除打断标志。
  for (auto& [track, decoder] : tracks_) {
    if (decoder != nullptr) {
      decoder->reset_after_barrier(epoch);
    }
  }
  return {};
}

core::Status AudioPipeline::reset_local(std::uint64_t epoch, std::chrono::nanoseconds /*target*/) {
  if (ring_ != nullptr) {
    ring_->reset(epoch);
  }
  for (auto& [track, decoder] : tracks_) {
    if (decoder != nullptr) {
      decoder->reset_after_barrier(epoch);
    }
  }
  return {};
}

void AudioPipeline::resume(std::uint64_t /*epoch*/) {}

std::vector<std::string> AudioPipeline::active_decoder_backends() const {
  std::vector<std::string> names;
  names.reserve(tracks_.size());
  for (const auto& [track, decoder] : tracks_) {
    if (decoder != nullptr) {
      std::string name = decoder->active_decoder_backend();
      if (!name.empty()) {
        names.push_back(std::move(name));
      }
    }
  }
  return names;
}

core::AudioRequest AudioPipeline::make_request(core::SampleRange range, std::uint64_t epoch,
                                               core::CancelView cancel, double transport_speed,
                                               float master_gain, bool master_muted) const {
  core::AudioRequest request;
  request.context.epoch = epoch;
  request.context.speed = transport_speed;
  request.context.output_kind =
      offline_committer_ != nullptr ? core::OutputKind::export_ : core::OutputKind::playback;
  request.context.cancel = cancel;
  request.range = range;
  request.output_format = config_.output_format;
  request.clip_plan = true;
  request.master_gain = master_gain;
  request.master_muted = master_muted;

  const core::Timeline audio_timeline = content_snapshot_.audio_timeline();
  request.clips = core::resolve_audio_clip_requests(audio_timeline, range, config_.output_format,
                                                    transport_speed);
  for (const core::AudioClipRequest& clip : request.clips) {
    if (std::find(request.active_tracks.begin(), request.active_tracks.end(), clip.track) ==
        request.active_tracks.end()) {
      request.active_tracks.push_back(clip.track);
    }
  }
  return request;
}

}  // namespace yacut::editor
