// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Linux 音频播放输出后端（实现 hal::IAudioOutput）：
// - 运行期动态加载 libasound.so.2（LGPL v2.1+），零编译期开发头依赖；
// - 通过 ALSA "default" PCM 透明兼容 PipeWire（pipewire-alsa）、PulseAudio 与嵌入式裸 ALSA；
// - 优先使用 SND_PCM_FORMAT_FLOAT_LE 交错直出，硬件不支持时自动降级 S16_LE（零回调内堆分配）。

#include <chrono>
#include <memory>
#include <string_view>

#include "yacut/hal/audio_output.hpp"

namespace yacut::platform::linux_platform {

inline constexpr std::string_view kLinuxAlsaAudioOutputName = "linux_alsa_audio_output";

class LinuxAlsaAudioOutput final : public hal::IAudioOutput {
 public:
  LinuxAlsaAudioOutput();
  ~LinuxAlsaAudioOutput() override;

  LinuxAlsaAudioOutput(const LinuxAlsaAudioOutput&) = delete;
  LinuxAlsaAudioOutput& operator=(const LinuxAlsaAudioOutput&) = delete;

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

}  // namespace yacut::platform::linux_platform
