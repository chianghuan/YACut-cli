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
        sources_(std::move(sources)),
        params_version_(params_version) {}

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
  std::uint64_t current_epoch() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return epoch_;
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

    if (should_reset || !have_last_epoch_ || last_epoch_ != request.context.epoch) {
      reset_local_state();
      last_epoch_ = request.context.epoch;
      have_last_epoch_ = true;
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
      if (clip.muted || clip.output_frames <= 0) {
        continue;
      }
      const bool has_prev_gain = last_clip_gain_.count(clip.clip_id) > 0U;
      const float prev_gain = has_prev_gain ? last_clip_gain_[clip.clip_id] : -1.0F;
      const bool animated_gain =
          (params_snap != nullptr) && params_snap->is_audio_animated(clip.track, clip.clip_id);
      if (!animated_gain) {
        const double t_ms = static_cast<double>(clip.slice_timeline_start.count()) / 1'000'000.0;
        const double local_ms =
            static_cast<double>((clip.slice_timeline_start - clip.clip_timeline_start).count()) /
            1'000'000.0;
        const float live_gain =
            (params_snap != nullptr)
                ? params_snap->eval_audio_gain(clip.track, clip.clip_id, t_ms, local_ms)
                      .value_or(clip.gain)
                : clip.gain;
        if (live_gain <= 0.0F && (!has_prev_gain || prev_gain <= 0.0F)) {
          last_clip_gain_[clip.clip_id] = 0.0F;
          continue;
        }
      }
      if (const Status prepared = ensure_source_open(clip.asset_id, request.output_format);
          !prepared.ok()) {
        // 预览与导出统一容错：单条坏/无法打开的音频素材降级静音，不中断其它音轨、视频播放或整体导出。
        mark_source_silenced(clip.asset_id, request.output_format);
        continue;
      }
      // 纯视频无音轨素材（如无声录屏/测试视频）：合法输出等长静音，不报错中断。
      if (source_has_no_audio_) {
        continue;
      }

      Status rendered =
          clip.reversed ? render_reverse_slice(request, clip, output, params_snap.get())
                        : render_forward_slice(request, clip, output, params_snap.get());
      if (!rendered.ok() && rendered.error() != ErrorCode::cancelled && !using_software_fallback_) {
        // 平台硬/系统音频解码器（如 Windows MF MFT）可能 configure 成功但首包解码失败：
        // 自动切回 FFmpeg 软解并重试一次当前音频块。
        if (ensure_source_open(clip.asset_id, request.output_format, /*force_software=*/true).ok() &&
            !source_has_no_audio_) {
          rendered = clip.reversed ? render_reverse_slice(request, clip, output, params_snap.get())
                                   : render_forward_slice(request, clip, output, params_snap.get());
        }
      }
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
    forward_window_.clear();
    reverse_window_.clear();
    stretch_states_.clear();
    last_clip_gain_.clear();
    eof_ = false;
    if (decoder_ != nullptr && decoder_configured_) {
      static_cast<void>(decoder_->flush());
    }
    if (converter_configured_) {
      static_cast<void>(converter_.reset());
    }
  }

  void mark_source_silenced(core::AssetId source, AudioFormat target_format) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      reader_.reset();
      active_decoder_name_.clear();
    }
    decoder_.reset();
    decoder_configured_ = false;
    using_software_fallback_ = false;
    active_source_ = source;
    target_format_ = target_format;
    source_has_no_audio_ = true;
    forward_window_.clear();
    reverse_window_.clear();
    stretch_states_.clear();
    eof_ = false;
  }

  Status ensure_source_open(core::AssetId source, AudioFormat target_format,
                            bool force_software = false) {
    if (!force_software && active_source_ == source && target_format_ == target_format &&
        (reader_ != nullptr || source_has_no_audio_)) {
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

    const ffmpeg::StreamInfo* audio = nullptr;
    for (const ffmpeg::StreamInfo& stream : opened.value().streams) {
      if (stream.kind == StreamKind::audio) {
        audio = &stream;
        break;
      }
    }
    if (audio == nullptr || audio->audio.sample_rate == 0 || audio->audio.channel_count == 0) {
      // 视频文件本身不包含音频流：释放读取器并标记无音轨，后续输出静音。
      {
        std::lock_guard<std::mutex> lock(mutex_);
        reader_.reset();
        active_decoder_name_.clear();
      }
      decoder_.reset();
      decoder_configured_ = false;
      active_source_ = source;
      target_format_ = target_format;
      source_has_no_audio_ = true;
      forward_window_.clear();
      reverse_window_.clear();
      stretch_states_.clear();
      eof_ = false;
      return {};
    }
    source_has_no_audio_ = false;

    const core::ChannelLayout in_layout =
        resolve_channel_layout(audio->audio.channel_layout, audio->audio.channel_count);
    hal::AudioDecoderConfig dec_cfg;
    dec_cfg.codec = audio->audio.codec_name;
    dec_cfg.sample_rate = audio->audio.sample_rate;
    dec_cfg.channel_count = audio->audio.channel_count;
    dec_cfg.channel_layout = in_layout;
    dec_cfg.bit_rate = audio->audio.bit_rate;
    dec_cfg.block_align = audio->audio.block_align;
    dec_cfg.bits_per_coded_sample = audio->audio.bits_per_coded_sample;
    dec_cfg.parameter_sets = audio->audio.parameter_sets;
    dec_cfg.initial_padding = audio->audio.initial_padding;
    dec_cfg.trailing_padding = audio->audio.trailing_padding;
    dec_cfg.seek_preroll = audio->audio.seek_preroll;

    Status dec_ok{};
    std::unique_ptr<hal::IAudioDecoder> next_decoder =
        create_configured_audio_decoder(backends_, dec_cfg, dec_ok, force_software);
    if (!next_decoder || !dec_ok.ok()) {
      return dec_ok.ok() ? Status(ErrorCode::decode_failed) : dec_ok;
    }

    const core::ChannelLayout out_layout = target_format.effective_layout();
    if (const Status conv_ok = converter_.configure(
            ffmpeg::SampleFormat::f32_planar, audio->audio.sample_rate, in_layout,
            ffmpeg::SampleFormat::f32_planar, target_format.sample_rate, out_layout);
        !conv_ok.ok()) {
      return conv_ok;
    }
    converter_configured_ = true;

    const std::string backend_name(next_decoder->query_capabilities().name);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      reader_ = std::move(next_reader);
      active_decoder_name_ = backend_name;
    }
    decoder_ = std::move(next_decoder);
    decoder_configured_ = true;
    using_software_fallback_ =
        force_software || (backend_name == "ffmpeg_soft_audio_decoder");
    active_source_ = source;
    source_sample_rate_ = audio->audio.sample_rate;
    source_channels_ = audio->audio.channel_count;
    source_layout_ = in_layout;
    target_format_ = target_format;
    forward_window_.clear();
    reverse_window_.clear();
    stretch_states_.clear();
    eof_ = false;
    return {};
  }

  Status drain_decoded_blocks(const AudioRequest& request, DecodedPcmWindow& window) {
    for (;;) {
      Expected<hal::AudioDecodedBlock> decoded = core::sync_wait(decoder_->retrieve(request.context));
      if (!decoded) {
        if (decoded.error() == ErrorCode::not_ready ||
            decoded.error() == ErrorCode::container_eof) {
          return {};
        }
        return decoded.error();
      }

      const hal::AudioDecodedBlock& block = decoded.value();
      if (block.frame_count == 0 || !block.samples.valid()) {
        continue;
      }

      const core::ChannelLayout block_layout =
          resolve_channel_layout(block.channel_layout, block.channel_count);
      const core::ChannelLayout target_layout = target_format_.effective_layout();

      // 若码流首帧或流中揭示的真实采样率/声道数/布局发生变化，动态重配转换器。
      if (block.sample_rate != source_sample_rate_ || block.channel_count != source_channels_ ||
          block_layout.effective_mask() != source_layout_.effective_mask()) {
        if (const Status reconf = converter_.configure(
                ffmpeg::SampleFormat::f32_planar, block.sample_rate, block_layout,
                ffmpeg::SampleFormat::f32_planar, target_format_.sample_rate, target_layout);
            !reconf.ok()) {
          return reconf;
        }
        source_sample_rate_ = block.sample_rate;
        source_channels_ = block.channel_count;
        source_layout_ = block_layout;
      }

      const auto* in_ptr = static_cast<const float*>(block.samples.payload());
      if (block.sample_rate == target_format_.sample_rate &&
          block.channel_count == target_format_.channel_count &&
          block_layout.effective_mask() == target_layout.effective_mask()) {
        // 采样率、声道数与声道布局完全一致时直接零重采样拷贝 planar float32。
        window.append_planar(block.pts, in_ptr, block.frame_count, block.frame_count,
                             target_format_);
        continue;
      }

      const std::size_t max_out = converter_.max_output_frames(block.frame_count);
      convert_scratch_.resize(max_out * static_cast<std::size_t>(target_format_.channel_count));
      const std::span<const float> in_span(
          in_ptr, block.frame_count * static_cast<std::size_t>(block.channel_count));
      Expected<std::size_t> out_frames =
          converter_.convert(in_span, block.frame_count, convert_scratch_, max_out);
      if (!out_frames) {
        return out_frames.error();
      }
      if (out_frames.value() > 0) {
        // SampleConverter 平面输出按 out_capacity(max_out) 作为声道步长。
        window.append_planar(block.pts, convert_scratch_.data(), out_frames.value(), max_out,
                             target_format_);
      }
    }
  }

  Status decode_until(const AudioRequest& request, DecodedPcmWindow& window,
                      std::chrono::nanoseconds target_end) {
    while (!eof_ && (!window.valid || window.end_ts() < target_end)) {
      if (request.cancelled() || request.context.epoch < current_epoch()) {
        return ErrorCode::cancelled;
      }

      Expected<ffmpeg::EncodedPacket> pkt =
          core::sync_wait(reader_->next_packet(StreamKind::audio));
      if (!pkt) {
        if (pkt.error() == ErrorCode::container_eof) {
          if (decoder_ != nullptr) {
            if (const Status eos = decoder_->signal_end_of_stream(); !eos.ok()) {
              return eos;
            }
            if (const Status drained = drain_decoded_blocks(request, window); !drained.ok()) {
              return drained;
            }
          }
          eof_ = true;
          break;
        }
        return pkt.error();
      }

      if (const Status sub = decoder_->submit_packet(pkt.value()); !sub.ok()) {
        return sub;
      }

      if (const Status drained = drain_decoded_blocks(request, window); !drained.ok()) {
        return drained;
      }
    }
    return {};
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

    void reset() noexcept {
      stretcher.reset();
      active = false;
      clip_id = 0;
      reversed = false;
      expected_timeline_start = std::chrono::nanoseconds::zero();
      fed_source_ts = std::chrono::nanoseconds::zero();
    }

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

  static bool should_time_stretch(const AudioClipRequest& clip) noexcept {
    return clip.preserve_pitch && std::isfinite(clip.effective_speed) &&
           std::fabs(clip.effective_speed - 1.0) > 1e-4;
  }

  static bool is_stretch_continuous(const StretchState& st, const AudioClipRequest& clip,
                                    AudioFormat fmt) noexcept {
    if (!st.active || st.clip_id != clip.clip_id || st.reversed != clip.reversed) {
      return false;
    }
    if (st.stretcher.sample_rate() != fmt.sample_rate ||
        st.stretcher.channel_count() != fmt.channel_count) {
      return false;
    }
    const auto delta = clip.slice_timeline_start - st.expected_timeline_start;
    const auto abs_delta = (delta >= std::chrono::nanoseconds::zero()) ? delta : -delta;
    return abs_delta <= std::chrono::milliseconds(5);
  }

  static void reset_or_update_stretch(StretchState& st, const AudioClipRequest& clip,
                                      AudioFormat fmt, std::chrono::nanoseconds start_source_ts,
                                      bool force_reset) {
    const bool format_changed = st.stretcher.sample_rate() != fmt.sample_rate ||
                                st.stretcher.channel_count() != fmt.channel_count;
    if (format_changed) {
      st.stretcher.configure(fmt.sample_rate, fmt.channel_count);
    }
    if (force_reset || format_changed || !is_stretch_continuous(st, clip, fmt)) {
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

  Status seek_forward_window(std::chrono::nanoseconds target_start) {
    forward_window_.clear();
    eof_ = false;
    if (decoder_ != nullptr) {
      static_cast<void>(decoder_->flush());
    }
    static_cast<void>(converter_.reset());
    reader_->set_abort(false);
    const std::chrono::nanoseconds seek_pos =
        target_start > kDecoderPrerollMargin ? (target_start - kDecoderPrerollMargin)
                                             : std::chrono::nanoseconds::zero();
    if (const Status sought = reader_->seek(seek_pos); !sought.ok()) {
      return sought;
    }
    last_reader_reversed_ = false;
    return {};
  }

  Status ensure_reverse_window_covers(const AudioRequest& request, const AudioClipRequest& clip,
                                      std::chrono::nanoseconds need_lo,
                                      std::chrono::nanoseconds need_hi) {
    const bool at_file_start = reverse_window_.start_ts() <= std::chrono::milliseconds(5);
    const bool start_covered =
        at_file_start ? (reverse_window_.start_ts() <= need_lo)
                      : (reverse_window_.start_ts() + kDecoderPrerollMargin <= need_lo);
    const bool covered =
        reverse_window_.valid && start_covered && reverse_window_.end_ts() >= need_hi;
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

    reverse_window_.clear();
    eof_ = false;
    if (decoder_ != nullptr) {
      static_cast<void>(decoder_->flush());
    }
    static_cast<void>(converter_.reset());
    reader_->set_abort(false);
    if (const Status sought = reader_->seek(seek_start); !sought.ok()) {
      return sought;
    }
    last_reader_reversed_ = true;
    return decode_until(request, reverse_window_, win_end);
  }

  Status render_forward_slice(const AudioRequest& request, const AudioClipRequest& clip,
                              AudioBlock& output, const core::EffectParams* params) {
    if (std::max(clip.source_start, clip.source_end) <= std::chrono::nanoseconds::zero()) {
      return {};
    }
    const std::chrono::nanoseconds need_start =
        std::max(std::chrono::nanoseconds::zero(), clip.source_start);
    const std::chrono::nanoseconds need_end = std::max(need_start, clip.source_end);
    const bool mode_switched = last_reader_reversed_.has_value() && *last_reader_reversed_;

    if (should_time_stretch(clip)) {
      StretchState& st = stretch_states_[clip.clip_id];
      const bool continuous = !mode_switched && is_stretch_continuous(st, clip, output.format);
      const std::chrono::nanoseconds read_start = continuous ? st.fed_source_ts : need_start;
      const bool need_seek =
          mode_switched || !forward_window_.valid || read_start < forward_window_.start_ts() ||
          read_start > forward_window_.end_ts() + kForwardSeekThreshold;
      if (need_seek) {
        if (const Status sought = seek_forward_window(need_start); !sought.ok()) {
          return sought;
        }
      }
      reset_or_update_stretch(st, clip, output.format, need_start,
                              /*force_reset=*/need_seek || mode_switched);

      const std::uint32_t channels = output.format.channel_count;
      const std::uint32_t sr = output.format.sample_rate;
      const auto out_frames = static_cast<std::size_t>(clip.output_frames);
      const std::chrono::nanoseconds clip_hi =
          std::max(clip.clip_source_in, clip.clip_source_out);
      const long double sample_ns = 1'000'000'000.0L / static_cast<long double>(sr);
      constexpr std::size_t kFeedChunk = 1024U;
      constexpr int kMaxFeedIterations = 64;

      st.ensure_scratch(channels, kFeedChunk, out_frames);
      for (int iter = 0; iter < kMaxFeedIterations && st.stretcher.available_frames() < out_frames;
           ++iter) {
        if (st.fed_source_ts >= clip_hi) {
          st.stretcher.flush();
          break;
        }
        const std::int64_t rem_samples =
            core::time_to_sample(clip_hi - st.fed_source_ts, sr);
        const std::size_t chunk =
            std::min<std::size_t>(kFeedChunk, static_cast<std::size_t>(std::max<std::int64_t>(1, rem_samples)));
        const std::chrono::nanoseconds chunk_end =
            std::min(clip_hi, st.fed_source_ts + core::sample_to_time(static_cast<std::int64_t>(chunk), sr));
        if (const Status dec = decode_until(request, forward_window_, chunk_end); !dec.ok()) {
          return dec;
        }
        if (eof_ && (!forward_window_.valid || st.fed_source_ts >= forward_window_.end_ts())) {
          st.stretcher.flush();
          break;
        }
        const long double base_ns = static_cast<long double>(st.fed_source_ts.count());
        for (std::size_t i = 0; i < chunk; ++i) {
          const std::chrono::nanoseconds ts{
              static_cast<std::int64_t>(base_ns + sample_ns * static_cast<long double>(i))};
          for (std::uint32_t c = 0; c < channels; ++c) {
            st.feed_channels[c][i] = forward_window_.sample_at(c, ts);
          }
        }
        st.stretcher.push_planar(st.feed_ptrs.data(), chunk);
        st.fed_source_ts = chunk_end;
      }

      const std::size_t popped = st.stretcher.pop_planar(st.pop_ptrs.data(), out_frames);
      if (popped < out_frames) {
        for (std::uint32_t c = 0; c < channels; ++c) {
          std::fill(st.pop_channels[c].begin() + static_cast<std::ptrdiff_t>(popped),
                    st.pop_channels[c].end(), 0.0F);
        }
      }

      mix_samples_into(clip, output, params, last_clip_gain_,
                       [&](std::uint32_t c, std::int64_t i) noexcept -> float {
                         return st.pop_channels[c][static_cast<std::size_t>(i)];
                       });
      st.expected_timeline_start =
          clip.slice_timeline_start + core::sample_to_time(clip.output_frames, sr);

      if (st.fed_source_ts > kForwardRetainMargin) {
        forward_window_.trim_before(st.fed_source_ts - kForwardRetainMargin);
      }
      return {};
    }

    const bool need_seek =
        mode_switched || !forward_window_.valid || need_start < forward_window_.start_ts() ||
        need_start > forward_window_.end_ts() + kForwardSeekThreshold;
    if (need_seek) {
      if (const Status sought = seek_forward_window(need_start); !sought.ok()) {
        return sought;
      }
    }

    if (const Status dec = decode_until(request, forward_window_, need_end); !dec.ok()) {
      return dec;
    }

    sample_slice_into(forward_window_, clip, output, params, last_clip_gain_);
    if (need_end > kForwardRetainMargin) {
      forward_window_.trim_before(need_end - kForwardRetainMargin);
    }
    return {};
  }

  // 分段反向窗口倒放：把 [win_start, win_end) 正向解码入 2 秒有界缓存，再反向采样。
  Status render_reverse_slice(const AudioRequest& request, const AudioClipRequest& clip,
                              AudioBlock& output, const core::EffectParams* params) {
    if (std::max(clip.source_start, clip.source_end) <= std::chrono::nanoseconds::zero()) {
      return {};
    }
    const std::chrono::nanoseconds need_lo =
        std::max(std::chrono::nanoseconds::zero(), std::min(clip.source_start, clip.source_end));
    const std::chrono::nanoseconds need_hi =
        std::max(need_lo, std::max(clip.source_start, clip.source_end));

    if (should_time_stretch(clip)) {
      StretchState& st = stretch_states_[clip.clip_id];
      const bool mode_switched = last_reader_reversed_.has_value() && !*last_reader_reversed_;
      const std::chrono::nanoseconds start_src =
          std::max(std::chrono::nanoseconds::zero(), clip.source_start);
      reset_or_update_stretch(st, clip, output.format, start_src, /*force_reset=*/mode_switched);

      const std::uint32_t channels = output.format.channel_count;
      const std::uint32_t sr = output.format.sample_rate;
      const auto out_frames = static_cast<std::size_t>(clip.output_frames);
      const std::chrono::nanoseconds clip_lo =
          std::max(std::chrono::nanoseconds::zero(),
                   std::min(clip.clip_source_in, clip.clip_source_out));
      const long double sample_ns = 1'000'000'000.0L / static_cast<long double>(sr);
      constexpr std::size_t kFeedChunk = 1024U;
      constexpr int kMaxFeedIterations = 64;

      st.ensure_scratch(channels, kFeedChunk, out_frames);
      for (int iter = 0; iter < kMaxFeedIterations && st.stretcher.available_frames() < out_frames;
           ++iter) {
        if (st.fed_source_ts <= clip_lo) {
          st.stretcher.flush();
          break;
        }
        const std::int64_t rem_samples =
            core::time_to_sample(st.fed_source_ts - clip_lo, sr);
        const std::size_t chunk =
            std::min<std::size_t>(kFeedChunk, static_cast<std::size_t>(std::max<std::int64_t>(1, rem_samples)));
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
            st.feed_channels[c][i] = reverse_window_.sample_at(c, ts);
          }
        }
        st.stretcher.push_planar(st.feed_ptrs.data(), chunk);
        st.fed_source_ts = chunk_lo;
      }

      const std::size_t popped = st.stretcher.pop_planar(st.pop_ptrs.data(), out_frames);
      if (popped < out_frames) {
        for (std::uint32_t c = 0; c < channels; ++c) {
          std::fill(st.pop_channels[c].begin() + static_cast<std::ptrdiff_t>(popped),
                    st.pop_channels[c].end(), 0.0F);
        }
      }

      mix_samples_into(clip, output, params, last_clip_gain_,
                       [&](std::uint32_t c, std::int64_t i) noexcept -> float {
                         return st.pop_channels[c][static_cast<std::size_t>(i)];
                       });
      st.expected_timeline_start =
          clip.slice_timeline_start + core::sample_to_time(clip.output_frames, sr);
      return {};
    }

    if (const Status cov = ensure_reverse_window_covers(request, clip, need_lo, need_hi);
        !cov.ok()) {
      return cov;
    }

    sample_slice_into(reverse_window_, clip, output, params, last_clip_gain_);
    return {};
  }

  template <typename SampleFn>
  static void mix_samples_into(const AudioClipRequest& clip, AudioBlock& output,
                               const core::EffectParams* params,
                               std::unordered_map<core::ClipId, float>& last_clip_gain,
                               SampleFn&& get_sample) {
    const std::uint32_t channels = output.format.channel_count;
    const std::int64_t frames = clip.output_frames;
    if (frames <= 0) {
      return;
    }
    const std::int64_t offset = clip.output_offset;
    const long double out_sample_ns =
        output.format.sample_rate > 0
            ? (1'000'000'000.0L / static_cast<long double>(output.format.sample_rate))
            : 0.0L;

    // 优先从 EffectParams 读取实时淡入/淡出时长（支持 L1 热更），未覆盖时回落 Clip 静态值。
    std::int64_t fade_in_ns = clip.fade_in.count();
    std::int64_t fade_out_ns = clip.fade_out.count();
    if (params != nullptr) {
      if (const auto* ca = params->find_clip_audio(clip.track, clip.clip_id); ca != nullptr) {
        fade_in_ns = ca->fade_in_ms > 0 ? ca->fade_in_ms * 1'000'000LL : 0LL;
        fade_out_ns = ca->fade_out_ms > 0 ? ca->fade_out_ms * 1'000'000LL : 0LL;
      }
    }
    const bool has_fade = (fade_in_ns > 0 || fade_out_ns > 0);
    const bool animated = (params != nullptr) && params->is_audio_animated(clip.track, clip.clip_id);

    auto eval_gain_at = [&](std::int64_t sample_index) -> float {
      if (params == nullptr) {
        return clip.gain;
      }
      const std::int64_t t_ns =
          clip.slice_timeline_start.count() +
          static_cast<std::int64_t>(out_sample_ns * static_cast<long double>(sample_index));
      const double t_ms = static_cast<double>(t_ns) / 1'000'000.0;
      const double local_ms =
          static_cast<double>(t_ns - clip.clip_timeline_start.count()) / 1'000'000.0;
      return params->eval_audio_gain(clip.track, clip.clip_id, t_ms, local_ms).value_or(clip.gain);
    };

    auto apply_fade = [&](std::int64_t sample_index, float g) -> float {
      if (!has_fade) {
        return g;
      }
      const std::int64_t t_ns =
          clip.slice_timeline_start.count() +
          static_cast<std::int64_t>(out_sample_ns * static_cast<long double>(sample_index));
      if (fade_in_ns > 0) {
        const std::int64_t from_start = t_ns - clip.clip_timeline_start.count();
        if (from_start < fade_in_ns) {
          g *= std::clamp(static_cast<float>(from_start) / static_cast<float>(fade_in_ns), 0.0F,
                          1.0F);
        }
      }
      if (fade_out_ns > 0) {
        const std::int64_t to_end = clip.clip_timeline_end.count() - t_ns;
        if (to_end < fade_out_ns) {
          g *= std::clamp(static_cast<float>(to_end) / static_cast<float>(fade_out_ns), 0.0F, 1.0F);
        }
      }
      return g;
    };

    const auto prev_it = last_clip_gain.find(clip.clip_id);
    float cur_gain = (prev_it != last_clip_gain.end()) ? prev_it->second : eval_gain_at(0);

    if (!animated) {
      // 静态/热更路径：相邻 Block 增益无跳变走常数快速路径；发生热更跳变或 mute 切换时做 ~5ms 线性爬坡防爆音。
      const float target_gain = eval_gain_at(0);
      const bool need_ramp = std::fabs(target_gain - cur_gain) > 1e-5F;
      const std::int64_t ramp_frames =
          need_ramp ? std::min<std::int64_t>(
                          frames, std::max<std::int64_t>(
                                      64, static_cast<std::int64_t>(output.format.sample_rate) / 200))
                    : 0;
      const float ramp_step =
          (ramp_frames > 0) ? ((target_gain - cur_gain) / static_cast<float>(ramp_frames)) : 0.0F;
      for (std::int64_t i = 0; i < frames; ++i) {
        const float g = (i < ramp_frames) ? (cur_gain + ramp_step * static_cast<float>(i + 1))
                                          : target_gain;
        const float env = apply_fade(i, g);
        for (std::uint32_t c = 0; c < channels; ++c) {
          output.channel_data(c)[offset + i] += get_sample(c, i) * env;
        }
      }
      last_clip_gain[clip.clip_id] =
          (ramp_frames >= frames && ramp_frames > 0)
              ? (cur_gain + ramp_step * static_cast<float>(frames))
              : target_gain;
      return;
    }

    // 关键帧动画路径：每 64 samples（≈1.33ms @ 48kHz）求值一次目标增益，子块内逐样本线性插值，消除 50Hz zipper noise。
    constexpr std::int64_t kSubBlock = 64;
    for (std::int64_t sb_start = 0; sb_start < frames; sb_start += kSubBlock) {
      const std::int64_t sb_len = std::min<std::int64_t>(kSubBlock, frames - sb_start);
      const float target_gain = eval_gain_at(sb_start + sb_len - 1);
      const float step = (target_gain - cur_gain) / static_cast<float>(sb_len);
      for (std::int64_t k = 0; k < sb_len; ++k) {
        const std::int64_t i = sb_start + k;
        const float g = cur_gain + step * static_cast<float>(k + 1);
        const float env = apply_fade(i, g);
        for (std::uint32_t c = 0; c < channels; ++c) {
          output.channel_data(c)[offset + i] += get_sample(c, i) * env;
        }
      }
      cur_gain = target_gain;
    }
    last_clip_gain[clip.clip_id] = cur_gain;
  }

  static void sample_slice_into(const DecodedPcmWindow& window, const AudioClipRequest& clip,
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

  std::string name_;
  core::Executor& executor_;
  [[maybe_unused]] core::TrackId track_ = 0;
  const core::BackendRegistry& backends_;

  mutable std::mutex mutex_;
  core::Metrics* metrics_ = nullptr;
  std::shared_ptr<const AssetTable> sources_;
  const core::EffectParamsVersion* params_version_ = nullptr;
  std::unordered_map<core::ClipId, float> last_clip_gain_;
  std::unique_ptr<ffmpeg::MediaStreamReader> reader_;
  std::string active_decoder_name_;
  std::uint64_t epoch_ = 0;
  bool needs_reset_ = false;

  core::AssetId active_source_ = 0;
  bool source_has_no_audio_ = false;
  std::uint32_t source_sample_rate_ = 0;
  std::uint32_t source_channels_ = 0;
  core::ChannelLayout source_layout_{};
  AudioFormat target_format_{};

  std::unique_ptr<hal::IAudioDecoder> decoder_;
  ffmpeg::SampleConverter converter_;
  bool decoder_configured_ = false;
  bool using_software_fallback_ = false;
  bool converter_configured_ = false;
  std::vector<float> convert_scratch_;

  DecodedPcmWindow forward_window_;
  DecodedPcmWindow reverse_window_;
  std::unordered_map<core::ClipId, StretchState> stretch_states_;
  std::optional<bool> last_reader_reversed_;
  bool eof_ = false;

  std::uint64_t last_epoch_ = 0;
  bool have_last_epoch_ = false;
};

AudioPipeline::AudioPipeline(EditorRuntime& runtime, AudioPipelineConfig config)
    : runtime_(runtime),
      config_(config),
      ring_(std::make_unique<core::SpscAudioRingBuffer>(config.ring_capacity_frames,
                                                        config.output_format.channel_count)),
      mixer_(std::make_unique<core::AudioMixer>("audio.mixer", runtime.audio_mix)),
      realtime_sink_(
          std::make_unique<core::RealtimeAudioSink>("audio.realtime_sink", runtime.audio, *ring_)) {
  sync_metrics();
}

AudioPipeline::AudioPipeline(EditorRuntime& runtime, core::IAudioCommitter& committer,
                             AudioPipelineConfig config)
    : runtime_(runtime),
      config_(config),
      offline_committer_(&committer),
      mixer_(std::make_unique<core::AudioMixer>("audio.mixer", runtime.audio_mix)),
      offline_sink_(std::make_unique<core::OfflineAudioSink>("audio.offline_sink", runtime.audio,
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
      std::make_unique<core::RealtimeAudioSink>("audio.realtime_sink", runtime_.audio, *ring_);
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
  offline_sink_ = std::make_unique<core::OfflineAudioSink>("audio.offline_sink", runtime_.audio,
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

core::Task<core::AudioResult> AudioPipeline::execute(const core::AudioRequest& request) {
  if (request.cancelled()) {
    co_return core::AudioResult::cancelled();
  }
  if (!mixer_) {
    co_return core::AudioResult::failed(core::ExecError::invalid_state);
  }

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
    co_return co_await realtime_sink_->consume(request, std::move(mixed));
  }
  if (offline_sink_ != nullptr) {
    co_return co_await offline_sink_->consume(request, std::move(mixed));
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
