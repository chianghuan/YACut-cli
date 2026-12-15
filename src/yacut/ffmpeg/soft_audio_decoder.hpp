// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// FFmpeg 通用软音频解码后端（实现 hal::IAudioDecoder；位于 ffmpeg/ 子树）。
//
// 约束：
// 1. 本头不包含任何 libav 头，libav 只在 .cpp 内出现。
// 2. 输出统一为平面 float32（AV_SAMPLE_FMT_FLTP）；若底层解码器输出其他样本格式
//    （如 S16 / S16P / S32 / S32P / FLT / DBL / U8 等），内部通过 libswresample
//    自动无损转换为平面 float32，FLTP 路径零转换开销。
// 3. 同步驱动：submit_packet 只入队，retrieve 在调用方执行器上同步 send/receive；
//    暂无可输出块时返回 not_ready，不挂起、不丢包。
// 4. 支持 FFmpeg 全部音频解码器（MP3/AAC/Opus/Vorbis/FLAC/ALAC/AC3/EAC3/DTS/WMA/AMR/PCM 等）。
// 5. 实例跨帧复用：flush 只重置解码器状态与队列，不重建上下文。

#include <memory>

#include "yacut/core/coroutine/task.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/runtime/request.hpp"
#include "yacut/core/trace/trace.hpp"
#include "yacut/ffmpeg/encoded_packet.hpp"
#include "yacut/hal/audio_decoder.hpp"

namespace yacut::ffmpeg {

struct SoftAudioDecoderOptions {
  // 可选的 token 级追踪；未绑定 Logger 时为空操作。
  core::TokenTracer tracer;
};

// 向后兼容别名：与 hal::AudioDecoderConfig / hal::AudioDecodedBlock 保持同一类型。
using SoftAudioDecoderConfig = hal::AudioDecoderConfig;
using PcmBlock = hal::AudioDecodedBlock;

class FFmpegSoftAudioDecoder final : public hal::IAudioDecoder {
 public:
  explicit FFmpegSoftAudioDecoder(SoftAudioDecoderOptions options = {});
  ~FFmpegSoftAudioDecoder() override;

  FFmpegSoftAudioDecoder(const FFmpegSoftAudioDecoder&) = delete;
  FFmpegSoftAudioDecoder& operator=(const FFmpegSoftAudioDecoder&) = delete;

  hal::AudioDecoderCapabilities query_capabilities() const noexcept override;

  // 未知/非音频/缺失编码名返回 unsupported_format，编码名为空返回 invalid_argument。
  core::Status configure(const hal::AudioDecoderConfig& config) override;

  // 未 configure 返回 not_ready；空包或非音频包返回 invalid_argument。
  core::Status submit_packet(const EncodedPacket& packet) override;

  // 取一块解码结果；没有可输出数据返回 not_ready，流结束返回 container_eof。
  core::Task<core::Expected<hal::AudioDecodedBlock>> retrieve(
      const core::TokenContext& context) override;

  // 通知输入流结束：队列排空后向解码器发送 drain 包以吐出残留尾帧。
  core::Status signal_end_of_stream() override;

  // 清空解码器内部状态与待解码队列；配置保持不变。
  core::Status flush() override;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace yacut::ffmpeg
