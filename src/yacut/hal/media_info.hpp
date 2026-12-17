// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 色彩描述、HDR 静态元数据与压缩包 side data 的公共类型。
//
// 约束（design: 色彩与 HDR 描述、side data 通道）：
// 1. 本层只描述与传递色彩信息，不定义转换公式；转换实现归 ColorConvertStage。
// 2. 能力由后端经能力查询上报，调用方不得按平台猜测是否支持 HDR。
// 3. side data 承载 HDR 静态元数据与 Dolby Vision RPU 等码流级元数据，
//    必须能跨 demux → decode → compose → encode → mux 全链路透传。
// 4. 本头文件不含任何平台 SDK 头文件。

#include <cstdint>
#include <span>
#include <vector>

#include "yacut/core/video_types.hpp"
#include "yacut/hal/encoded_packet.hpp"

namespace yacut::hal {

// 基础色彩与 HDR 静态元数据值类型已下沉至 core/video_types.hpp，这里通过 using 别名透出同一类型，
// 保持 hal 单向依赖 core 并兼容所有既有 hal::* 调用方。
using core::AlphaMode;
using core::BitDepth;
using core::ColorInfo;
using core::ColorPrimaries;
using core::ColorRange;
using core::HdrStaticMetadata;
using core::MatrixCoefficients;
using core::TransferFunction;

// Dolby Vision 流级配置摘要（提取自 AV_PKT_DATA_DOVI_CONF）。
struct DolbyVisionInfo {
  std::uint8_t profile = 0;
  std::uint8_t level = 0;
  std::uint8_t bl_signal_compatibility_id = 0;
  bool rpu_present = false;
  bool el_present = false;
  bool bl_present = false;

  // Profile 5 使用专有 IPTPQc2 色彩空间，无兼容 SDR/HLG/PQ 基底层，直接按常规 YUV 解码会紫绿花屏。
  bool is_proprietary_profile5() const noexcept { return profile == 5U; }

  friend bool operator==(const DolbyVisionInfo&, const DolbyVisionInfo&) noexcept = default;
};

// 流级持久 side data 条目（容器流头携带的 mdcv / clli / dovi_conf 原始字节）。
struct OwnedSideData {
  SideDataType type = SideDataType::hdr_static_metadata;
  std::vector<std::uint8_t> data;

  friend bool operator==(const OwnedSideData&, const OwnedSideData&) noexcept = default;
};

}  // namespace yacut::hal
