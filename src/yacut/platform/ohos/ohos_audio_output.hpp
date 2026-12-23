// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// HarmonyOS (OHOS) 原生实时音频输出（NDK OHAudio，API 12+）。
//
// 职责边界：
// - 实现 hal::IAudioOutput：交错 float32 低延迟拉模型（内置软膝 tanh 限幅、NaN/Inf 净化与
//   启播/重连 5ms 线性淡入防爆音，与 AAudioOutput / IosAudioOutput 保持一致听感）；
// - 支持 pause / resume / flush / volume 控制与硬件时间戳延迟估计；
// - 音频焦点打断与错误自愈：通过 OnInterruptEvent / OnError 回调安全触发专用恢复线程重建流
//   （绝不在 OHAudio 回调线程内调用 OH_AudioRenderer_Release / Stop），不可用时安静退回
//   墙钟静音模式；
// - 纯 C++20 头文件，零 <ohaudio/*.h> 泄漏。

#include <chrono>
#include <memory>
#include <string_view>

#include "yacut/export.hpp"
#include "yacut/hal/audio_output.hpp"

namespace yacut::platform::ohos {

inline constexpr std::string_view kOhosAudioOutputName = "ohos_ohaudio";

class YACUT_API OhosAudioOutput final : public hal::IAudioOutput {
 public:
  OhosAudioOutput();
  ~OhosAudioOutput() override;

  OhosAudioOutput(const OhosAudioOutput&) = delete;
  OhosAudioOutput& operator=(const OhosAudioOutput&) = delete;

  core::Status open(const hal::AudioOutputConfig& config) override;
  core::Status start(hal::AudioFillCallback fill, void* user) override;
  void stop() noexcept override;
  std::chrono::nanoseconds device_latency() const noexcept override;
  hal::AudioOutputConfig format() const noexcept override;
  void close() noexcept override;

  // OHOS 扩展控制接口（暂停/恢复/清缓冲/音量调节）。
  core::Status pause() noexcept;
  core::Status resume() noexcept;
  core::Status flush() noexcept;
  core::Status set_volume(float volume) noexcept;
  float volume() const noexcept;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace yacut::platform::ohos
