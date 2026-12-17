// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 宿主注入的资源打开步骤（design D3 第二段）。
//
// 草稿层不碰平台文件系统：PathResolver 给出平台路径后，由宿主实现本接口完成
// 「探测/校验」；运行期 AssetId 由 DraftIdRegistry 统一稳定分配，宿主不再发号。
// 失败返回错误码，不抛异常。加载器对同一素材只调用一次。

#include <string_view>

#include "yacut/core/error.hpp"

namespace yacut::draft {

using core::Status;

class AssetOpener {
 public:
  virtual ~AssetOpener() = default;

  // asset_id 是草稿中的素材 id（用于日志与去重），path 是 PathResolver 的产物。
  // 成功返回 ok；失败返回错误码（如 container_open_failed）。
  virtual Status open(std::string_view asset_id, std::string_view path) = 0;
};

}  // namespace yacut::draft
