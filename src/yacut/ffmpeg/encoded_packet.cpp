// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/ffmpeg/encoded_packet.hpp"

#include <cstddef>
#include <utility>

extern "C" {
#include <libavcodec/packet.h>
#include <libavutil/error.h>
}

namespace yacut::ffmpeg {
namespace {

// 包内 slice 扫描结果：只有"看到过 slice 且没有任何参考 slice"才判定为非参考帧。
struct SliceScan {
  bool saw_slice = false;
  bool saw_reference = false;
  bool malformed = false;
};

// H.264 NAL 头：forbidden_zero_bit(1) | nal_ref_idc(2) | nal_unit_type(5)。
// type 1 为非 IDR slice、5 为 IDR；2/3/4 为数据分区。其余（SEI/SPS/PPS/AUD）与参考性无关。
void inspect_nal(std::span<const std::uint8_t> nal, SliceScan& scan) noexcept {
  if (nal.empty()) {
    return;
  }
  const std::uint8_t header = nal[0];
  const std::uint8_t type = static_cast<std::uint8_t>(header & 0x1F);
  const std::uint8_t ref_idc = static_cast<std::uint8_t>((header >> 5) & 0x03);
  if (type < 1 || type > 5) {
    return;
  }
  scan.saw_slice = true;
  if (type == 5 || ref_idc != 0) {
    scan.saw_reference = true;
  }
}

// 长度前缀（AVCC/HVCC）：与 avcc_to_annexb_into 保持同一假设（4 字节大端长度）。
void scan_avcc(std::span<const std::uint8_t> data, SliceScan& scan) noexcept {
  std::size_t position = 0;
  while (position < data.size()) {
    if (data.size() - position < 4) {
      scan.malformed = true;
      return;
    }
    const std::size_t length = (static_cast<std::size_t>(data[position]) << 24) |
                               (static_cast<std::size_t>(data[position + 1]) << 16) |
                               (static_cast<std::size_t>(data[position + 2]) << 8) |
                               static_cast<std::size_t>(data[position + 3]);
    position += 4;
    if (length == 0 || length > data.size() - position) {
      scan.malformed = true;
      return;
    }
    inspect_nal(data.subspan(position, length), scan);
    if (scan.saw_reference) {
      return;
    }
    position += length;
  }
}

// 起始码（AnnexB）：3 字节 00 00 01 与 4 字节 00 00 00 01 都按 3 字节起始码定位。
void scan_annexb(std::span<const std::uint8_t> data, SliceScan& scan) noexcept {
  const auto find_start_code = [&data](std::size_t from) noexcept -> std::size_t {
    for (std::size_t i = from; i + 3 <= data.size(); ++i) {
      if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
        return i;
      }
    }
    return data.size();
  };

  std::size_t start = find_start_code(0);
  if (start == data.size()) {
    scan.malformed = true;
    return;
  }
  while (start < data.size()) {
    const std::size_t nal_begin = start + 3;
    const std::size_t next = find_start_code(nal_begin);
    inspect_nal(data.subspan(nal_begin, next - nal_begin), scan);
    if (scan.saw_reference) {
      return;
    }
    start = next;
  }
}

}  // namespace

bool is_non_reference_slice(const EncodedPacket& packet, std::string_view codec) noexcept {
  // 关键帧本身必然被参考；HEVC/AV1 没有容器级可用的等价标记，一律不丢。
  if (packet.is_key_frame || codec != "h264" || packet.data.empty()) {
    return false;
  }
  SliceScan scan;
  if (packet.bitstream_format == BitstreamFormat::annexb) {
    scan_annexb(packet.data, scan);
  } else {
    scan_avcc(packet.data, scan);
  }
  return scan.saw_slice && !scan.saw_reference && !scan.malformed;
}

namespace {

// AVPacket 的引用计数所有者：最后一个 EncodedPacket 引用销毁时归还缓冲区。
// 拷贝 EncodedPacket 只复制 shared_ptr，不触发这里。
struct PacketOwner {
  AVPacket* packet = nullptr;

  ~PacketOwner() {
    if (packet != nullptr) {
      av_packet_unref(packet);
      av_packet_free(&packet);
    }
  }
};

std::shared_ptr<const void> make_owner(AVPacket* packet) {
  return std::shared_ptr<const void>(
      new PacketOwner{packet},
      [](const void* owner) { delete static_cast<const PacketOwner*>(owner); });
}

}  // namespace

core::Expected<EncodedPacket> adopt_native_packet(const void* native_packet) {
  if (native_packet == nullptr) {
    return core::ErrorCode::invalid_argument;
  }

  const auto* source = static_cast<const AVPacket*>(native_packet);
  if (source->data == nullptr || source->size <= 0) {
    return core::ErrorCode::invalid_argument;
  }

  // 复制包结构并增加一次底层缓冲引用；payload 字节不拷贝。
  AVPacket* owned = av_packet_alloc();
  if (owned == nullptr) {
    return core::ErrorCode::container_read_failed;
  }
  if (av_packet_ref(owned, source) < 0) {
    av_packet_free(&owned);
    return core::ErrorCode::container_read_failed;
  }

  EncodedPacket packet;
  packet.data = std::span<const std::uint8_t>(
      owned->data, static_cast<std::size_t>(owned->size));
  packet.owner = make_owner(owned);
  return packet;
}

}  // namespace yacut::ffmpeg
