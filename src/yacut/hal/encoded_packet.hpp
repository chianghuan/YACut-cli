// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 压缩包数据契约（demux / decoder / encoder / mux 之间唯一流转的压缩数据单位）。
//
// 约束（design D2）：
// 1. data 与 side_data 都是零拷贝视图；生命周期由 owner 的引用计数承接。
// 2. 拷贝 EncodedPacket 只增加 owner 引用计数，不得复制压缩字节。
// 3. side_data 必须跨 demux → decode → compose → encode → mux 全链路透传。
// 4. kind + stream_index 共同标识包归属；封装器按 stream_index 做每流有序校验。
// 5. 时间戳统一为纳秒绝对时间，容器时间基只在 ffmpeg 子树内出现。

#include <chrono>
#include <cstdint>
#include <memory>
#include <span>

namespace yacut::hal {

// 流类别。用于读取器按类分流、压缩包路由与封装器的流参数变体。
enum class StreamKind : std::uint8_t {
  video = 0,
  audio,
  subtitle,
  data,
};

// 压缩比特流格式：起始码（AnnexB）、长度前缀（AVCC/HVCC）或非 NALU 完整帧包。
enum class BitstreamFormat : std::uint8_t {
  annexb = 0,
  avcc,
  raw_packet,  // AV1 OBU / VP9 / VP8 / MJPEG / MPEG-4 / MPEG-2 / WMV / GIF / 字幕等完整包
};

// side data 类型。字节布局由类型自身的规范决定，本层只做透传。
enum class SideDataType : std::uint8_t {
  hdr_static_metadata = 0,
  mastering_display,
  dolby_vision_rpu,
  dolby_vision_config,
  // 音频样本裁剪元数据（与 FFmpeg AV_PKT_DATA_SKIP_SAMPLES 10 字节小端布局一致：
  // u32 skip_samples | u32 discard_padding | u8 skip_reason | u8 discard_reason）。
  skip_samples,
  // Matroska / WebM 附加块（如 VP8/VP9 Alpha 通道平面，对应 AV_PKT_DATA_MATROSKA_BLOCKADDITIONAL）。
  matroska_block_additional,
};

// 一条 side data：类型 + 原始字节。
//
// 生命周期与所属压缩包的数据一致：由 owner 保证字节有效；
// 需要把元数据保留到包生命期之外的环节必须自行拷贝。
struct SideDataEntry {
  SideDataType type = SideDataType::hdr_static_metadata;
  std::span<const std::uint8_t> data;
};

// 压缩包：容器原生字节的零拷贝视图 + 时间与路由元信息。
struct EncodedPacket {
  std::span<const std::uint8_t> data;   // 压缩比特流（NAL 单元或完整包）
  std::chrono::nanoseconds pts{0};      // 呈现时间（素材时间轴，0 = 素材最早呈现时刻，可为负）
  std::chrono::nanoseconds dts{0};      // 解码顺序时间；无 B 帧时等于 pts
  // 可选精确有理时间戳（编码器 → 封装器直通，消除 NTSC 与 44.1kHz 经 ns 往返产生的 ±1 tick 抖动）。
  // time_base_num > 0 && time_base_den > 0 时有效；否则下游回退使用 pts / dts（ns）。
  std::int64_t raw_pts = 0;
  std::int64_t raw_dts = 0;
  std::int64_t raw_duration = 0;
  std::uint32_t time_base_num = 0;
  std::uint32_t time_base_den = 1;
  std::uint8_t stream_index = 0;        // 容器内流序号；封装器据此做每流有序校验
  StreamKind kind = StreamKind::video;  // 流类别，离开读取器后仍可无歧义路由
  bool is_key_frame = false;            // 是否关键帧（flush / seek 判定用）
  // 映射 AV_PKT_FLAG_DISCARD（如 MP4 elst 非关键帧裁切的预滚帧）：
  // 必须送入解码器维持参考帧/MDCT 状态，但解码产出不得呈现或混音。
  bool is_discard = false;
  // 这个包本身是否携带参数集（SPS/PPS/VPS）。
  // 某些码流格式把参数集嵌入关键帧前面的 NAL，用这个 flag 让后端识别。
  bool contains_parameter_sets = false;
  // 参数集在 data 内的起始偏移；仅 contains_parameter_sets 时有意义。
  std::uint32_t parameter_sets_offset = 0;
  BitstreamFormat bitstream_format = BitstreamFormat::avcc;
  // 每包附属元数据：HDR 静态元数据、Dolby Vision RPU 等。
  std::span<const SideDataEntry> side_data;

  // 类型擦除所有者：仅由 demux 填充；为空表示「不拥有数据」。
  // 最后一个引用销毁时归还底层缓冲区。
  std::shared_ptr<const void> owner;

  bool has_rational_timestamps() const noexcept {
    return time_base_num > 0 && time_base_den > 0;
  }
};

}  // namespace yacut::hal
