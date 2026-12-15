// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/ffmpeg/encoded_packet.hpp"

#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

extern "C" {
#include <libavcodec/packet.h>
#include <libavutil/error.h>
}

namespace yacut::ffmpeg {
namespace {

std::optional<hal::SideDataType> map_side_data_type(AVPacketSideDataType type) noexcept {
  switch (type) {
    case AV_PKT_DATA_CONTENT_LIGHT_LEVEL:
      return hal::SideDataType::hdr_static_metadata;
    case AV_PKT_DATA_MASTERING_DISPLAY_METADATA:
      return hal::SideDataType::mastering_display;
#ifdef AV_PKT_DATA_DOVI_RPU_BUFFER
    case AV_PKT_DATA_DOVI_RPU_BUFFER:
      return hal::SideDataType::dolby_vision_rpu;
#endif
#ifdef AV_PKT_DATA_DOVI_CONF
    case AV_PKT_DATA_DOVI_CONF:
      return hal::SideDataType::dolby_vision_config;
#endif
    case AV_PKT_DATA_SKIP_SAMPLES:
      return hal::SideDataType::skip_samples;
    case AV_PKT_DATA_MATROSKA_BLOCKADDITIONAL:
      return hal::SideDataType::matroska_block_additional;
    default:
      return std::nullopt;
  }
}

// AVPacket 的引用计数所有者：最后一个 EncodedPacket 引用销毁时归还缓冲区。
// 拷贝 EncodedPacket 只复制 shared_ptr，不触发这里；side_data_entries 视图与 packet 同寿。
struct PacketOwner {
  AVPacket* packet = nullptr;
  std::vector<hal::SideDataEntry> side_data_entries;

  ~PacketOwner() {
    if (packet != nullptr) {
      av_packet_unref(packet);
      av_packet_free(&packet);
    }
  }
};

}  // namespace

core::Expected<hal::EncodedPacket> adopt_native_packet(const void* native_packet) {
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

  auto holder = std::make_shared<PacketOwner>();
  holder->packet = owned;
  if (owned->side_data != nullptr && owned->side_data_elems > 0) {
    holder->side_data_entries.reserve(static_cast<std::size_t>(owned->side_data_elems));
    for (int i = 0; i < owned->side_data_elems; ++i) {
      const AVPacketSideData& sd = owned->side_data[i];
      if (sd.data == nullptr || sd.size == 0) {
        continue;
      }
      const std::optional<hal::SideDataType> mapped = map_side_data_type(sd.type);
      if (!mapped.has_value()) {
        continue;
      }
      holder->side_data_entries.push_back(hal::SideDataEntry{
          *mapped,
          std::span<const std::uint8_t>(sd.data, sd.size),
      });
    }
  }

  hal::EncodedPacket packet;
  packet.data = std::span<const std::uint8_t>(
      owned->data, static_cast<std::size_t>(owned->size));
  packet.is_discard = (owned->flags & AV_PKT_FLAG_DISCARD) != 0;
  if (!holder->side_data_entries.empty()) {
    packet.side_data = holder->side_data_entries;
  }
  packet.owner = std::move(holder);
  return packet;
}

}  // namespace yacut::ffmpeg
