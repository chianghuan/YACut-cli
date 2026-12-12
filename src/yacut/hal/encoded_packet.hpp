// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 压缩包数据契约的 HAL 转发头。
//
// 定义已迁至 ffmpeg/encoded_packet.hpp（跨层数据面，本身不含任何 libav 头）。
// 保留本头是为了让 hal / pipeline / platform 继续以 yacut::hal 名字引用，
// 接口签名与既有调用方不变。

#include "yacut/ffmpeg/encoded_packet.hpp"

namespace yacut::hal {

using ffmpeg::BitstreamFormat;
using ffmpeg::EncodedPacket;
using ffmpeg::SideDataEntry;
using ffmpeg::SideDataType;
using ffmpeg::StreamKind;

}  // namespace yacut::hal
