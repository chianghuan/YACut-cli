// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 单素材纯音频提取工具（extract_audio）：
//
// - 只订阅音频流、跳过视频解码，快速提取为 WAV（16kHz 单声道 PCM 等 ASR 友好格式）或 M4A（AAC），
//   支持 [start, end) 区间裁剪与重采样/声道数转换，使用同目录 .part 原子落盘；
// - 单视频画面抽帧 / 批量抽帧 / 网格拼图 / 关键帧导出请直接使用轻量独立的 MediaGrabber
//   （yacut/editor/media_grabber.hpp）。

#include <chrono>
#include <cstdint>
#include <string_view>

#include "yacut/core/audio_layout.hpp"
#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/error.hpp"
#include "yacut/export.hpp"

namespace yacut::editor {

enum class AudioExtractFormat : std::uint8_t {
  wav_pcm_s16le = 0,
  wav_pcm_f32le,
  m4a_aac,
};

struct ExtractAudioOptions {
  AudioExtractFormat format = AudioExtractFormat::wav_pcm_s16le;
  // 输出采样率与声道数；0 表示沿用源音频参数（ASR 推荐 16000 / 1）。
  std::uint32_t sample_rate = 16000;
  std::uint32_t channel_count = 1;
  core::ChannelLayout channel_layout{};
  std::uint32_t bitrate_bps = 192000;  // 仅 m4a_aac 使用
  // 可选平台能力注册表：非空时优先选用平台原生音频编解码器，不可用时回落 FFmpeg 软编/软解。
  const core::BackendRegistry* backends = nullptr;
  // 可选裁剪区间；end <= 0 表示提取到素材结尾。
  std::chrono::nanoseconds start{0};
  std::chrono::nanoseconds end{0};
};

// 单素材快速音频提取（只读音频流，不解码视频）。
YACUT_API core::Status extract_audio(std::string_view media_path, std::string_view output_path,
                                     const ExtractAudioOptions& options = {});

}  // namespace yacut::editor
