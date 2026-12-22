// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// iOS 原生实时音频输出（AudioQueue + AVAudioSession）。
//
// 职责边界：
// - 实现 hal::IAudioOutput：交错 float32 三缓冲拉模型（内置硬件采样率转换、软限幅防削波与启播 5ms 淡入防爆音）；
// - 管理 AVAudioSession（Playback / MoviePlayback 模式、蓝牙/耳机路由变化刷新延迟、来电打断自动暂停/恢复）；
// - 通过 device_latency() 上报硬件输出延迟 + 队列缓冲时长给 PlaybackClock，
//   确保扬声器与 AirPods/蓝牙耳机下的音画严格同步；
// - 纯 C++20 头文件，零 Objective-C / AudioToolbox / AVFoundation 泄漏。

#include <chrono>
#include <memory>

#include "yacut/export.hpp"
#include "yacut/hal/audio_output.hpp"

namespace yacut::platform::ios {

class YACUT_API IosAudioOutput final : public hal::IAudioOutput {
 public:
  IosAudioOutput();
  ~IosAudioOutput() override;

  IosAudioOutput(const IosAudioOutput&) = delete;
  IosAudioOutput& operator=(const IosAudioOutput&) = delete;

  core::Status open(const hal::AudioOutputConfig& config) override;
  core::Status start(hal::AudioFillCallback fill, void* user) override;
  void stop() noexcept override;
  std::chrono::nanoseconds device_latency() const noexcept override;
  hal::AudioOutputConfig format() const noexcept override;
  void close() noexcept override;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace yacut::platform::ios
