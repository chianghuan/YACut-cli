// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Android 原生实时音频输出（NDK AAudio，minSdk 26+）。
//
// 职责边界：
// - 实现 hal::IAudioOutput：交错 float32 低延迟共享拉模型（内置软膝 tanh 限幅、NaN/Inf 净化与
//   启播/重连 5ms 线性淡入防爆音，与 IosAudioOutput 保持一致听感）；
// - 断连自愈：通过 AAudio error callback 捕获 AAUDIO_ERROR_DISCONNECTED（耳机/蓝牙路由切换），
//   唤醒专用恢复线程安全关闭并按有界退避重建音频流（绝不在 AAudio 回调内调用 close），
//   不可用时安静退出活跃态交由 PlaybackClock 平滑切回墙钟静音模式；
// - 纯 C++20 头文件，零 <aaudio/AAudio.h> 泄漏。

#include <chrono>
#include <memory>
#include <string_view>

#include "yacut/export.hpp"
#include "yacut/hal/audio_output.hpp"

namespace yacut::platform::android {

inline constexpr std::string_view kAndroidAAudioOutputName = "android_aaudio_output";

class YACUT_API AAudioOutput final : public hal::IAudioOutput {
 public:
  AAudioOutput();
  ~AAudioOutput() override;

  AAudioOutput(const AAudioOutput&) = delete;
  AAudioOutput& operator=(const AAudioOutput&) = delete;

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

}  // namespace yacut::platform::android
