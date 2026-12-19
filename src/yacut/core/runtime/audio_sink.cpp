// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/runtime/audio_sink.hpp"

#include <cmath>
#include <utility>

#include "yacut/core/runtime/run_on.hpp"

namespace yacut::core {
namespace {

std::uint64_t planar_to_interleaved(const AudioBlock& block, std::vector<float>& out) {
  const std::uint32_t channels = block.format.channel_count;
  const std::size_t frames = static_cast<std::size_t>(block.frames);
  out.resize(frames * static_cast<std::size_t>(channels));

  std::uint64_t nonzero = 0;
  for (std::size_t i = 0; i < frames; ++i) {
    for (std::uint32_t c = 0; c < channels; ++c) {
      const float sample = block.channel_data(c)[i];
      out[i * static_cast<std::size_t>(channels) + static_cast<std::size_t>(c)] = sample;
      if (std::fabs(sample) > 1e-7F) {
        ++nonzero;
      }
    }
  }
  return nonzero;
}

}  // namespace

RealtimeAudioSink::RealtimeAudioSink(std::string_view name, Executor& executor,
                                     SpscAudioRingBuffer& ring)
    : name_(name), executor_(executor), ring_(ring) {}

Task<AudioResult> RealtimeAudioSink::consume(AudioRequest request, AudioResult upstream) {
  // request 按值持有：run_on 的转发 lambda 会活过调用语句，引用捕获会在协程挂起期悬垂。
  const core::TokenContext context = request.context;
  return run_on<AudioResult>(
      executor_, context, name_, metrics(),
      [this, req = std::move(request), res = std::move(upstream)]() mutable -> Task<AudioResult> {
        co_return consume_on_executor(req, std::move(res));
      });
}

AudioResult RealtimeAudioSink::consume_on_executor(const AudioRequest& request,
                                                   AudioResult upstream) {
  if (upstream.status != ExecStatus::ok) {
    return upstream;
  }
  if (request.cancelled() || request.context.epoch != ring_.epoch()) {
    return AudioResult::cancelled();
  }
  if (!upstream.samples.valid()) {
    return AudioResult::failed(ExecError::execution_failed);
  }

  const std::uint64_t nonzero = planar_to_interleaved(upstream.samples, scratch_interleaved_);
  PhaseTimer present(metrics());
  const std::size_t written = ring_.write(scratch_interleaved_, request.context.epoch);
  present.record(WaitPhase::present, name_, request.context);
  if (written == 0 && request.context.epoch != ring_.epoch()) {
    return AudioResult::cancelled();
  }

  ++written_blocks_;
  written_frames_ += written;
  nonzero_samples_ += nonzero;
  return upstream;
}

OfflineAudioSink::OfflineAudioSink(std::string_view name, Executor& executor,
                                   IAudioCommitter& committer)
    : name_(name), executor_(executor), committer_(committer) {}

Task<AudioResult> OfflineAudioSink::consume(AudioRequest request, AudioResult upstream) {
  // 同 RealtimeAudioSink：按值持有 request，避免转发 lambda 活过调用语句后引用悬垂。
  const core::TokenContext context = request.context;
  return run_on<AudioResult>(
      executor_, context, name_, metrics(),
      [this, req = std::move(request), res = std::move(upstream)]() mutable -> Task<AudioResult> {
        co_return consume_on_executor(req, std::move(res));
      });
}

AudioResult OfflineAudioSink::consume_on_executor(const AudioRequest& request,
                                                  AudioResult upstream) {
  if (upstream.status != ExecStatus::ok) {
    return upstream;
  }
  if (request.cancelled()) {
    return AudioResult::cancelled();
  }
  if (!upstream.samples.valid()) {
    return AudioResult::failed(ExecError::execution_failed);
  }

  (void)planar_to_interleaved(upstream.samples, scratch_interleaved_);
  const std::size_t frames = static_cast<std::size_t>(upstream.samples.frames);
  PhaseTimer present(metrics());
  const Status status = committer_.commit(request, scratch_interleaved_, frames);
  present.record(WaitPhase::present, name_, request.context);
  if (!status.ok()) {
    return AudioResult::failed(ExecError::execution_failed);
  }

  ++committed_blocks_;
  committed_frames_ += frames;
  return upstream;
}

}  // namespace yacut::core
