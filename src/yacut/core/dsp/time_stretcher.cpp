// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/dsp/time_stretcher.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "signalsmith-stretch.h"

namespace yacut::core::dsp {
namespace {

constexpr double kUnitSpeedTolerance = 1e-6;
constexpr double kZeroPitchTolerance = 1e-6;
constexpr double kUnitFormantTolerance = 1e-6;
constexpr long kDeterministicSeed = 0x59414355L;  // "YACU"
constexpr std::size_t kMaxProcessChunkIn = 8192U;
constexpr std::size_t kMaxProcessChunkOut = 8192U;

inline float sanitize_sample(float v) noexcept { return std::isfinite(v) ? v : 0.0F; }

double clamp_speed(double speed) noexcept {
  if (!std::isfinite(speed) || speed <= 0.0) {
    return 1.0;
  }
  return std::clamp(speed, TimeStretcher::kMinSpeed, TimeStretcher::kMaxSpeed);
}

double sanitize_pitch_semitones(double semitones) noexcept {
  if (!std::isfinite(semitones)) {
    return 0.0;
  }
  return std::clamp(semitones, -48.0, 48.0);
}

double sanitize_formant_factor(double factor) noexcept {
  if (!std::isfinite(factor) || factor <= 0.0) {
    return 1.0;
  }
  return std::clamp(factor, 0.25, 4.0);
}

bool is_unit_speed(double speed) noexcept {
  return std::fabs(speed - 1.0) <= kUnitSpeedTolerance;
}

bool is_zero_pitch(double semitones) noexcept {
  return std::fabs(semitones) <= kZeroPitchTolerance;
}

bool is_unit_formant(double factor) noexcept {
  return std::fabs(factor - 1.0) <= kUnitFormantTolerance;
}

}  // namespace

struct TimeStretcher::Impl {
  signalsmith::stretch::SignalsmithStretch<float> stretch{kDeterministicSeed};

  std::uint32_t sample_rate = 48000;
  std::uint32_t channel_count = 2;
  double speed = 1.0;
  TimeStretcherQuality quality_mode = TimeStretcherQuality::default_quality;
  double pitch_semitones = 0.0;
  double formant_factor = 1.0;

  std::size_t input_latency = 0;
  std::size_t output_latency = 0;
  std::size_t window_size = 0;
  std::size_t hop_size = 0;

  // 输入环形/紧凑平面缓冲（存放尚未送入 Signalsmith 的样本）。
  std::vector<std::vector<float>> in_buf;
  std::size_t in_head = 0;

  // 输出平面缓冲（已完成延迟丢弃，等待调用方 pop）。
  std::vector<std::vector<float>> out_buf;
  std::size_t out_head = 0;

  // 临时平面工作缓冲与指针数组（避免热路径反复分配）。
  std::vector<const float*> in_ptrs;
  std::vector<std::vector<float>> scratch_out;
  std::vector<float*> scratch_out_ptrs;

  // 流式对齐状态：
  // - primed: 首批 input_latency 帧已通过 stretch.seek() 填满分析窗左半，使第 0 帧精准落于分析中心；
  // - discard_remaining: 需从 stretch 输出头部丢弃的合成延迟样本数（初始为 output_latency）；
  // - out_frac_acc: 双精度分数输出样本累加器，消除长时流式截断漂移。
  bool primed = false;
  bool has_started = false;
  std::size_t discard_remaining = 0;
  double out_frac_acc = 0.0;

  bool is_passthrough() const noexcept {
    return !has_started && is_unit_speed(speed) && is_zero_pitch(pitch_semitones) &&
           is_unit_formant(formant_factor);
  }

  void apply_pitch_and_formant() {
    stretch.setTransposeSemitones(static_cast<float>(pitch_semitones));
    stretch.setFormantFactor(static_cast<float>(formant_factor));
  }

  void configure(std::uint32_t sr, std::uint32_t ch, TimeStretcherQuality mode) {
    sample_rate = sr > 0 ? sr : 48000U;
    channel_count = ch > 0 ? ch : 1U;
    quality_mode = mode;

    const auto n_ch = static_cast<int>(channel_count);
    const auto f_sr = static_cast<float>(sample_rate);
    if (quality_mode == TimeStretcherQuality::realtime_cheaper) {
      stretch.presetCheaper(n_ch, f_sr);
    } else {
      stretch.presetDefault(n_ch, f_sr);
    }
    apply_pitch_and_formant();

    input_latency = static_cast<std::size_t>(std::max(0, stretch.inputLatency()));
    output_latency = static_cast<std::size_t>(std::max(0, stretch.outputLatency()));
    window_size = static_cast<std::size_t>(std::max(0, stretch.blockSamples()));
    hop_size = static_cast<std::size_t>(std::max(0, stretch.intervalSamples()));

    in_buf.assign(channel_count, {});
    out_buf.assign(channel_count, {});
    in_ptrs.assign(channel_count, nullptr);
    scratch_out.assign(channel_count, {});
    scratch_out_ptrs.assign(channel_count, nullptr);

    reset();
  }

  void reset() noexcept {
    try {
      stretch.reset();
    } catch (...) {
      // SignalsmithStretch::reset() 仅按现有尺寸重置内部缓冲；极端异常下确保状态复位以满足 noexcept 契约。
      has_started = false;
    }
    in_head = 0;
    out_head = 0;
    primed = false;
    has_started = false;
    discard_remaining = output_latency;
    out_frac_acc = 0.0;
    for (auto& ch : in_buf) {
      ch.clear();
    }
    for (auto& ch : out_buf) {
      ch.clear();
    }
  }

  void ensure_scratch_out(std::size_t frames) {
    for (std::uint32_t c = 0; c < channel_count; ++c) {
      if (scratch_out[c].size() < frames) {
        scratch_out[c].resize(frames);
      }
      scratch_out_ptrs[c] = scratch_out[c].data();
    }
  }

  void append_output_with_discard(std::size_t produced_frames) {
    if (produced_frames == 0) {
      return;
    }
    std::size_t skip = 0;
    if (discard_remaining > 0) {
      skip = std::min(discard_remaining, produced_frames);
      discard_remaining -= skip;
    }
    const std::size_t keep = produced_frames - skip;
    if (keep == 0) {
      return;
    }
    const std::size_t old_size = out_buf[0].size();
    for (std::uint32_t c = 0; c < channel_count; ++c) {
      auto& dst = out_buf[c];
      dst.resize(old_size + keep);
      const float* src = scratch_out[c].data() + skip;
      for (std::size_t i = 0; i < keep; ++i) {
        dst[old_size + i] = sanitize_sample(src[i]);
      }
    }
  }

  std::size_t in_available() const noexcept {
    if (in_buf.empty() || in_head >= in_buf[0].size()) {
      return 0;
    }
    return in_buf[0].size() - in_head;
  }

  void compact_input_if_needed() {
    if (in_head == 0 || in_buf.empty()) {
      return;
    }
    if (in_head >= in_buf[0].size()) {
      for (auto& ch : in_buf) {
        ch.clear();
      }
      in_head = 0;
      return;
    }
    const std::size_t threshold = std::max<std::size_t>(window_size * 2U, 8192U);
    if (in_head >= threshold) {
      const auto shift = static_cast<std::ptrdiff_t>(in_head);
      for (auto& ch : in_buf) {
        ch.erase(ch.begin(), ch.begin() + shift);
      }
      in_head = 0;
    }
  }

  void compact_output_if_needed() {
    if (out_head == 0 || out_buf.empty()) {
      return;
    }
    if (out_head >= out_buf[0].size()) {
      for (auto& ch : out_buf) {
        ch.clear();
      }
      out_head = 0;
      return;
    }
    const std::size_t threshold = std::max<std::size_t>(window_size * 2U, 8192U);
    if (out_head >= threshold) {
      const auto shift = static_cast<std::ptrdiff_t>(out_head);
      for (auto& ch : out_buf) {
        ch.erase(ch.begin(), ch.begin() + shift);
      }
      out_head = 0;
    }
  }

  void run_process_chunk(std::size_t in_frames, std::size_t out_frames) {
    if (out_frames == 0) {
      return;
    }
    ensure_scratch_out(out_frames);
    for (std::uint32_t c = 0; c < channel_count; ++c) {
      in_ptrs[c] = in_buf[c].data() + in_head;
    }
    stretch.process(in_ptrs.data(), static_cast<int>(in_frames), scratch_out_ptrs.data(),
                    static_cast<int>(out_frames));
    in_head += in_frames;
    append_output_with_discard(out_frames);
  }

  void process_available() {
    if (in_buf.empty()) {
      return;
    }
    has_started = true;

    // 预热阶段：攒够 input_latency 帧后一次性 seek，使首帧恰好处于 STFT 分析窗中心。
    if (!primed) {
      if (in_available() < input_latency) {
        return;
      }
      if (input_latency > 0) {
        for (std::uint32_t c = 0; c < channel_count; ++c) {
          in_ptrs[c] = in_buf[c].data() + in_head;
        }
        stretch.seek(in_ptrs.data(), static_cast<int>(input_latency), speed);
        in_head += input_latency;
        compact_input_if_needed();
      }
      primed = true;
    }

    // 稳态流式处理：按双精度分数累加器精确换算输出帧数，避免长时累积漂移。
    while (in_available() > 0) {
      const std::size_t avail = in_available();
      const auto max_in_for_out = static_cast<std::size_t>(
          std::max(1.0, std::floor(static_cast<double>(kMaxProcessChunkOut) * speed)));
      const std::size_t chunk_in = std::min({avail, kMaxProcessChunkIn, max_in_for_out});

      const double out_exact = out_frac_acc + (static_cast<double>(chunk_in) / speed);
      const auto chunk_out = static_cast<std::size_t>(std::floor(out_exact));
      if (chunk_out == 0) {
        // 输入块太短（如高倍速推入极少样本），暂留 in_buf 等下次推入或 flush 再一并处理。
        break;
      }
      out_frac_acc = out_exact - static_cast<double>(chunk_out);
      run_process_chunk(chunk_in, chunk_out);
      compact_input_if_needed();
    }
  }

  void flush() {
    if (in_buf.empty() || is_passthrough()) {
      return;
    }

    const std::size_t rem_real = in_available();
    if (!primed && rem_real == 0) {
      return;
    }

    std::size_t zero_feed_in = 0;
    if (!primed) {
      // 极短流（总输入 < input_latency）：先零填充到 input_latency 完成 seek，
      // 随后再补 rem_real 帧零样本将最后有效样本推进至分析中心。
      const std::size_t pad = input_latency - rem_real;
      if (pad > 0) {
        for (auto& ch : in_buf) {
          ch.resize(ch.size() + pad, 0.0F);
        }
      }
      if (input_latency > 0) {
        for (std::uint32_t c = 0; c < channel_count; ++c) {
          in_ptrs[c] = in_buf[c].data() + in_head;
        }
        stretch.seek(in_ptrs.data(), static_cast<int>(input_latency), speed);
        in_head += input_latency;
        compact_input_if_needed();
      }
      primed = true;
      zero_feed_in = rem_real;
    } else {
      // 已预热：in_buf 中可能仍有少量未达 1 输出帧的残留样本，外加 STFT 输入缓冲内的 input_latency 帧。
      zero_feed_in = input_latency;
    }

    if (zero_feed_in > 0) {
      for (auto& ch : in_buf) {
        ch.resize(ch.size() + zero_feed_in, 0.0F);
      }
    }

    // 推进剩余输入与补零样本，使全部真实输入都完成分析。
    std::size_t total_in_tail = in_available();
    const double total_exact_out = out_frac_acc + (static_cast<double>(total_in_tail) / speed);
    std::size_t remaining_out = static_cast<std::size_t>(std::llround(total_exact_out));
    out_frac_acc = 0.0;

    while (total_in_tail > 0 && remaining_out > 0) {
      const std::size_t chunk_in = std::min(total_in_tail, kMaxProcessChunkIn);
      std::size_t chunk_out = 0;
      if (chunk_in == total_in_tail) {
        chunk_out = remaining_out;
      } else {
        const double frac_out =
            static_cast<double>(remaining_out) *
            (static_cast<double>(chunk_in) / static_cast<double>(total_in_tail));
        chunk_out = std::clamp<std::size_t>(
            static_cast<std::size_t>(std::llround(frac_out)), 1U,
            std::min(remaining_out, kMaxProcessChunkOut));
      }
      run_process_chunk(chunk_in, chunk_out);
      total_in_tail -= chunk_in;
      remaining_out -= chunk_out;
      compact_input_if_needed();
    }

    // 刷出 STFT 合成延迟尾部（output_latency 帧），确保总输出帧数 == round(total_in / speed)。
    if (output_latency > 0) {
      ensure_scratch_out(output_latency);
      stretch.flush(scratch_out_ptrs.data(), static_cast<int>(output_latency),
                    static_cast<float>(speed));
      append_output_with_discard(output_latency);
    }

    // 重置输入与 STFT 内部状态，保留 out_buf 供调用方继续 pop。
    stretch.reset();
    for (auto& ch : in_buf) {
      ch.clear();
    }
    in_head = 0;
    primed = false;
    has_started = false;
    discard_remaining = output_latency;
    out_frac_acc = 0.0;
  }
};

TimeStretcher::TimeStretcher(TimeStretcherConfig config)
    : impl_(std::make_unique<Impl>()) {
  impl_->speed = clamp_speed(config.speed);
  impl_->pitch_semitones = sanitize_pitch_semitones(config.pitch_semitones);
  impl_->formant_factor = sanitize_formant_factor(config.formant_factor);
  impl_->configure(config.sample_rate, config.channel_count, config.quality_mode);
}

TimeStretcher::~TimeStretcher() = default;
TimeStretcher::TimeStretcher(TimeStretcher&&) noexcept = default;
TimeStretcher& TimeStretcher::operator=(TimeStretcher&&) noexcept = default;

void TimeStretcher::configure(std::uint32_t sample_rate, std::uint32_t channel_count) {
  impl_->configure(sample_rate, channel_count, impl_->quality_mode);
}

void TimeStretcher::configure(std::uint32_t sample_rate, std::uint32_t channel_count,
                              TimeStretcherQuality quality_mode) {
  impl_->configure(sample_rate, channel_count, quality_mode);
}

void TimeStretcher::set_speed(double speed) noexcept { impl_->speed = clamp_speed(speed); }

double TimeStretcher::speed() const noexcept { return impl_->speed; }

void TimeStretcher::set_pitch_semitones(double semitones) noexcept {
  impl_->pitch_semitones = sanitize_pitch_semitones(semitones);
  impl_->apply_pitch_and_formant();
}

double TimeStretcher::pitch_semitones() const noexcept { return impl_->pitch_semitones; }

void TimeStretcher::set_formant_factor(double factor) noexcept {
  impl_->formant_factor = sanitize_formant_factor(factor);
  impl_->apply_pitch_and_formant();
}

double TimeStretcher::formant_factor() const noexcept { return impl_->formant_factor; }

TimeStretcherQuality TimeStretcher::quality_mode() const noexcept { return impl_->quality_mode; }

std::uint32_t TimeStretcher::sample_rate() const noexcept { return impl_->sample_rate; }

std::uint32_t TimeStretcher::channel_count() const noexcept { return impl_->channel_count; }

bool TimeStretcher::is_passthrough() const noexcept { return impl_->is_passthrough(); }

void TimeStretcher::reset() noexcept { impl_->reset(); }

std::size_t TimeStretcher::available_frames() const noexcept {
  if (impl_->out_buf.empty() || impl_->out_head >= impl_->out_buf[0].size()) {
    return 0;
  }
  return impl_->out_buf[0].size() - impl_->out_head;
}

void TimeStretcher::push_planar(const float* const* channels, std::size_t frames) {
  if (channels == nullptr || frames == 0 || impl_->channel_count == 0) {
    return;
  }

  if (impl_->is_passthrough()) {
    for (std::uint32_t c = 0; c < impl_->channel_count; ++c) {
      const float* src = channels[c];
      auto& dst = impl_->out_buf[c];
      const std::size_t old_size = dst.size();
      dst.resize(old_size + frames);
      if (src == nullptr) {
        std::fill_n(dst.data() + old_size, frames, 0.0F);
      } else {
        for (std::size_t i = 0; i < frames; ++i) {
          dst[old_size + i] = sanitize_sample(src[i]);
        }
      }
    }
    return;
  }

  const std::size_t old_size = impl_->in_buf[0].size();
  for (std::uint32_t c = 0; c < impl_->channel_count; ++c) {
    const float* src = channels[c];
    auto& dst = impl_->in_buf[c];
    dst.resize(old_size + frames);
    if (src == nullptr) {
      std::fill_n(dst.data() + old_size, frames, 0.0F);
    } else {
      for (std::size_t i = 0; i < frames; ++i) {
        dst[old_size + i] = sanitize_sample(src[i]);
      }
    }
  }

  impl_->process_available();
}

void TimeStretcher::push_interleaved(const float* interleaved, std::size_t frames) {
  if (interleaved == nullptr || frames == 0 || impl_->channel_count == 0) {
    return;
  }

  const std::size_t ch_count = static_cast<std::size_t>(impl_->channel_count);
  if (impl_->is_passthrough()) {
    const std::size_t old_size = impl_->out_buf[0].size();
    for (std::uint32_t c = 0; c < impl_->channel_count; ++c) {
      impl_->out_buf[c].resize(old_size + frames);
    }
    for (std::size_t i = 0; i < frames; ++i) {
      const std::size_t base = i * ch_count;
      for (std::uint32_t c = 0; c < impl_->channel_count; ++c) {
        impl_->out_buf[c][old_size + i] = sanitize_sample(interleaved[base + c]);
      }
    }
    return;
  }

  const std::size_t old_size = impl_->in_buf[0].size();
  for (std::uint32_t c = 0; c < impl_->channel_count; ++c) {
    impl_->in_buf[c].resize(old_size + frames);
  }
  for (std::size_t i = 0; i < frames; ++i) {
    const std::size_t base = i * ch_count;
    for (std::uint32_t c = 0; c < impl_->channel_count; ++c) {
      impl_->in_buf[c][old_size + i] = sanitize_sample(interleaved[base + c]);
    }
  }

  impl_->process_available();
}

void TimeStretcher::flush() { impl_->flush(); }

std::size_t TimeStretcher::pop_planar(float* const* channels, std::size_t max_frames) {
  if (channels == nullptr || max_frames == 0) {
    return 0;
  }
  const std::size_t avail = available_frames();
  const std::size_t count = std::min(avail, max_frames);
  if (count == 0) {
    return 0;
  }
  for (std::uint32_t c = 0; c < impl_->channel_count; ++c) {
    if (channels[c] != nullptr) {
      std::copy_n(impl_->out_buf[c].data() + impl_->out_head, count, channels[c]);
    }
  }
  impl_->out_head += count;
  impl_->compact_output_if_needed();
  return count;
}

std::size_t TimeStretcher::pop_interleaved(float* interleaved, std::size_t max_frames) {
  if (interleaved == nullptr || max_frames == 0) {
    return 0;
  }
  const std::size_t avail = available_frames();
  const std::size_t count = std::min(avail, max_frames);
  if (count == 0) {
    return 0;
  }
  const std::size_t ch_count = static_cast<std::size_t>(impl_->channel_count);
  for (std::size_t i = 0; i < count; ++i) {
    const std::size_t base = i * ch_count;
    for (std::uint32_t c = 0; c < impl_->channel_count; ++c) {
      interleaved[base + c] = impl_->out_buf[c][impl_->out_head + i];
    }
  }
  impl_->out_head += count;
  impl_->compact_output_if_needed();
  return count;
}

std::size_t TimeStretcher::input_latency() const noexcept { return impl_->input_latency; }

std::size_t TimeStretcher::output_latency() const noexcept { return impl_->output_latency; }

std::size_t TimeStretcher::window_size() const noexcept { return impl_->window_size; }

std::size_t TimeStretcher::hop_size() const noexcept { return impl_->hop_size; }

std::size_t TimeStretcher::search_radius() const noexcept { return 0; }

}  // namespace yacut::core::dsp
