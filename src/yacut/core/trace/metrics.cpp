// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/trace/metrics.hpp"

namespace yacut::core {

Metrics::Metrics(MetricsSink& sink, NowFunction now_fn) noexcept : sink_(&sink), now_(now_fn) {
  if (now_ == nullptr) {
    now_ = &Clock::now;
  }
}

Metrics::Metrics(std::shared_ptr<MetricsSink> sink, NowFunction now_fn) noexcept
    : sink_owner_(std::move(sink)), sink_(sink_owner_.get()), now_(now_fn) {
  if (now_ == nullptr) {
    now_ = &Clock::now;
  }
}

void Metrics::phase(WaitPhase phase, std::string_view node, const TokenContext& context,
                    std::chrono::nanoseconds duration) const {
  if (sink_ == nullptr) {
    return;
  }

  PhaseSample sample;
  sample.phase = phase;
  sample.node = node;
  sample.token_id = context.id;
  sample.epoch = context.epoch;
  sample.duration = duration;
  sink_->on_phase(sample);
}

PhaseTimer::PhaseTimer(const Metrics* metrics) noexcept : metrics_(metrics) {
  if (metrics_ != nullptr && metrics_->enabled()) {
    start_ = metrics_->now();
  }
}

std::chrono::nanoseconds PhaseTimer::elapsed() const noexcept {
  if (metrics_ == nullptr || !metrics_->enabled()) {
    return std::chrono::nanoseconds::zero();
  }
  return metrics_->now() - start_;
}

void PhaseTimer::record(WaitPhase phase, std::string_view node,
                        const TokenContext& context) const {
  if (metrics_ == nullptr || !metrics_->enabled()) {
    return;
  }
  metrics_->phase(phase, node, context, elapsed());
}

}  // namespace yacut::core
