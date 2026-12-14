// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// FFmpeg 原生 AVPacket 到 hal::EncodedPacket 的零拷贝包装工具。
// 本头文件不暴露 <libav*> 类型；压缩包 DTO 定义在 yacut/hal/encoded_packet.hpp。

#include "yacut/core/error.hpp"
#include "yacut/hal/encoded_packet.hpp"

namespace yacut::ffmpeg {

using hal::BitstreamFormat;
using hal::EncodedPacket;
using hal::SideDataEntry;
using hal::SideDataType;
using hal::StreamKind;

// 从容器库的原生包建立「零拷贝数据 + 引用计数所有者」。
//
// native_packet 指向容器库的包对象（由 ffmpeg 子树内的读取器传入）；
// 参数用 void* 是为了让本头不出现任何 libav 类型。
// 空指针、空负载或引用失败时返回错误，不产生半成品包。
core::Expected<hal::EncodedPacket> adopt_native_packet(const void* native_packet);

}  // namespace yacut::ffmpeg
